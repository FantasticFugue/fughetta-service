module signals;
import std;
import win32;
import winapi;

namespace {
auto inherited_event(const wchar_t* variable) -> winapi::handle {
    wchar_t text[32]{};
    const auto length = ::GetEnvironmentVariableW(variable, text, std::size(text));
    if (!length)
        return winapi::handle{};
    if (auto error = ::_wputenv_s(variable, L""))
        throw std::system_error(error, std::generic_category(), "expected the inherited event variable to be removed");
    if (length >= std::size(text) || !std::ranges::all_of(std::wstring_view{text, length}, [](wchar_t c) { return c >= L'0' && c <= L'9'; }))
        return winapi::handle{};
    wchar_t* end{};
    const auto raw = std::wcstoull(text, &end, 10);
    if (!raw || raw > (std::numeric_limits<std::uintptr_t>::max)() || end != text + length)
        return winapi::handle{};
    auto event = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(raw));
    if (!::SetHandleInformation(event, win32::handle_flag_inherit, 0))
        return winapi::handle{};
    return winapi::handle{event};
}
}

namespace cores {
namespace {
std::mutex watcher_mutex;
HANDLE notification = nullptr;
bool service_stop = false;
auto console_handler(DWORD event) -> BOOL {
    if (event != win32::ctrl_c_event && event != win32::ctrl_break_event && event != win32::ctrl_close_event && event != win32::ctrl_shutdown_event)
        return false;
    std::lock_guard lock{watcher_mutex};
    if (!notification) {
        service_stop = true;
        return true;
    }
    ::SetEvent(notification);
    return true;
}
}
struct stop_signals::state {
    winapi::handle event{::CreateEventW(nullptr, true, false, nullptr)};
    std::atomic<bool> released{false};
    state() {
        if (!event.value)
            winapi::fail("CreateEvent signal watcher");
        std::lock_guard lock{watcher_mutex};
        if (notification)
            throw std::runtime_error("expected one console signal watcher");
        if (!::SetConsoleCtrlHandler(console_handler, true))
            winapi::fail("SetConsoleCtrlHandler");
        notification = event.value;
        if (service_stop)
            ::SetEvent(notification);
    }
    ~state() {
        std::lock_guard lock{watcher_mutex};
        ::SetConsoleCtrlHandler(console_handler, false);
        notification = nullptr;
    }
};
stop_signals::stop_signals() : state_(std::make_unique<state>()) {}
stop_signals::~stop_signals() = default;
auto stop_signals::wait() -> bool {
    static const auto parent_stop = inherited_event(winapi::child_stop_handle);
    HANDLE events[]{state_->event.value, parent_stop.value};
    const auto ready = ::WaitForMultipleObjects(parent_stop.value ? 2u : 1u, events, false, win32::infinite);
    return (ready == win32::wait_object_0 || ready == win32::wait_object_0 + 1) && !state_->released.load();
}
void stop_signals::release(std::jthread&) {
    state_->released.store(true);
    ::SetEvent(state_->event.value);
}
}

namespace lifecycle {
namespace {
SERVICE_STATUS_HANDLE handle = nullptr;
SERVICE_STATUS status{
    .dwServiceType = win32::service_win32_own_process,
    .dwCurrentState = win32::service_stopped,
    .dwControlsAccepted = 0,
    .dwWin32ExitCode = win32::no_error,
    .dwServiceSpecificExitCode = 0,
    .dwCheckPoint = 0,
    .dwWaitHint = 0,
};
std::mutex status_mutex;
std::condition_variable_any status_changed;
int saved_argc;
char** saved_argv;
int (*entry)(int, char**);
int result = 1;
std::wstring service_name;
std::optional<std::chrono::steady_clock::time_point> stop_deadline;
void report_locked(DWORD state, DWORD error = win32::no_error) {
    if (state == win32::service_stop_pending && !stop_deadline)
        stop_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
    if (status.dwCurrentState != state)
        status_changed.notify_all();
    status.dwCurrentState = state;
    status.dwControlsAccepted = state == win32::service_running ? win32::service_accept_stop | win32::service_accept_shutdown : 0;
    status.dwWin32ExitCode = error;
    bool pending = state == win32::service_start_pending || state == win32::service_stop_pending;
    status.dwWaitHint = pending ? 20000 : 0;
    status.dwCheckPoint = pending ? status.dwCheckPoint + 1 : 0;
    ::SetServiceStatus(handle, &status);
}
void report(DWORD state, DWORD error = win32::no_error) {
    std::lock_guard lock{status_mutex};
    report_locked(state, error);
}
void control(DWORD event) {
    if (event == win32::service_control_stop || event == win32::service_control_shutdown) {
        report(win32::service_stop_pending);
        cores::console_handler(win32::ctrl_shutdown_event);
    } else if (event == win32::service_control_interrogate) {
        std::lock_guard lock{status_mutex};
        ::SetServiceStatus(handle, &status);
    }
}
void start(DWORD, LPWSTR*) {
    handle = ::RegisterServiceCtrlHandlerW(service_name.c_str(), control);
    if (!handle)
        return;
    report(win32::service_start_pending);
    std::jthread progress{[](std::stop_token token) {
        std::unique_lock lock{status_mutex};
        while (status_changed.wait(
            lock, token, [] { return status.dwCurrentState == win32::service_start_pending || status.dwCurrentState == win32::service_stop_pending; })) {
            const auto pending = status.dwCurrentState;
            if (status_changed.wait_for(lock, token, std::chrono::seconds{1}, [&] { return status.dwCurrentState != pending; }))
                continue;
            if (token.stop_requested())
                break;
            if (stop_deadline && std::chrono::steady_clock::now() >= *stop_deadline)
                ::TerminateProcess(::GetCurrentProcess(), win32::error_timeout);
            report_locked(pending);
        }
    }};
    result = entry(saved_argc, saved_argv);
    progress.request_stop();
    progress.join();
    current.store(phase::stopped);
    report(win32::service_stopped, result ? win32::error_process_aborted : win32::no_error);
}
}
void publish(phase value) {
    static const auto workspace_event = inherited_event(L"FUG_HOST_READY_HANDLE");
    if (current.exchange(value) == value)
        return;
    if (value == phase::ready && workspace_event.value && !::SetEvent(workspace_event.value))
        winapi::fail("notify workspace readiness");
    std::lock_guard lock{status_mutex};
    if (!handle || status.dwCurrentState == win32::service_stop_pending)
        return;
    if (value == phase::ready)
        report_locked(win32::service_running);
    if (value == phase::stopping)
        report_locked(win32::service_stop_pending);
}
auto run(int argc, char** argv, int (*application)(int, char**), bool service, std::string_view instance) -> int {
    identity = instance;
    service_name.assign(instance.begin(), instance.end());
    if (!service)
        return application(argc, argv);
    saved_argc = argc;
    saved_argv = argv;
    entry = application;
    SERVICE_TABLE_ENTRYW table[]{{service_name.data(), start}, {nullptr, nullptr}};
    if (!::StartServiceCtrlDispatcherW(table))
        return 1;
    return result;
}
}
