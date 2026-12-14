export module tools:presence;
import std;
import utility;
import storage;
import mcp;

export namespace tools {

struct stored_agent {
    std::string project{}, handle{}, prompt{}, parent{}, worldline{}, last_tool{};
    std::int64_t last_call{};
    sql::encoded<std::vector<std::string>> observers{};
};
using stored_agents = sql::table<"agents", stored_agent, sql::primary_key<&stored_agent::project, &stored_agent::handle>>;

class presence {
    struct state {
        std::int64_t last_call{};
        std::multiset<std::string, std::less<>> open;
        std::set<mcp::session_key> sessions;
        std::string prompt;
        std::string parent, worldline, last_tool;
        std::set<std::string, std::less<>> observers{};
    };

public:
    using change = storage::change<stored_agents>;

    void persist(bool enabled) {
        std::lock_guard lock(mutex_);
        if (persisted_.exchange(enabled) || !enabled)
            return;
        for (auto it = handles_.begin(); it != handles_.end(); it = handles_.lower_bound({it->first.first + '\0', std::string{}}))
            capture(it->first.first);
    }

    template <std::invocable<std::string_view, std::span<const change>> write_type> void drain(std::string_view project, bool wait, write_type write) {
        std::vector<std::pair<std::string_view, std::reference_wrapper<util::ordered_log<change>>>> logs;
        {
            std::lock_guard lock(mutex_);
            for (auto& [name, log] : logs_)
                if (project.empty() || project == name)
                    logs.emplace_back(name, log);
        }
        for (auto& [name, log] : logs)
            log.get().drain(wait, [&](std::span<const change> batch) { write(name, batch); });
    }

private:
    std::mutex mutex_;
    std::int64_t oldest_{};
    using handles = std::map<std::pair<std::string, std::string>, state>;
    handles handles_;
    std::map<std::string, util::ordered_log<change>, std::less<>> logs_;
    std::atomic<bool> persisted_{};

    void record(const std::string& project, change item) {
        if (persisted_.load())
            logs_[project].push(std::move(item));
    }

    void capture(const std::string& project) {
        auto& log = logs_[project];
        log.push(storage::reset{});
        for (auto it = handles_.lower_bound({project, std::string{}}); it != handles_.end() && it->first.first == project; ++it)
            log.push(row(it->first, it->second));
    }

    static auto row(const std::pair<std::string, std::string>& key, const state& from) -> stored_agent {
        return {.project = key.first,
                .handle = key.second,
                .prompt = from.prompt,
                .parent = from.parent,
                .worldline = from.worldline,
                .last_tool = from.last_tool,
                .last_call = from.last_call,
                .observers = std::vector<std::string>{from.observers.begin(), from.observers.end()}};
    }

    auto retire(handles::iterator at, const auto& release) -> handles::iterator {
        if (!at->second.open.empty() || !at->second.sessions.empty())
            return std::next(at);
        for (const auto& observer : at->second.observers)
            release(observer);
        record(at->first.first, storage::key<stored_agents>{at->first});
        return handles_.erase(at);
    }

public:
    struct view {
        std::int64_t last_call{};
        std::vector<std::string> open;
    };

    void track(const std::string& project, const std::string& handle, std::string_view observer) {
        if (observer.empty())
            return;
        std::lock_guard lock(mutex_);
        const auto at = handles_.find({project, handle});
        if (at != handles_.end() && !at->second.observers.contains(observer)) {
            at->second.observers.emplace(observer);
            record(project, row(at->first, at->second));
        }
    }

    void expire(std::chrono::seconds idle, auto release) {
        std::lock_guard lock(mutex_);
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        if (now - oldest_ <= idle.count())
            return;
        oldest_ = now;
        for (auto it = handles_.begin(); it != handles_.end();) {
            auto& prior = it->second;
            if (!prior.open.empty() || now - prior.last_call <= idle.count()) {
                oldest_ = std::min(oldest_, prior.last_call);
                ++it;
            } else {
                prior.sessions.clear();
                it = retire(it, release);
            }
        }
    }

    void close(const mcp::session_key& session, auto release) {
        std::lock_guard lock(mutex_);
        for (auto it = handles_.begin(); it != handles_.end();)
            it = it->second.sessions.erase(session) ? retire(it, release) : std::next(it);
    }

    template <std::invocable<std::string_view> release_type> class visit {
        presence& at_;
        std::pair<std::string, std::string> key_;
        std::string tool_;
        release_type release_;

    public:
        visit(presence& at, std::chrono::seconds idle, release_type release, std::string project, std::string handle, std::string_view tool,
              std::string_view prompt, std::string_view parent, std::string_view worldline, const mcp::session_key& session)
            : at_(at), key_(std::move(project), std::move(handle)), tool_(tool), release_(release) {
            if (key_.second.empty())
                return;
            at_.expire(idle, release_);
            std::lock_guard lock(at_.mutex_);
            const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            auto& seen = at_.handles_[key_];
            seen.sessions.insert(session);
            seen.last_call = now;
            seen.open.insert(tool_);
            if (!prompt.empty())
                seen.prompt = prompt;
            if (!parent.empty())
                seen.parent = parent;
            if (!worldline.empty())
                seen.worldline = worldline;
            seen.last_tool = tool_;
            at_.record(key_.first, row(key_, seen));
        }
        visit(const visit&) = delete;
        ~visit() {
            if (key_.second.empty())
                return;
            std::lock_guard lock(at_.mutex_);
            auto handle = at_.handles_.find(key_);
            auto& open = handle->second.open;
            open.erase(open.find(tool_));
            at_.retire(handle, release_);
        }
    };

    auto of(std::string_view project, std::string_view handle) -> std::optional<view> {
        std::lock_guard lock(mutex_);
        auto it = handles_.find({std::string{project}, std::string{handle}});
        if (it == handles_.end())
            return {};
        return view{it->second.last_call, {it->second.open.begin(), it->second.open.end()}};
    }

    auto gone(std::string_view project, std::string_view handle, std::chrono::seconds idle) -> bool {
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        std::lock_guard lock(mutex_);
        const auto it = handles_.find({std::string{project}, std::string{handle}});
        return it == handles_.end() || (it->second.open.empty() && now - it->second.last_call > idle.count());
    }

    auto evict(const std::string& project) -> std::optional<std::vector<stored_agent>> {
        std::lock_guard lock(mutex_);
        const auto first = handles_.lower_bound({project, std::string{}});
        auto last = first;
        for (; last != handles_.end() && last->first.first == project; ++last)
            if (!last->second.open.empty())
                return {};
        if (!persisted_.load())
            capture(project);
        std::vector<stored_agent> out;
        for (auto it = first; it != last; ++it)
            out.push_back(row(it->first, it->second));
        handles_.erase(first, last);
        return out;
    }

    void restore(std::vector<stored_agent> from) {
        std::lock_guard lock(mutex_);
        for (auto& agent : from) {
            auto [at, added] = handles_.try_emplace({agent.project, agent.handle});
            auto& state = at->second;
            if (!added)
                continue;
            state.observers.insert_range(agent.observers.get());
            state.last_call = agent.last_call;
            state.prompt = std::move(agent.prompt);
            state.parent = std::move(agent.parent);
            state.worldline = std::move(agent.worldline);
            state.last_tool = std::move(agent.last_tool);
            oldest_ = std::min(oldest_, state.last_call);
        }
    }

    struct seen {
        std::string handle, parent, worldline, last_tool;
        std::int64_t last_call{};
        std::vector<std::string> open;
    };
    auto in(std::string_view project) -> std::vector<seen> {
        std::lock_guard lock(mutex_);
        std::vector<seen> out;
        for (const auto& [key, state] : handles_)
            if (key.first == project)
                out.push_back({key.second, state.parent, state.worldline, state.last_tool, state.last_call, {state.open.begin(), state.open.end()}});
        return out;
    }

    auto prompt(std::string_view project, std::string_view handle) -> std::string {
        std::lock_guard lock(mutex_);
        auto it = handles_.find({std::string{project}, std::string{handle}});
        return it == handles_.end() ? std::string{} : it->second.prompt;
    }
};
}
