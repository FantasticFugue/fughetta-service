module posix;
import std;
import sys;
import number;
import async;
import descriptor;
import host;

namespace posix {
const std::uint64_t resident_bytes_per_unit = 1024;

auto try_clone_file(const std::filesystem::path& source, const std::filesystem::path& destination) -> bool {
    auto input = descriptor::open(source, sys::o_rdonly | sys::o_nofollow | sys::o_nonblock);
    struct stat status{};
    if (::fstat(input.get(), &status) != 0)
        descriptor::fail("fstat", source);
    if (!sys::s_isreg(status.st_mode))
        throw std::system_error(sys::einval, std::generic_category(), std::format("expected {} to be a regular file to clone", source.string()));

    auto output = descriptor::open(destination, sys::o_wronly | sys::o_creat | sys::o_excl | sys::o_nofollow);
    int result;
    do {
        result = ::ioctl(output.get(), sys::ficlone, input.get());
    } while (result < 0 && sys::error() == sys::eintr);
    if (result == 0)
        return true;

    const auto error = sys::error();
    std::error_code removed;
    if (std::filesystem::remove(destination, removed); removed)
        descriptor::fail("remove the clone destination", destination, removed.value());
    if (error == sys::eopnotsupp || error == sys::enotty || error == sys::exdev || error == sys::einval || error == sys::enosys)
        return false;
    descriptor::fail("clone into", destination, error);
}

namespace {
auto sample_process(int pid, bool children) -> std::optional<io::process_usage> {
    std::ifstream file{std::format("/proc/{}/stat", pid)};
    std::string line;
    if (!std::getline(file, line))
        return {};
    auto end = line.rfind(')');
    if (end == line.npos)
        return {};
    std::istringstream fields{line.substr(end + 2)};
    std::array<std::string, 22> values;
    for (auto& value : values)
        if (!(fields >> value))
            return {};
    auto number = [&](std::size_t index) -> std::uint64_t {
        const auto value = util::parse_number<std::uint64_t>(values[index]);
        if (!value)
            throw std::runtime_error("expected a numeric process counter");
        return *value;
    };
    auto ticks = number(11) + number(12);
    if (children)
        ticks += number(13) + number(14);
    auto frequency = ::sysconf(sys::sc_clk_tck);
    auto pages = ::sysconf(sys::sc_pagesize);
    if (frequency <= 0 || pages <= 0)
        return {};
    return io::process_usage{.resident_bytes = number(21) * static_cast<std::uint64_t>(pages),
                             .cpu_nanoseconds = ticks / frequency * 1'000'000'000 + ticks % frequency * 1'000'000'000 / frequency,
                             .threads = static_cast<std::uint32_t>(number(17)),
                             .processes = 1};
}
}
auto open_descriptors() -> std::optional<std::uint64_t> {
    std::error_code error;
    std::uint64_t open = 0;
    for (auto it = std::filesystem::directory_iterator("/proc/self/fd", error); it != std::filesystem::directory_iterator{} && !error; it.increment(error))
        ++open;
    if (!error && open)
        return open - 1;
    return {};
}

auto allocated_heap() -> std::optional<std::uint64_t> {
    const auto heap = ::mallinfo2();
    return heap.uordblks + heap.hblkhd;
}

const int send_flags = sys::msg_nosignal;
void suppress_sigpipe(int) noexcept {}

auto process_usage(int pid, bool group) noexcept -> std::optional<io::process_usage> {
    try {
        if (!group)
            return sample_process(pid, false);
        io::process_usage total;
        for (auto& entry : std::filesystem::directory_iterator{"/proc"}) {
            auto name = entry.path().filename().string();
            const auto member = util::parse_number<int>(name);
            if (!member || ::getpgid(*member) != pid)
                continue;
            auto sample = sample_process(*member, true);
            if (!sample) {
                if (::getpgid(*member) != pid)
                    continue;
                return {};
            }
            total.resident_bytes += sample->resident_bytes;
            total.cpu_nanoseconds += sample->cpu_nanoseconds;
            total.threads += sample->threads;
            total.processes += sample->processes;
        }
        return total.processes ? std::optional{total} : std::nullopt;
    } catch (...) {
        return {};
    }
}

namespace {
constexpr long open_pid_call = 434;
constexpr long close_range_call = 436;
}

auto environment() noexcept -> char**& { return environ; }
auto executable() -> std::filesystem::path { return "/proc/self/exe"; }

auto follow_parent(int parent) noexcept -> bool { return ::prctl(sys::pr_set_pdeathsig, sys::sigkill) == 0 && ::getppid() == parent; }
auto descriptor_bound() noexcept -> int { return 0; }
auto close_inherited(int) noexcept -> bool { return ::syscall(close_range_call, 3u, ~0u, 0) == 0; }
auto exit_handle(int pid) -> descriptor::fd {
    descriptor::fd handle{static_cast<int>(::syscall(open_pid_call, pid, 0))};
    if (handle.get() < 0)
        throw std::system_error(sys::error(), std::system_category(), "expected pidfd_open to succeed");
    return handle;
}
auto channel(bool duplex) -> std::array<descriptor::fd, 2> {
    std::array ends{-1, -1};
    if ((duplex ? ::socketpair(sys::af_unix, sys::sock_stream | sys::sock_cloexec, 0, ends.data()) : ::pipe2(ends.data(), sys::o_cloexec)) < 0)
        throw std::system_error(sys::error(), std::system_category(), "expected a child channel");
    return {descriptor::fd{ends[0]}, descriptor::fd{ends[1]}};
}

auto sync_filesystem(int descriptor) noexcept -> bool { return ::syncfs(descriptor) == 0; }

void notify(std::string_view message) {
    const auto path = host::environment_value("NOTIFY_SOCKET");
    if (!path || path->empty())
        return;
    sockaddr_un address{};
    address.sun_family = sys::af_unix;
    auto length = path->size();
    if (length >= sizeof(address.sun_path))
        throw std::runtime_error("expected a NOTIFY_SOCKET path shorter than the unix socket address limit");
    std::memcpy(address.sun_path, path->c_str(), length + 1);
    if (path->front() == '@')
        address.sun_path[0] = '\0';
    const descriptor::fd socket{::socket(sys::af_unix, sys::sock_dgram | sys::sock_cloexec, 0)};
    if (socket.get() < 0)
        throw std::runtime_error("expected a systemd notification socket");
    const auto sent = ::sendto(socket.get(), message.data(), message.size(), sys::msg_nosignal, reinterpret_cast<sockaddr*>(&address),
                               sizeof address.sun_family + length + (path->front() != '@'));
    if (sent < 0)
        throw std::runtime_error("expected systemd to receive the lifecycle notification");
}
}
