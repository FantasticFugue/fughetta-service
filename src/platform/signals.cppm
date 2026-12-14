export module signals;
import std;

export namespace cores {
class stop_signals {
public:
    stop_signals();
    stop_signals(const stop_signals&) = delete;
    ~stop_signals();
    auto wait() -> bool;
    void release(std::jthread& waiter);

private:
    struct state;
    std::unique_ptr<state> state_;
};

class signal_watch {
public:
    template <class context_type> explicit signal_watch(context_type& rt) : waiter_(&signal_watch::watch<context_type>, this, std::ref(rt)) {}
    signal_watch(const signal_watch&) = delete;
    ~signal_watch() { signals_.release(waiter_); }

private:
    template <class context_type> void watch(context_type& rt) {
        if (signals_.wait())
            rt.stop();
    }
    stop_signals signals_;
    std::jthread waiter_;
};
}

export namespace lifecycle {
auto run(int argc, char** argv, int (*application)(int, char**), bool service, std::string_view identity) -> int;
enum class phase { starting, initialized, ready, draining, stopping, stopped };
inline std::atomic<phase> current{phase::starting};
inline std::string identity;
auto name(phase value) -> std::string_view;
void publish(phase value);
}

namespace lifecycle {
auto name(phase value) -> std::string_view {
    switch (value) {
    case phase::starting:
        return "starting";
    case phase::initialized:
        return "initialized";
    case phase::ready:
        return "ready";
    case phase::draining:
        return "draining";
    case phase::stopping:
        return "stopping";
    case phase::stopped:
        return "stopped";
    }
    return "starting";
}
}
