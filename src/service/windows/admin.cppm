module;
#include <windows.h>
#include <sddl.h>

module pairing;
import std;
import content;

namespace pairing {
namespace {
struct pipe {
    HANDLE handle;
    explicit pipe(HANDLE value) : handle(value) {
        if (handle == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "device administration pipe");
    }
    pipe(const pipe&) = delete;
    ~pipe() { CloseHandle(handle); }
};

auto name(const std::filesystem::path& root) -> std::wstring {
    const auto id = content::hash_of(std::filesystem::absolute(root).lexically_normal().generic_string()).str();
    return L"\\\\.\\pipe\\fughetta-service-enrollment-" + std::wstring{id.begin(), id.begin() + 24};
}

void send(HANDLE handle, std::string_view text) {
    DWORD written = 0;
    if (!WriteFile(handle, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) || written != text.size())
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "write device administration pipe");
}

auto receive(HANDLE handle) -> std::string {
    std::array<char, 8192> buffer;
    DWORD count = 0;
    if (!ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr))
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "read device administration pipe");
    return {buffer.data(), count};
}
} // namespace

void prepare_admin(const std::filesystem::path&) {}

void serve_admin(const std::filesystem::path& root, std::stop_token stop, std::promise<void>& ready, const handler& handle) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &descriptor, nullptr))
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "device administration pipe ACL");
    const auto release = std::unique_ptr<void, decltype(&LocalFree)>{descriptor, &LocalFree};
    SECURITY_ATTRIBUTES access{sizeof access, descriptor, FALSE};
    pipe listener{CreateNamedPipeW(name(root).c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 8192, 8192, 0, &access)};
    ready.set_value();
    while (!stop.stop_requested()) {
        if (!ConnectNamedPipe(listener.handle, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
            continue;
        }
        try {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
            DWORD available = 0;
            while (PeekNamedPipe(listener.handle, nullptr, 0, nullptr, &available, nullptr) && !available && std::chrono::steady_clock::now() < deadline &&
                   !stop.stop_requested())
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            if (available && available <= 16) {
                auto request = receive(listener.handle);
                send(listener.handle, handle(request));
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

auto admin_request(const std::filesystem::path& root, std::string_view action) -> std::string {
    auto endpoint = name(root);
    pipe peer{CreateFileW(endpoint.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr)};
    DWORD mode = PIPE_READMODE_MESSAGE | PIPE_NOWAIT;
    if (!SetNamedPipeHandleState(peer.handle, &mode, nullptr, nullptr))
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "prepare device administration pipe");
    send(peer.handle, action);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{15};
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(peer.handle, nullptr, 0, nullptr, &available, nullptr))
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "read device administration pipe");
        if (available)
            return receive(peer.handle);
        if (std::chrono::steady_clock::now() >= deadline)
            throw std::runtime_error("Device administration pipe timed out");
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
}
} // namespace pairing
