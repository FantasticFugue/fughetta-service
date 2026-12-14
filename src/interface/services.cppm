export module tools:services;
import utility;
import spdlog;
import constants;
import std;
import json;
import coroutine;
import async;
import meta;
import fields;
import mcp;
import markdown;
import configuration;
import principal;
import content;
export import workspace;
export import pipeline;
export import evaluation;
import storage;
import cas;
export import tool;
import native;
export import :presence;

export namespace tools {

using evaluation::evaluator;

class workspace_registry {
public:
    workspaces::catalog workspaces;
    presence agents;
#ifdef FUGHETTA_LIMITS
    metrics::window tool_calls, compiler_runs;
#else
    metrics::volume tool_calls, compiler_runs;
#endif

    auto statistics([[maybe_unused]] const config::limits& limits) -> metrics::report {
#ifdef FUGHETTA_LIMITS
        metrics::report result{.tool_calls = tool_calls.snapshot(limits.max_tool_calls_per_minute),
                               .compiler_runs = compiler_runs.snapshot(limits.max_compiler_runs_per_minute)};
#else
        metrics::report result{.tool_calls = tool_calls.snapshot(), .compiler_runs = compiler_runs.snapshot()};
#endif
        if (ready_.load())
            evaluator_->measure(result);
        return result;
    }

    void forget(std::string_view observer) {
        if (ready_.load())
            evaluator_->forget(observer);
    }

    auto graph(execution::thread_pool& pool, const std::filesystem::path& root) -> evaluator& {
        std::call_once(initialize_, [&] {
            auto records = workspaces.kept_in();
            records.path = (root / "evaluations.sqlite").string();
            std::filesystem::create_directories(root);
#ifdef BUILD_TESTING
            evaluator_ = std::make_unique<evaluator>(pool, root, std::move(records), 64u << 20, repetitions_);
#else
            evaluator_ = std::make_unique<evaluator>(pool, root, std::move(records));
#endif
            evaluator_->records().migrate<stored_agents>();
            evaluator_->persist(persisted_.load());
            ready_.store(true);
        });
        return *evaluator_;
    }

    void write_through(bool enabled) {
        std::lock_guard held(suspending_);
        persisted_.store(enabled);
        agents.persist(enabled);
        if (ready_.load())
            evaluator_->persist(enabled);
    }

    auto persisted() const -> bool { return persisted_.load(); }

    auto ready() const -> bool { return ready_.load(); }

    auto shutdown(native::scheduler io) -> coroutine::task<> {
        if (ready_.load())
            co_await evaluator_->shutdown(io);
    }

    struct flush_guard {
        workspace_registry& registry;
        execution::thread_pool& pool;
        const std::filesystem::path& root;
        flush_guard(workspace_registry& owner, execution::thread_pool& workers, const std::filesystem::path& dir) : registry(owner), pool(workers), root(dir) {}
        flush_guard(const flush_guard&) = delete;
        ~flush_guard() {
            if (!registry.ready() || !registry.persisted())
                return;
            try {
                registry.flush(pool, root);
            } catch (const std::exception& failure) {
                spdlog::error("shutdown flush failed: {}", failure.what());
            } catch (...) {
            }
        }
    };

    void flush(execution::thread_pool& pool, const std::filesystem::path& root, std::string_view project = {}) {
        auto& records = graph(pool, root).records();
        agents.drain(project, !project.empty(), [&](std::string_view name, std::span<const presence::change> batch) {
            records.apply<stored_agents>(
                batch, [&](std::type_identity<stored_agents>) { return records.select<stored_agents>(sql::eq<&stored_agent::project>(std::string{name})); });
        });
        if (project.empty())
            evaluator_->write({}, false);
    }

    auto suspend(execution::thread_pool& pool, const std::filesystem::path& root, const std::string& project) -> bool {
        std::lock_guard held(suspending_);
        auto present = agents.evict(project);
        if (!present)
            return false;
        const auto journals = workspaces.suspend(root / "views" / project);
        if (!journals) {
            agents.restore(std::move(*present));
            return false;
        }
        try {
            flush(pool, root, project);
        } catch (...) {
            agents.restore(std::move(*present));
            throw;
        }
        for (const auto& journal : *journals) {
            evaluator_->suspend(journal);
            live_.erase(journal);
        }
        live_.erase("agents/" + project);
        return true;
    }

    void resume(execution::thread_pool& pool, const std::filesystem::path& root, const std::string& project, std::string_view journal = {}) {
        std::lock_guard held(suspending_);
        if (!journal.empty() && live_.emplace(journal).second)
            graph(pool, root).resume(journal);
        if (!live_.insert("agents/" + project).second)
            return;
        agents.restore(graph(pool, root).records().select<stored_agents>(sql::eq<&stored_agent::project>(project)));
    }

    auto objects(const std::filesystem::path& root) -> const cas::directory& {
        std::call_once(open_objects_, [&] { objects_.emplace(root / "objects"); });
        return *objects_;
    }

    auto evaluations(native::scheduler io, execution::thread_pool& pool, const std::filesystem::path& root)
        -> coroutine::task<std::reference_wrapper<evaluator>> {
        if (ready_.load())
            co_return std::ref(*evaluator_);
        co_return co_await io::blocking(io, pool, [&] { return std::ref(graph(pool, root)); });
    }

#ifdef BUILD_TESTING
    auto repetitions() const -> const std::shared_ptr<engine::repetitions>& { return repetitions_; }
    void set_idle_override(std::chrono::seconds seconds) noexcept {
        idle_override_.store(seconds.count(), std::memory_order_relaxed);
        has_idle_override_.store(true, std::memory_order_release);
    }
    auto idle_override() const noexcept -> std::optional<std::chrono::seconds> {
        if (!has_idle_override_.load(std::memory_order_acquire))
            return std::nullopt;
        return std::chrono::seconds{idle_override_.load(std::memory_order_relaxed)};
    }
#endif

private:
    std::mutex suspending_;
    std::set<std::string, std::less<>> live_;
    std::once_flag initialize_, open_objects_;
    std::optional<cas::directory> objects_;
    std::unique_ptr<evaluator> evaluator_;
    std::atomic<bool> ready_{}, persisted_{};
#ifdef BUILD_TESTING
    std::shared_ptr<engine::repetitions> repetitions_ = std::make_shared<engine::repetitions>();
    std::atomic<bool> has_idle_override_{};
    std::atomic<std::int64_t> idle_override_{};
#endif
};

struct settings {
    config::store& store;
    std::mutex& store_mutex;
    cores::io_context<native::context>& rt;
    std::size_t core;
    std::optional<std::reference_wrapper<config::slots>> slots{};

    auto current() const -> config::store::snapshot { return slots ? slots->get().current(core) : store.current(); }

    void publish() const {
        if (!slots)
            return;
        auto snap = store.current();
        for (std::size_t c = 0; c < rt.size(); ++c)
            if (c == core)
                slots->get().set(c, snap);
            else
                rt.post(c, [slots = *slots, c, snap]() noexcept { slots.get().set(c, snap); });
    }

    template <class callable_type> void edit(callable_type&& fn) const {
        {
            std::lock_guard lock(store_mutex);
            fn(store);
        }
        publish();
    }
};

struct services {
    settings config;
    native::scheduler& io;
    execution::thread_pool& disk_pool;
    workspace_registry& registry;
    std::filesystem::path storage_root;

    std::chrono::seconds agent_idle = constants::agent_idle;

    auto idle_timeout() const noexcept -> std::chrono::seconds {
#ifdef BUILD_TESTING
        if (const auto overridden = registry.idle_override())
            return *overridden;
#endif
        return agent_idle;
    }

    auto evaluations() const -> coroutine::task<std::reference_wrapper<evaluator>> { return registry.evaluations(io, disk_pool, storage_root); }

    auto project_dir(std::string_view project) const -> std::filesystem::path {
        const auto doc = config.store.current();
        const auto found = doc->find(project);
        if (!found)
            throw config::not_found(std::format("expected a project named '{}'", project));
        if (const auto& root = found->get().root; root && !root->empty())
            return std::filesystem::path{*root};
        return storage_root / "projects" / std::string{project};
    }

    auto workspace(std::string_view project, std::string_view worldline) const -> std::shared_ptr<workspaces::workspace> {
        config::check_name("project", project);
        if (worldline.empty())
            throw std::invalid_argument("expected the call to name a worldline");
        config::check_name("worldline", worldline);
        auto space = registry.workspaces.get(project_dir(project), storage_root / "views" / project, std::string{worldline}, storage_root);
        registry.resume(disk_pool, storage_root, std::string{project}, space->journal());
        return space;
    }

    auto present(std::string_view project) const -> std::vector<presence::seen> {
        registry.resume(disk_pool, storage_root, std::string{project});
        return registry.agents.in(project);
    }

    auto written() const -> coroutine::task<> {
        if (!registry.persisted())
            co_return;
        try {
            co_await io::blocking(io, disk_pool, [&] { registry.flush(disk_pool, storage_root); });
        } catch (const std::exception& failure) {
            spdlog::error("write-through keeps its changes queued after a failed write: {}", failure.what());
        }
    }

    auto suspend(std::string_view project) const -> bool {
        config::check_name("project", project);
        return registry.suspend(disk_pool, storage_root, std::string{project});
    }

    auto create_worldlines(std::string_view project, std::string_view from, std::size_t count) const -> std::vector<std::string> {
        config::check_name("project", project);
        if (!from.empty())
            config::check_name("worldline", from);
        return registry.workspaces.create(project_dir(project), storage_root / "views" / project, storage_root, std::string{from}, count);
    }
};
}
