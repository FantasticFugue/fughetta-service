module;
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

module administration;
import std;

namespace administration {
namespace {
struct descriptor {
    int fd;
    ~descriptor() {
        if (fd != -1)
            ::close(fd);
    }
    descriptor(const descriptor&) = delete;
    explicit descriptor(int value) : fd(value) {
        if (fd == -1)
            throw std::system_error(errno, std::generic_category(), "local administration socket");
        if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
            const auto error = errno;
            ::close(fd);
            throw std::system_error(error, std::generic_category(), "set close-on-exec for local administration socket");
        }
    }
};

// A directory only this account can enter, for sockets whose path under the instance root is too long to bind.
auto private_directory() -> std::filesystem::path {
    auto directory = std::filesystem::temp_directory_path() / std::format("fughetta-{}", ::getuid());
    if (::mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST)
        throw std::system_error(errno, std::generic_category(), "create " + directory.string());
    struct stat seen{};
    if (::lstat(directory.c_str(), &seen) != 0)
        throw std::system_error(errno, std::generic_category(), "inspect " + directory.string());
    if (!S_ISDIR(seen.st_mode) || seen.st_uid != ::getuid() || (seen.st_mode & 077) != 0)
        throw std::runtime_error(directory.string() + " is not a private directory of this account");
    return directory;
}

auto address(const std::filesystem::path& root) -> sockaddr_un {
    sockaddr_un local{};
    local.sun_family = AF_UNIX;
    auto path = (root / "admin.sock").string();
    // Server and client are the same program, so the hash of the root names the same socket for both.
    if (path.size() >= sizeof local.sun_path)
        path = (private_directory() /
                std::format("{:016x}.sock", std::hash<std::string>{}(std::filesystem::weakly_canonical(std::filesystem::absolute(root)).string())))
                   .string();
    if (path.size() >= sizeof local.sun_path)
        throw std::invalid_argument("Local administration socket path is too long");
    std::ranges::copy(path, local.sun_path);
    return local;
}

void send(int fd, std::string_view text) {
    while (!text.empty()) {
#if defined(MSG_NOSIGNAL)
        const auto count = ::send(fd, text.data(), text.size(), MSG_NOSIGNAL);
#else
        const auto count = ::send(fd, text.data(), text.size(), 0);
#endif
        if (count == -1 && errno == EINTR)
            continue;
        if (count <= 0)
            throw std::system_error(errno, std::generic_category(), "write local administration socket");
        text.remove_prefix(static_cast<std::size_t>(count));
    }
}

auto receive(int fd, std::size_t limit, int timeout) -> std::string {
    std::string data;
    for (;;) {
        pollfd wait{fd, POLLIN, 0};
        if (::poll(&wait, 1, timeout) <= 0)
            throw std::runtime_error("Local administration socket timed out");
        std::array<char, 4096> buffer;
        const auto count = ::read(fd, buffer.data(), buffer.size());
        if (count == -1 && errno == EINTR)
            continue;
        if (count < 0)
            throw std::system_error(errno, std::generic_category(), "read local administration socket");
        if (!count)
            return data;
        if (data.size() + static_cast<std::size_t>(count) > limit)
            throw std::runtime_error("Local administration message is too large");
        data.append(buffer.data(), static_cast<std::size_t>(count));
    }
}

void protect(int fd) {
#if defined(SO_NOSIGPIPE)
    int enabled = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof enabled);
#else
    (void)fd;
#endif
}
} // namespace

void prepare(const std::filesystem::path& root) {
    struct stat info{};
    if (::lstat(root.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() || ::chmod(root.c_str(), 0700) != 0)
        throw std::runtime_error("Administration state needs a private directory owned by the service account");
    // Threads started here may run before the service signal watcher and must inherit its mask.
    sigset_t signals{};
    ::sigemptyset(&signals);
    ::sigaddset(&signals, SIGINT);
    ::sigaddset(&signals, SIGTERM);
    if (const auto error = ::pthread_sigmask(SIG_BLOCK, &signals, nullptr); error)
        throw std::system_error(error, std::generic_category(), "block service signals for local administration");
}

void serve(const std::filesystem::path& root, std::string_view, const limits& bounds, std::stop_token stop, std::promise<void>& ready, const handler& handle) {
    auto local = address(root);
    descriptor listener{::socket(AF_UNIX, SOCK_STREAM, 0)};
    ::unlink(local.sun_path);
    if (::bind(listener.fd, reinterpret_cast<const sockaddr*>(&local), sizeof local) != 0)
        throw std::system_error(errno, std::generic_category(), "bind local administration socket");
    struct remove_socket {
        const char* path;
        ~remove_socket() { ::unlink(path); }
    } cleanup{local.sun_path};
    if (::chmod(local.sun_path, 0600) != 0 || ::listen(listener.fd, 4) != 0)
        throw std::system_error(errno, std::generic_category(), "prepare local administration socket");
    ready.set_value();
    while (!stop.stop_requested()) {
        pollfd wait{listener.fd, POLLIN, 0};
        if (::poll(&wait, 1, 100) != 1)
            continue;
        try {
            descriptor peer{::accept(listener.fd, nullptr, nullptr)};
            protect(peer.fd);
            auto incoming = receive(peer.fd, bounds.request, static_cast<int>(bounds.receive.count()));
            send(peer.fd, handle(incoming));
        } catch (const std::exception&) {
            continue;
        }
    }
}

auto request(const std::filesystem::path& root, std::string_view, std::string_view message, const limits& bounds) -> std::string {
    auto local = address(root);
    descriptor peer{::socket(AF_UNIX, SOCK_STREAM, 0)};
    protect(peer.fd);
    if (::connect(peer.fd, reinterpret_cast<const sockaddr*>(&local), sizeof local) != 0)
        throw std::system_error(errno, std::generic_category(), "connect local administration socket");
    send(peer.fd, message);
    ::shutdown(peer.fd, SHUT_WR);
    return receive(peer.fd, bounds.response, static_cast<int>(bounds.wait.count()));
}
} // namespace administration
