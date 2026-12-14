module posix;
import std;
import sys;
import async;
import descriptor;

namespace posix {
const std::uint64_t resident_bytes_per_unit = 1;

const int send_flags = 0;
void suppress_sigpipe(int socket) noexcept {
    int enabled = 1;
    ::setsockopt(socket, sys::sol_socket, sys::so_nosigpipe, &enabled, sizeof enabled);
}

auto try_clone_file(const std::filesystem::path& source, const std::filesystem::path& destination) -> bool {
    auto input = descriptor::open(source, sys::o_rdonly | sys::o_nofollow | sys::o_nonblock);
    if (::fclonefileat(input.get(), sys::at_fdcwd, destination.c_str(), sys::clone_noownercopy) == 0)
        return true;
    const auto error = sys::error();
    if (error == sys::enotsup || error == sys::exdev || error == sys::einval || error == sys::enosys)
        return false;
    descriptor::fail("clone into", destination, error);
}

namespace {
auto sample_process(int pid, bool children) -> std::optional<io::process_usage> {
    rusage_info_v2 resource{};
    proc_taskinfo task{};
    mach_timebase_info_data_t clock{};
    if (::proc_pid_rusage(pid, sys::rusage_info_v2, reinterpret_cast<rusage_info_t*>(&resource)) != 0 ||
        ::proc_pidinfo(pid, sys::proc_pidtaskinfo, 0, &task, sizeof task) != sizeof task || ::mach_timebase_info(&clock) != sys::kern_success ||
        clock.denom == 0)
        return {};
    auto ticks = resource.ri_user_time + resource.ri_system_time;
    if (children)
        ticks += resource.ri_child_user_time + resource.ri_child_system_time;
    auto nanos = static_cast<std::uint64_t>(static_cast<unsigned __int128>(ticks) * clock.numer / clock.denom);
    return io::process_usage{resource.ri_resident_size, nanos, static_cast<std::uint32_t>(task.pti_threadnum), 1};
}
}
auto open_descriptors() -> std::optional<std::uint64_t> { return {}; }
auto allocated_heap() -> std::optional<std::uint64_t> { return {}; }

auto process_usage(int pid, bool group) noexcept -> std::optional<io::process_usage> {
    try {
        if (!group)
            return sample_process(pid, false);
        std::vector<int> members(64);
        int bytes;
        for (;;) {
            bytes = ::proc_listpids(sys::proc_pgrp_only, static_cast<std::uint32_t>(pid), members.data(), static_cast<int>(members.size() * sizeof(int)));
            if (bytes <= 0)
                return {};
            if (static_cast<std::size_t>(bytes) < members.size() * sizeof(int))
                break;
            members.resize(members.size() * 2);
        }
        io::process_usage total;
        for (const auto member : std::span{members}.first(static_cast<std::size_t>(bytes) / sizeof(int))) {
            if (member <= 0)
                continue;
            auto sample = sample_process(member, true);
            if (!sample) {
                if (::getpgid(member) != pid)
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

auto environment() noexcept -> char**& { return *::_NSGetEnviron(); }
auto executable() -> std::filesystem::path {
    std::uint32_t size = 0;
    ::_NSGetExecutablePath(nullptr, &size);
    std::string buffer(size, '\0');
    if (::_NSGetExecutablePath(buffer.data(), &size) != 0)
        throw std::runtime_error("expected the executable path");
    return std::filesystem::canonical(buffer.c_str());
}

auto follow_parent(int parent) noexcept -> bool { return ::getppid() == parent; }
auto descriptor_bound() noexcept -> int { return ::getdtablesize(); }
auto close_inherited(int bound) noexcept -> bool {
    for (int fd = 3; fd < bound; ++fd)
        ::close(fd);
    return true;
}
auto exit_handle(int pid) -> descriptor::fd {
    descriptor::fd queue{::kqueue()};
    if (queue.get() < 0)
        throw std::system_error(sys::error(), std::generic_category(), "expected kqueue to succeed");
    if (::fcntl(queue.get(), sys::f_setfd, sys::fd_cloexec) < 0 || sys::watch_exit(queue.get(), pid) < 0)
        throw std::system_error(sys::error(), std::generic_category(), "expected the child exit to register");
    return queue;
}
auto channel(bool duplex) -> std::array<descriptor::fd, 2> {
    std::array ends{-1, -1};
    if ((duplex ? ::socketpair(sys::af_unix, sys::sock_stream, 0, ends.data()) : ::pipe(ends.data())) < 0)
        throw std::system_error(sys::error(), std::generic_category(), "expected a child channel");
    std::array result{descriptor::fd{ends[0]}, descriptor::fd{ends[1]}};
    for (const auto& end : result)
        if (::fcntl(end.get(), sys::f_setfd, sys::fd_cloexec) < 0)
            throw std::system_error(sys::error(), std::generic_category(), "expected a child channel");
    return result;
}

auto sync_filesystem(int descriptor) noexcept -> bool {
    ::sync();
    return ::fsync(descriptor) == 0;
}

void notify(std::string_view) {}
}
