module signals;
import std;
import sys;
import posix;

namespace cores {
struct stop_signals::state {
    sigset_t set{};
    std::atomic<bool> released{false};
    state() {
        sigemptyset(&set);
        sigaddset(&set, sys::sigint);
        sigaddset(&set, sys::sigterm);
        ::pthread_sigmask(sys::sig_block, &set, nullptr);
    }
};
stop_signals::stop_signals() : state_(std::make_unique<state>()) {}
stop_signals::~stop_signals() = default;
auto stop_signals::wait() -> bool {
    int sig = 0;
    ::sigwait(&state_->set, &sig);
    return !state_->released.load();
}
void stop_signals::release(std::jthread& waiter) {
    state_->released.store(true);
    ::pthread_kill(waiter.native_handle(), sys::sigterm);
}
}

void lifecycle::publish(phase value) {
    if (current.exchange(value) == value)
        return;
    std::string message = "STATUS=" + std::string{name(value)};
    if (value == phase::ready)
        message += "\nREADY=1";
    if (value == phase::stopping)
        message += "\nSTOPPING=1";
    posix::notify(message);
}
auto lifecycle::run(int argc, char** argv, int (*application)(int, char**), bool, std::string_view instance) -> int {
    identity = instance;
    auto result = application(argc, argv);
    if (current.load() != phase::starting)
        publish(phase::stopped);
    return result;
}
