module evaluation;
import std;
import coroutine;
import native;
import storage;
import syntax;
import analysis;

namespace evaluation {
using kernel_type = analysis::kernel<environment>;

struct evaluator::state {
    cas::memory hot;
    cas::local cold;
    environment::store_type store{hot, cold};
    storage::database database;
    kernel_type kernel;

    state(execution::thread_pool& pool, const std::filesystem::path& root, storage::options records, std::size_t capacity,
          const std::shared_ptr<engine::repetitions>& recorder)
        : hot(capacity), cold(cas::directory{root / "objects", recorder}, pool), database(std::move(records)), kernel(store, database, pool, {}, recorder) {}
};

evaluator::evaluator(execution::thread_pool& pool, const std::filesystem::path& root, storage::options records, std::size_t hot,
                     std::shared_ptr<engine::repetitions> recorder)
    : state_(std::make_unique<state>(pool, root, std::move(records), hot, recorder)) {}

evaluator::~evaluator() = default;

auto evaluator::pool() const -> execution::thread_pool& { return state_->kernel.pool(); }

auto evaluator::nodes() -> engine::local_graph& { return state_->kernel.local_nodes; }

auto evaluator::available(const inspection::request& query) -> bool { return analysis::domains::available(query); }

auto evaluator::observes(std::string_view path) -> bool { return analysis::domains::observes(path); }

auto evaluator::validate_task(syntax::language_id language, const pipeline::task& task) -> std::optional<std::string> {
    return analysis::domains::validate_task(language, task);
}

auto evaluator::inspect(scheduler_type io, const world_type& world, inspection::request query, inspection::report& out) -> coroutine::task<> {
    return analysis::domains::inspect(state_->kernel, io, world, std::move(query), out);
}

auto evaluator::locate_declaration(scheduler_type io, const world_type& world, const std::string& path, const std::string& symbol)
    -> coroutine::task<inspection::declaration_lookup> {
    return analysis::domains::locate_declaration(state_->kernel, io, world, path, symbol);
}

auto evaluator::contracts(scheduler_type io, world_type world, std::string path, std::optional<syntax::byte_range> visible) -> coroutine::task<> {
    co_await analysis::domains::contracts(state_->kernel, io, std::move(world), std::move(path), visible);
}

auto evaluator::conflicts(scheduler_type io, const world_type& world, const std::vector<std::string>& paths, bool subtree)
    -> coroutine::task<std::vector<pipeline::broken_reader>> {
    return pipeline::conflicts(state_->kernel, io, world, paths, subtree);
}

auto evaluator::subscribe(world_type& world) -> engine::dependency_index::request { return state_->kernel.subscribe(world); }

void evaluator::forget(std::string_view observer) { state_->kernel.forget(observer); }

auto evaluator::suspend(std::string_view journal) -> std::size_t { return state_->kernel.suspend(journal); }

auto evaluator::resume(std::string_view journal) -> std::size_t { return state_->kernel.resume(journal); }

void evaluator::persist(bool enabled) { state_->kernel.persist(enabled); }

auto evaluator::write(std::string_view journal, bool wait) -> std::size_t { return state_->kernel.write(journal, wait); }

auto evaluator::records() -> environment::database_type& { return state_->kernel.records(); }

auto evaluator::store() const -> environment::store_type& { return state_->store; }

void evaluator::measure(metrics::report& into) const {
    into.evaluations = state_->kernel.statistics();
    into.records = state_->kernel.record_statistics();
    into.content_store = state_->kernel.store().statistics();
}

auto evaluator::statistics() const -> metrics::actions { return state_->kernel.statistics(); }

auto evaluator::shutdown(scheduler_type io) -> coroutine::task<> { return state_->kernel.shutdown(io); }

template <engine::action action_type>
auto evaluator::demand(scheduler_type io, world_type world, typename action_type::subject_type subject) -> coroutine::task<engine::evaluated<action_type>> {
    return state_->kernel.template demand<action_type>(io, std::move(world), std::move(subject));
}

template <engine::action action_type>
auto evaluator::demand_all(scheduler_type io, world_type world, std::span<const typename action_type::subject_type> subjects)
    -> coroutine::task<std::vector<engine::evaluated<action_type>>> {
    return state_->kernel.template demand_all<action_type>(io, std::move(world), subjects);
}

template <class kernel_type> struct entries;
template <class... actions_type> struct entries<engine::kernel<environment, actions_type...>> {
    static constexpr std::tuple table{&evaluator::demand<actions_type>..., &evaluator::demand_all<actions_type>...};
};
template struct entries<kernel_type>;
}
