export module evaluation;
import std;
import coroutine;
import native;
import storage;
import syntax;
export import engine;
export import inspection;

export namespace evaluation {
struct environment {
    static constexpr bool measured = true;
    using scheduler_type = native::scheduler;
    using world_type = workspaces::world;
    using store_type = cas::store;
    using database_type = storage::database;
};

class evaluator {
public:
    using scheduler_type = environment::scheduler_type;
    using world_type = environment::world_type;

    evaluator(execution::thread_pool& pool, const std::filesystem::path& root, storage::options records, std::size_t hot = 64u << 20,
              std::shared_ptr<engine::repetitions> recorder = {});
    evaluator(const evaluator&) = delete;
    ~evaluator();

    template <std::invocable run_type> auto perform(scheduler_type io, std::string_view action, std::string_view subject, run_type run) -> coroutine::task<> {
        return engine::perform(std::move(io), pool(), nodes(), action, subject, std::move(run));
    }
    static auto available(const inspection::request& query) -> bool;
    static auto observes(std::string_view path) -> bool;
    static auto validate_task(syntax::language_id language, const pipeline::task& task) -> std::optional<std::string>;
    auto inspect(scheduler_type io, const world_type& world, inspection::request query, inspection::report& out) -> coroutine::task<>;
    auto locate_declaration(scheduler_type io, const world_type& world, const std::string& path, const std::string& symbol)
        -> coroutine::task<inspection::declaration_lookup>;
    auto contracts(scheduler_type io, world_type world, std::string path, std::optional<syntax::byte_range> visible = {}) -> coroutine::task<>;
    auto conflicts(scheduler_type io, const world_type& world, const std::vector<std::string>& paths, bool subtree = false)
        -> coroutine::task<std::vector<pipeline::broken_reader>>;

    auto subscribe(world_type& world) -> engine::dependency_index::request;
    void forget(std::string_view observer);
    auto suspend(std::string_view journal) -> std::size_t;
    auto resume(std::string_view journal) -> std::size_t;
    void persist(bool enabled);
    auto write(std::string_view journal, bool wait) -> std::size_t;
    auto records() -> environment::database_type&;
    auto store() const -> environment::store_type&;
    void measure(metrics::report& into) const;
    auto statistics() const -> metrics::actions;
    auto shutdown(scheduler_type io) -> coroutine::task<>;

    template <engine::action action_type>
    auto demand(scheduler_type io, world_type world, typename action_type::subject_type subject) -> coroutine::task<engine::evaluated<action_type>>;
    template <engine::action action_type>
    auto demand_all(scheduler_type io, world_type world, std::span<const typename action_type::subject_type> subjects)
        -> coroutine::task<std::vector<engine::evaluated<action_type>>>;

private:
    auto pool() const -> execution::thread_pool&;
    auto nodes() -> engine::local_graph&;
    struct state;
    std::unique_ptr<state> state_;
};
}
