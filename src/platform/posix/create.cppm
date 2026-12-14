module process;
import std;
import sys;
import mpmc;
import async;
import httpant.io;
import posix;
import descriptor;

namespace native_process {
namespace {
auto nonblocking(int fd, const char* what) -> native_io::handle {
    const auto flags = ::fcntl(fd, sys::f_getfl);
    if (flags < 0 || ::fcntl(fd, sys::f_setfl, flags | sys::o_nonblock) < 0)
        throw std::system_error(sys::error(), std::system_category(), std::format("expected {}", what));
    return fd;
}
}
auto standard_input() -> native_io::handle { return nonblocking(sys::stdin_fileno, "nonblocking worker stdio"); }
auto standard_output() -> native_io::handle { return nonblocking(sys::stdout_fileno, "nonblocking worker stdio"); }
namespace {
struct observation : io::process_record {};
}
auto sample(const io::process_record& process) noexcept -> std::optional<io::process_usage> { return posix::process_usage(process.pid, true); }
auto self_usage() noexcept -> std::optional<io::process_usage> { return posix::process_usage(::getpid(), false); }
auto observe() -> resource_sample {
    resource_sample out{.process = static_cast<std::uint64_t>(::getpid())};
    if (const auto usage = self_usage()) {
        out.resident_bytes = usage->resident_bytes;
        out.threads = usage->threads;
    }
    out.descriptors = posix::open_descriptors();
    out.heap_bytes = posix::allocated_heap();
    const auto nanoseconds = [](const auto& time) -> std::uint64_t {
        return static_cast<std::uint64_t>(time.tv_sec) * 1'000'000'000 + static_cast<std::uint64_t>(time.tv_usec) * 1'000;
    };
    rusage usage{};
    if (::getrusage(sys::rusage_self, &usage) == 0) {
        out.peak_resident_bytes = static_cast<std::uint64_t>(usage.ru_maxrss) * posix::resident_bytes_per_unit;
        out.user_cpu_nanoseconds = nanoseconds(usage.ru_utime);
        out.kernel_cpu_nanoseconds = nanoseconds(usage.ru_stime);
    }
    if (::getrusage(sys::rusage_children, &usage) == 0) {
        out.reaped_children_peak_resident_bytes = static_cast<std::uint64_t>(usage.ru_maxrss) * posix::resident_bytes_per_unit;
        out.reaped_children_user_cpu_nanoseconds = nanoseconds(usage.ru_utime);
        out.reaped_children_kernel_cpu_nanoseconds = nanoseconds(usage.ru_stime);
    }
    return out;
}

namespace {
class abandoned_children {
    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::list<int> children_;
    std::jthread worker_{[this](std::stop_token stop) {
        std::unique_lock held(mutex_);
        while (ready_.wait(held, stop, [&] { return !children_.empty(); })) {
            const auto pid = children_.front();
            children_.pop_front();
            held.unlock();
            while (::waitpid(pid, nullptr, 0) < 0 && sys::error() == sys::eintr) {
            }
            held.lock();
        }
    }};

public:
    static auto instance() -> abandoned_children& {
        static abandoned_children owner;
        return owner;
    }
    void reap(std::list<int>& ticket) noexcept {
        {
            std::lock_guard held(mutex_);
            children_.splice(children_.end(), ticket);
        }
        ready_.notify_one();
    }
};
}

struct child::state {
    state(native_io::engine<concurrent::queue>& engine, bool conversation) : engine(engine), conversation(conversation) {}
    abandoned_children& reaper = abandoned_children::instance();
    std::list<int> ticket{0};
    std::shared_ptr<observation> observed;
    std::shared_ptr<io::process_group> processes;
    native_io::engine<concurrent::queue>& engine;
    int pid = -1;
    stream out;
    bool conversation;
    descriptor::fd exit{-1};
    descriptor::fd lifeline{-1};
    bool reaped = false;

    void stop_observing() noexcept {
        if (observed) {
            std::lock_guard lock{observed->mutex};
            observed->live = false;
        }
    }
    void finished() noexcept {
        if (auto group = std::exchange(processes, {})) {
            std::lock_guard held{group->mutex};
            group->children.erase(pid);
        }
    }
    ~state() {
        stop_observing();
        if (pid > 0 && !reaped) {
            ::kill(-pid, sys::sigkill);
            reaper.reap(ticket);
        }
        finished();
        close_stream(engine, out);
        if (exit.get() >= 0)
            engine.cancel_file(exit.get());
    }
    auto reap() noexcept -> std::int32_t {
        stop_observing();
        ::kill(-pid, sys::sigkill);
        int status = 0;
        pid_t got{};
        do {
            got = ::waitpid(pid, &status, sys::wnohang);
        } while (got < 0 && sys::error() == sys::eintr);
        reaped = true;
        if (got == 0)
            reaper.reap(ticket);
        finished();
        if (got != pid)
            return -1;
        if (sys::wifexited(status))
            return sys::wexitstatus(status);
        if (sys::wifsignaled(status))
            return 128 + sys::wtermsig(status);
        return -1;
    }
};

namespace {
auto watch_owner(int fd, int descriptor_bound) noexcept -> bool {
    const auto group = ::getpid();
    const auto watcher = ::fork();
    if (watcher != 0)
        return watcher > 0;
    if (::dup2(fd, sys::stdin_fileno) < 0 || !posix::close_inherited(descriptor_bound)) {
        ::kill(-group, sys::sigkill);
        std::_Exit(126);
    }
    ::close(sys::stdout_fileno);
    ::close(sys::stderr_fileno);
    char byte{};
    while (::read(sys::stdin_fileno, &byte, 1) < 0 && sys::error() == sys::eintr) {
    }
    ::kill(-group, sys::sigkill);
    std::_Exit(0);
}

[[noreturn]] void refuse(std::string_view message) noexcept {
    ::write(sys::stderr_fileno, message.data(), message.size());
    std::_Exit(126);
}

void limit(int resource, std::optional<std::uint64_t> bound, std::string_view message) noexcept {
    if (!bound)
        return;
    const rlimit value{*bound, *bound};
    if (::setrlimit(resource, &value) != 0)
        refuse(message);
}

struct launch {
    char** args;
    char** envp;
    const char* dir;
    int out;
    int in;
    int file;
    int parent;
    int descriptor_bound;
    int lifeline;
};

[[noreturn]] void exec_child(const launch& with, const io::command& cmd) {
    if (!posix::follow_parent(with.parent))
        std::_Exit(126);
    ::setpgid(0, 0);
    if (with.lifeline >= 0 && !watch_owner(with.lifeline, with.descriptor_bound))
        std::_Exit(126);
    ::dup2(with.in, sys::stdin_fileno);
    ::dup2(with.file >= 0 ? with.file : with.out, sys::stdout_fileno);
    if (cmd.stdio == io::process_stdio::captured || cmd.stdio == io::process_stdio::merged)
        ::dup2(with.out, sys::stderr_fileno);
    else if (!cmd.inherit_standard_error) {
        const auto null = ::open("/dev/null", sys::o_wronly);
        if (null < 0 || ::dup2(null, sys::stderr_fileno) < 0)
            std::_Exit(126);
    }
    if (!posix::close_inherited(with.descriptor_bound))
        refuse("worker: cannot close inherited descriptors; command not started\n");
    limit(sys::rlimit_as, cmd.max_memory_bytes, "worker: cannot set RLIMIT_AS; command not started\n");
    limit(sys::rlimit_cpu, cmd.max_cpu_seconds, "worker: cannot set RLIMIT_CPU; command not started\n");
    if (::chdir(with.dir) != 0)
        std::_Exit(126);
    posix::environment() = with.envp;
    ::execvp(with.args[0], with.args);
    std::_Exit(127);
}
}

auto child::spawn(native_io::engine<concurrent::queue>& engine, const io::command& cmd) -> child {
    if (cmd.argv.empty())
        throw std::invalid_argument("expected a nonempty command to spawn");
    auto args = cmd.argv | std::views::transform([](const std::string& arg) { return const_cast<char*>(arg.c_str()); }) | std::ranges::to<std::vector>();
    args.push_back(nullptr);
    auto env_text = cmd.env ? *cmd.env | std::views::transform([](const auto& entry) { return std::format("{}={}", entry.first, entry.second); }) |
                                  std::ranges::to<std::vector>()
                            : std::vector<std::string>{};
    auto env = env_text | std::views::transform([](std::string& entry) { return entry.data(); }) | std::ranges::to<std::vector>();
    env.push_back(nullptr);
    const auto dir = cmd.cwd.string();

    const bool interactive = cmd.stdio != io::process_stdio::captured;
    auto owner = cmd.kill_group_on_owner_exit ? std::optional{posix::channel(false)} : std::nullopt;
    auto out = posix::channel(interactive);
    nonblocking(out[0].get(), "nonblocking child output");
    std::unique_ptr<std::FILE, decltype(&std::fclose)> input{nullptr, std::fclose};
    if (!cmd.standard_input.empty()) {
        input.reset(std::tmpfile());
        if (!input || std::fwrite(cmd.standard_input.data(), 1, cmd.standard_input.size(), input.get()) != cmd.standard_input.size() ||
            std::fseek(input.get(), 0, sys::seek_set) != 0)
            throw std::runtime_error("expected process input in a temporary file");
    }
    const auto null_input = interactive || input ? descriptor::fd{-1} : descriptor::open("/dev/null", sys::o_rdonly);
    const auto file = cmd.standard_output ? descriptor::open(*cmd.standard_output, sys::o_wronly | sys::o_creat | sys::o_trunc) : descriptor::fd{-1};
    auto state = std::make_unique<child::state>(engine, interactive);
    const launch with{.args = args.data(),
                      .envp = cmd.env ? env.data() : posix::environment(),
                      .dir = dir.c_str(),
                      .out = out[1].get(),
                      .in = interactive ? out[1].get()
                            : input     ? ::fileno(input.get())
                                        : null_input.get(),
                      .file = file.get(),
                      .parent = ::getpid(),
                      .descriptor_bound = posix::descriptor_bound(),
                      .lifeline = owner ? (*owner)[0].get() : -1};
    const auto pid = ::fork();
    if (pid < 0)
        throw std::system_error(sys::error(), std::system_category(), "expected fork to succeed");
    if (pid == 0)
        exec_child(with, cmd);
    ::setpgid(pid, pid);
    state->pid = pid;
    state->ticket.front() = pid;
    state->out = own_stream(out[0].release());
    state->exit = posix::exit_handle(pid);
    if (owner)
        state->lifeline = std::move((*owner)[1]);
    if (cmd.processes) {
        state->observed = std::make_shared<observation>();
        state->observed->pid = pid;
        state->processes = cmd.processes;
        std::lock_guard held{cmd.processes->mutex};
        cmd.processes->children.emplace(pid, state->observed);
    }
    return child{std::move(state)};
}

child::child(std::unique_ptr<state> state) : state_(std::move(state)) {}
child::child(child&&) noexcept = default;
auto child::operator=(child&&) noexcept -> child& = default;
child::~child() = default;
auto child::id() const noexcept -> std::int32_t { return state_->pid; }
auto child::output() const noexcept -> const stream& { return state_->out; }
auto child::input() const noexcept -> const stream& {
    static const stream empty;
    return state_->conversation ? state_->out : empty;
}
void child::close_input() noexcept {
    if (state_->conversation)
        ::shutdown(state_->out->value, sys::shut_wr);
}
auto child::reaped() const noexcept -> bool { return state_->reaped; }
void child::terminate() noexcept {
    if (!state_->reaped)
        ::kill(state_->pid, sys::sigterm);
}
void child::kill() noexcept {
    if (!state_->reaped)
        ::kill(-state_->pid, sys::sigkill);
}
void child::begin_wait(native_io::request& request) noexcept {
    request.kind = native_io::operation::readable;
    request.file = state_->exit.get();
    state_->engine.start(request);
}
auto child::reap() noexcept -> std::int32_t { return state_->reap(); }
}
