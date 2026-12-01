module;
#include <windows.h>
#include <sddl.h>

module administration;
import std;
import content;

namespace administration {
namespace {
struct pipe {
    HANDLE handle;
    explicit pipe(HANDLE value) : handle(value) {
        if (handle == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "local administration pipe");
    }
    pipe(const pipe&) = delete;
    ~pipe() { CloseHandle(handle); }
};

auto pipe_name(const std::filesystem::path& root, std::string_view name) -> std::wstring {
    const auto id = content::hash_of(std::filesystem::absolute(root).lexically_normal().generic_string()).str();
    return L"\\\\.\\pipe\\fughetta-service-" + std::wstring{name.begin(), name.end()} + L"-" + std::wstring{id.begin(), id.begin() + 24};
}

void send(HANDLE handle, std::string_view text) {
    DWORD written = 0;
    if (!WriteFile(handle, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) || written != text.size())
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "write local administration pipe");
}

auto receive(HANDLE handle, std::size_t limit) -> std::string {
    std::string buffer(limit, '\0');
    DWORD count = 0;
    if (!ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr))
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "read local administration pipe");
    buffer.resize(count);
    return buffer;
}
} // namespace

void prepare(const std::filesystem::path&) {}

void serve(const std::filesystem::path& root, std::string_view name, const limits& bounds, std::stop_token stop, std::promise<void>& ready,
           const handler& handle) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &descriptor, nullptr))
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "local administration pipe ACL");
    const auto release = std::unique_ptr<void, decltype(&LocalFree)>{descriptor, &LocalFree};
    SECURITY_ATTRIBUTES access{sizeof access, descriptor, FALSE};
    pipe listener{CreateNamedPipeW(pipe_name(root, name).c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, static_cast<DWORD>(bounds.response),
                                   static_cast<DWORD>(bounds.request), 0, &access)};
    ready.set_value();
    while (!stop.stop_requested()) {
        if (!ConnectNamedPipe(listener.handle, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
            continue;
        }
        try {
            const auto deadline = std::chrono::steady_clock::now() + bounds.receive;
            DWORD available = 0;
            while (PeekNamedPipe(listener.handle, nullptr, 0, nullptr, &available, nullptr) && !available && std::chrono::steady_clock::now() < deadline &&
                   !stop.stop_requested())
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            if (available && available <= bounds.request) {
                auto incoming = receive(listener.handle, bounds.request);
                send(listener.handle, handle(incoming));
                const auto delivered = std::chrono::steady_clock::now() + std::chrono::seconds{2};
                while (PeekNamedPipe(listener.handle, nullptr, 0, nullptr, nullptr, nullptr) && std::chrono::steady_clock::now() < delivered &&
                       !stop.stop_requested())
                    std::this_thread::sleep_for(std::chrono::milliseconds{10});
            }
        } catch (const std::exception&) {
        }
        DisconnectNamedPipe(listener.handle);
    }
}

auto request(const std::filesystem::path& root, std::string_view name, std::string_view message, const limits& bounds) -> std::string {
    auto endpoint = pipe_name(root, name);
    pipe peer{CreateFileW(endpoint.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr)};
    DWORD mode = PIPE_READMODE_MESSAGE | PIPE_NOWAIT;
    if (!SetNamedPipeHandleState(peer.handle, &mode, nullptr, nullptr))
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "prepare local administration pipe");
    send(peer.handle, message);
    const auto deadline = std::chrono::steady_clock::now() + bounds.wait;
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(peer.handle, nullptr, 0, nullptr, &available, nullptr))
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "read local administration pipe");
        if (available)
            return receive(peer.handle, bounds.response);
        if (std::chrono::steady_clock::now() >= deadline)
            throw std::runtime_error("Local administration pipe timed out");
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
}
} // namespace administration
