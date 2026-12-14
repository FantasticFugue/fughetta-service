module process;
import std;
import win32;
import mpmc;
import async;
import host;
import httpant.io;
import winapi;

namespace native_process {
auto standard_input() -> native_io::handle { return reinterpret_cast<native_io::handle>(::GetStdHandle(win32::std_input_handle)); }
auto standard_output() -> native_io::handle { return reinterpret_cast<native_io::handle>(::GetStdHandle(win32::std_output_handle)); }
namespace {
auto sample_threads() -> std::optional<std::map<DWORD, std::uint32_t>> {
    winapi::handle snapshot{::CreateToolhelp32Snapshot(win32::th32cs_snapprocess, 0)};
    if (snapshot.value == win32::invalid_handle_value)
        return {};
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    if (!::Process32FirstW(snapshot.value, &entry))
        return {};
    std::map<DWORD, std::uint32_t> result;
    do {
        result.emplace(entry.th32ProcessID, entry.cntThreads);
    } while (::Process32NextW(snapshot.value, &entry));
    if (::GetLastError() != win32::error_no_more_files)
        return {};
    return result;
}
auto process_memory(HANDLE process) -> std::optional<PROCESS_MEMORY_COUNTERS> {
    PROCESS_MEMORY_COUNTERS memory{};
    memory.cb = sizeof memory;
    if (!::K32GetProcessMemoryInfo(process, &memory, sizeof memory))
        return {};
    return memory;
}

struct cpu_times {
    std::uint64_t user_nanoseconds{}, kernel_nanoseconds{};
};

auto process_times(HANDLE process) -> std::optional<cpu_times> {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!::GetProcessTimes(process, &created, &exited, &kernel, &user))
        return {};
    auto ticks = [](FILETIME value) { return (std::uint64_t{value.dwHighDateTime} << 32) | value.dwLowDateTime; };
    return cpu_times{.user_nanoseconds = ticks(user) * 100, .kernel_nanoseconds = ticks(kernel) * 100};
}

auto sample_process(HANDLE process, DWORD pid, const std::map<DWORD, std::uint32_t>& threads) -> std::optional<io::process_usage> {
    const auto count = threads.find(pid);
    const auto memory = process_memory(process);
    const auto times = process_times(process);
    if (count == threads.end() || !memory || !times)
        return {};
    return io::process_usage{memory->WorkingSetSize, times->user_nanoseconds + times->kernel_nanoseconds, count->second, 1};
}
auto sample_job(HANDLE job) noexcept -> std::optional<io::process_usage> {
    try {
        auto threads = sample_threads();
        if (!threads)
            return {};
        std::vector<std::byte> storage(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 16 * sizeof(ULONG_PTR));
        JOBOBJECT_BASIC_PROCESS_ID_LIST* members;
        for (;;) {
            members = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(storage.data());
            if (::QueryInformationJobObject(job, JobObjectBasicProcessIdList, members, static_cast<DWORD>(storage.size()), nullptr))
                break;
            if (::GetLastError() != win32::error_more_data)
                return {};
            storage.resize(storage.size() * 2);
        }
        io::process_usage result;
        for (DWORD index = 0; index < members->NumberOfProcessIdsInList; ++index) {
            auto pid = static_cast<DWORD>(members->ProcessIdList[index]);
            winapi::handle process{::OpenProcess(win32::process_query_information | win32::process_vm_read | win32::synchronize, false, pid)};
            if (!process.value) {
                if (::GetLastError() == win32::error_invalid_parameter)
                    continue;
                return {};
            }
            auto value = sample_process(process.value, pid, *threads);
            if (!value) {
                if (::WaitForSingleObject(process.value, 0) == win32::wait_object_0)
                    continue;
                return {};
            }
            result.resident_bytes += value->resident_bytes;
            result.threads += value->threads;
            ++result.processes;
        }
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
        if (!::QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &accounting, sizeof accounting, nullptr))
            return {};
        result.cpu_nanoseconds = static_cast<std::uint64_t>(accounting.TotalKernelTime.QuadPart + accounting.TotalUserTime.QuadPart) * 100;
        return result;
    } catch (...) {
        return {};
    }
}
struct observation : io::process_record {
    winapi::handle job;
};

auto quote(std::string_view arg) -> std::wstring {
    auto text = winapi::wide(arg);
    if (text.find(L'\0') != text.npos)
        throw std::invalid_argument("expected a command argument without NUL");
    std::wstring result = L"\"";
    std::size_t slashes = 0;
    for (auto c : text) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        result.append(c == L'\"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        result += c;
    }
    result.append(slashes * 2, L'\\');
    result += L'\"';
    return result;
}
struct attributes {
    std::vector<std::byte> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
    attributes(HANDLE* handles, std::size_t count) {
        SIZE_T size = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        storage.resize(size);
        list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!::InitializeProcThreadAttributeList(list, 1, 0, &size)) {
            list = nullptr;
            winapi::fail("InitializeProcThreadAttributeList");
        }
        if (!::UpdateProcThreadAttribute(list, 0, win32::proc_thread_attribute_handle_list, handles, count * sizeof(HANDLE), nullptr, nullptr)) {
            auto error = ::GetLastError();
            ::DeleteProcThreadAttributeList(list);
            list = nullptr;
            winapi::fail("child handle list", error);
        }
    }
    ~attributes() {
        if (list)
            ::DeleteProcThreadAttributeList(list);
    }
};
}
auto sample(const io::process_record& process) noexcept -> std::optional<io::process_usage> { return sample_job(reinterpret_cast<HANDLE>(process.handle)); }
auto self_usage() noexcept -> std::optional<io::process_usage> {
    try {
        auto threads = sample_threads();
        return threads ? sample_process(::GetCurrentProcess(), ::GetCurrentProcessId(), *threads) : std::nullopt;
    } catch (...) {
        return {};
    }
}
auto observe() -> resource_sample {
    resource_sample out{.process = ::GetCurrentProcessId()};
    const auto process = ::GetCurrentProcess();
    if (const auto memory = process_memory(process)) {
        out.resident_bytes = memory->WorkingSetSize;
        out.peak_resident_bytes = memory->PeakWorkingSetSize;
    }
    if (const auto times = process_times(process)) {
        out.user_cpu_nanoseconds = times->user_nanoseconds;
        out.kernel_cpu_nanoseconds = times->kernel_nanoseconds;
    }
    if (const auto threads = sample_threads())
        if (const auto count = threads->find(::GetCurrentProcessId()); count != threads->end())
            out.threads = count->second;
    DWORD handles = 0;
    if (::GetProcessHandleCount(process, &handles))
        out.descriptors = handles;
    return out;
}

struct child::state {
    native_io::engine<concurrent::queue>& engine;
    winapi::handle process, job, stop;
    stream out, in;
    PTP_WAIT exit_wait = nullptr;
    std::optional<std::reference_wrapper<native_io::request>> waiting{};
    static void exited(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT) noexcept {
        auto& child = *static_cast<state*>(context);
        child.engine.start(child.waiting->get());
    }
    DWORD pid = 0;
    std::atomic<bool> reaped{false};
    std::shared_ptr<observation> observed;
    std::shared_ptr<io::process_group> processes;
    void stop_observing() noexcept {
        if (observed) {
            std::lock_guard lock{observed->mutex};
            observed->live = false;
        }
    }
    void finished() noexcept {
        if (auto group = std::exchange(processes, {})) {
            std::lock_guard held{group->mutex};
            group->children.erase(static_cast<int>(pid));
        }
    }
    explicit state(native_io::engine<concurrent::queue>& e) : engine(e) {}
    ~state() {
        stop_observing();
        close_stream(engine, out);
        close_stream(engine, in);
        if (job.value)
            ::TerminateJobObject(job.value, 1);
        if (exit_wait)
            ::CloseThreadpoolWait(exit_wait);
        finished();
    }
};
auto child::spawn(native_io::engine<concurrent::queue>& engine, const io::command& cmd) -> child {
    if (cmd.argv.empty() || cmd.argv.front().empty())
        throw std::invalid_argument("expected a nonempty command to spawn");
    auto s = std::make_unique<state>(engine);
    s->job = winapi::handle{::CreateJobObjectW(nullptr, nullptr)};
    if (!s->job.value)
        winapi::fail("CreateJobObject child");
    winapi::limits(s->job.value, cmd.max_memory_bytes, cmd.max_cpu_seconds);
    static std::atomic<std::uint64_t> serial{0};
    static const auto pipe_root = [] {
        DWORD isolated{}, bytes{};
        if (!::GetTokenInformation(::GetCurrentProcessToken(), TokenIsAppContainer, &isolated, sizeof(isolated), &bytes))
            winapi::fail("read child pipe namespace");
        return isolated ? LR"(\\.\pipe\LOCAL\)" : LR"(\\.\pipe\)";
    }();
    auto name = std::format(L"{}child-{}-{}", pipe_root, ::GetCurrentProcessId(), serial.fetch_add(1));
    winapi::handle output_pipe{::CreateNamedPipeW(name.c_str(), win32::pipe_access_inbound | win32::file_flag_overlapped | win32::file_flag_first_pipe_instance,
                                                  win32::pipe_type_byte | win32::pipe_readmode_byte | win32::pipe_wait | win32::pipe_reject_remote_clients, 1,
                                                  65536, 65536, 0, nullptr)};
    if (output_pipe.value == win32::invalid_handle_value)
        winapi::fail("CreateNamedPipe output");
    s->out = own_stream(reinterpret_cast<native_io::handle>(std::exchange(output_pipe.value, nullptr)));
    SECURITY_ATTRIBUTES security{sizeof security, nullptr, true};
    const bool interactive = cmd.stdio != io::process_stdio::captured;
    const DWORD child_pipe_flags =
        cmd.stdio == io::process_stdio::asynchronous ? win32::file_attribute_normal | win32::file_flag_overlapped : win32::file_attribute_normal;
    winapi::handle write{::CreateFileW(name.c_str(), win32::generic_write, 0, &security, win32::open_existing, child_pipe_flags, nullptr)};
    if (write.value == win32::invalid_handle_value)
        winapi::fail("open child output");
    winapi::handle input, errors;
    if (interactive) {
        auto inbound = std::format(L"{}child-input-{}-{}", pipe_root, ::GetCurrentProcessId(), serial.fetch_add(1));
        winapi::handle input_pipe{
            ::CreateNamedPipeW(inbound.c_str(), win32::pipe_access_outbound | win32::file_flag_overlapped | win32::file_flag_first_pipe_instance,
                               win32::pipe_type_byte | win32::pipe_wait | win32::pipe_reject_remote_clients, 1, 65536, 65536, 0, nullptr)};
        if (input_pipe.value == win32::invalid_handle_value)
            winapi::fail("CreateNamedPipe input");
        s->in = own_stream(reinterpret_cast<native_io::handle>(std::exchange(input_pipe.value, nullptr)));
        input = winapi::handle{::CreateFileW(inbound.c_str(), win32::generic_read, 0, &security, win32::open_existing, child_pipe_flags, nullptr)};
        const auto original_error = ::GetStdHandle(win32::std_error_handle);
        HANDLE forwarded = nullptr;
        const auto self = ::GetCurrentProcess();
        if (cmd.inherit_standard_error && original_error && original_error != win32::invalid_handle_value &&
            ::DuplicateHandle(self, original_error, self, &forwarded, 0, true, win32::duplicate_same_access))
            errors = winapi::handle{forwarded};
        else
            errors = winapi::handle{
                ::CreateFileW(L"NUL", win32::generic_write, win32::file_share_read | win32::file_share_write, &security, win32::open_existing, 0, nullptr)};
        if (errors.value == win32::invalid_handle_value)
            winapi::fail("open child stderr");
    } else
        input = winapi::handle{
            ::CreateFileW(L"NUL", win32::generic_read, win32::file_share_read | win32::file_share_write, &security, win32::open_existing, 0, nullptr)};
    if (input.value == win32::invalid_handle_value)
        winapi::fail("open child stdin");
    winapi::handle file;
    if (cmd.standard_output) {
        file = winapi::handle{::CreateFileW(cmd.standard_output->c_str(), win32::generic_write, win32::file_share_read, &security, win32::create_always,
                                            win32::file_attribute_normal, nullptr)};
        if (file.value == win32::invalid_handle_value)
            winapi::fail("open child standard output");
    }
    winapi::handle stop_signal;
    if (cmd.cooperative_stop) {
        s->stop = winapi::handle{::CreateEventW(nullptr, true, false, nullptr)};
        auto self = ::GetCurrentProcess();
        if (!s->stop.value || !::DuplicateHandle(self, s->stop.value, self, &stop_signal.value, win32::synchronize, true, 0))
            winapi::fail("create child stop event");
    }
    HANDLE inherited[4]{input.value, write.value};
    std::size_t inherited_count = 2;
    if (interactive || cmd.standard_output)
        inherited[inherited_count++] = interactive ? errors.value : file.value;
    if (stop_signal.value)
        inherited[inherited_count++] = stop_signal.value;
    attributes attr{inherited, inherited_count};
    STARTUPINFOEXW start{};
    start.StartupInfo.cb = sizeof start;
    start.StartupInfo.dwFlags = win32::startf_usestdhandles;
    start.StartupInfo.hStdInput = input.value;
    start.StartupInfo.hStdOutput = cmd.standard_output ? file.value : write.value;
    start.StartupInfo.hStdError = interactive && cmd.stdio != io::process_stdio::merged ? errors.value : write.value;
    start.lpAttributeList = attr.list;
    std::wstring command;
    for (auto& arg : cmd.argv) {
        if (!command.empty())
            command += L' ';
        command += quote(arg);
    }
    std::vector<wchar_t> env;
    if (cmd.env || stop_signal.value) {
        const auto inherited_env = cmd.env ? std::map<std::string, std::string, std::less<>>{} : host::environment();
        const auto& environment = cmd.env ? *cmd.env : inherited_env;
        std::vector<std::wstring> entries;
        for (const auto& [key, value] : environment) {
            if (key.empty() || (key.find('=') != key.npos && key.front() != '=') || key.find('\0') != key.npos || value.find('\0') != value.npos)
                throw std::invalid_argument("expected nonempty child environment names and values without = or NUL");
            auto name = winapi::wide(key);
            if (stop_signal.value && ::CompareStringOrdinal(name.c_str(), -1, winapi::child_stop_handle, -1, true) == win32::cstr_equal)
                continue;
            entries.push_back(std::move(name) + L'=' + winapi::wide(value));
        }
        if (stop_signal.value)
            entries.push_back(std::wstring{winapi::child_stop_handle} + L'=' + std::to_wstring(reinterpret_cast<std::uintptr_t>(stop_signal.value)));
        std::ranges::sort(entries, [](auto& a, auto& b) { return ::CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, true) == win32::cstr_less_than; });
        for (auto& entry : entries) {
            env.insert(env.end(), entry.begin(), entry.end());
            env.push_back(L'\0');
        }
        env.push_back(L'\0');
        if (entries.empty())
            env.push_back(L'\0');
    }
    PROCESS_INFORMATION process{};
    auto cwd = cmd.cwd.empty() ? std::wstring{} : std::filesystem::absolute(cmd.cwd).wstring();
    if (!::CreateProcessW(nullptr, command.data(), nullptr, nullptr, true,
                          win32::create_suspended | win32::create_no_window | win32::create_new_process_group | win32::create_unicode_environment |
                              win32::extended_startupinfo_present,
                          env.empty() ? nullptr : env.data(), cwd.empty() ? nullptr : cwd.c_str(), &start.StartupInfo, &process))
        winapi::fail("CreateProcess");
    s->process = winapi::handle{process.hProcess};
    winapi::handle thread{process.hThread};
    s->pid = process.dwProcessId;
    if (!::AssignProcessToJobObject(s->job.value, process.hProcess)) {
        auto error = ::GetLastError();
        ::TerminateProcess(process.hProcess, 126);
        winapi::fail("AssignProcessToJobObject", error);
    }
    if (::ResumeThread(thread.value) == DWORD(-1)) {
        auto error = ::GetLastError();
        ::TerminateProcess(process.hProcess, 126);
        winapi::fail("ResumeThread", error);
    }
    if (cmd.processes) {
        s->observed = std::make_shared<observation>();
        HANDLE duplicate = nullptr;
        if (!::DuplicateHandle(::GetCurrentProcess(), s->job.value, ::GetCurrentProcess(), &duplicate, 0, false, win32::duplicate_same_access))
            winapi::fail("duplicate observed job");
        s->observed->job = winapi::handle{duplicate};
        s->observed->pid = static_cast<int>(s->pid);
        s->observed->handle = reinterpret_cast<std::uintptr_t>(duplicate);
        s->processes = cmd.processes;
        std::lock_guard held{cmd.processes->mutex};
        cmd.processes->children.emplace(static_cast<int>(s->pid), s->observed);
    }
    return child{std::move(s)};
}
child::child(std::unique_ptr<state> state) : state_(std::move(state)) {}
child::child(child&&) noexcept = default;
auto child::operator=(child&&) noexcept -> child& = default;
child::~child() = default;
auto child::id() const noexcept -> int { return static_cast<int>(state_->pid); }
auto child::output() const noexcept -> const stream& { return state_->out; }
auto child::input() const noexcept -> const stream& { return state_->in; }
void child::close_input() noexcept { close_stream(state_->engine, state_->in); }
auto child::reaped() const noexcept -> bool { return state_->reaped; }
void child::terminate() noexcept {
    if (state_->reaped)
        return;
    if (state_->stop.value)
        ::SetEvent(state_->stop.value);
    else
        ::GenerateConsoleCtrlEvent(win32::ctrl_break_event, state_->pid);
}
void child::kill() noexcept {
    if (!state_->reaped)
        ::TerminateJobObject(state_->job.value, 1);
}
void child::begin_wait(native_io::request& r) noexcept {
    if (!state_->exit_wait)
        state_->exit_wait = ::CreateThreadpoolWait(state::exited, state_.get(), nullptr);
    if (!state_->exit_wait) {
        r.complete(r, -1, {static_cast<int>(::GetLastError()), std::system_category()});
        return;
    }
    r.kind = native_io::operation::post;
    state_->waiting = r;
    ::SetThreadpoolWait(state_->exit_wait, state_->process.value, nullptr);
}
auto child::reap() noexcept -> std::int32_t {
    state_->stop_observing();
    ::TerminateJobObject(state_->job.value, 1);
    state_->finished();
    DWORD code = 0;
    if (!::GetExitCodeProcess(state_->process.value, &code))
        return -1;
    state_->reaped = true;
    return static_cast<int>(code);
}
}
