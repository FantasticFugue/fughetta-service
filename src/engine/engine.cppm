export module engine;
import std;
import fields;
import canonical;
import content;
import storage;
import coroutine;
import singleflight;
export import cas;
export import metrics;
export import dependencies;

export namespace engine {
struct record {
    std::string action;
    content::hash subject, input, output;
    std::vector<read> reads{};

    struct remembered {
        std::mutex mutex;
        std::weak_ptr<const dependency_graph> graph;
        auto load() -> provenance {
            std::lock_guard lock(mutex);
            return graph.lock();
        }
        void store(const provenance& facts) {
            std::lock_guard lock(mutex);
            graph = facts;
        }
    };
    std::shared_ptr<remembered> dependencies = std::make_shared<remembered>();

    auto variable_reads() const -> std::span<const read> {
        return {reads.begin(), std::ranges::partition_point(reads, [](const read& seen) { return seen.kind != read_kind::immutable; })};
    }

    std::string reads_key{};
    std::uint64_t weight{};
};

template <execution::scheduler scheduler_type, std::invocable run_type>
auto perform(scheduler_type scheduler, execution::thread_pool& pool, local_graph& graph, std::string_view action, std::string_view subject, run_type run)
    -> coroutine::task<> {
    co_await io::blocking(scheduler, pool, [&] {
        calculation task{action, subject, std::ref(graph)};
        run();
        task.finish();
    });
}

struct evaluation_row {
    std::string action{}, subject{}, input{}, reads_digest{}, output{};
    sql::bytes reads{};
    std::int64_t at{};
};
using evaluations = sql::table<"evaluations", evaluation_row,
                               sql::primary_key<&evaluation_row::action, &evaluation_row::subject, &evaluation_row::input, &evaluation_row::reads_digest>,
                               sql::index<sql::asc<&evaluation_row::action>, sql::asc<&evaluation_row::subject>, sql::asc<&evaluation_row::input>,
                                          sql::desc<&evaluation_row::at>, sql::asc<&evaluation_row::reads_digest>>>;

template <class payload_type, class issue_type> struct outcome {
    std::optional<payload_type> value{};
    std::vector<issue_type> diagnostics{};
    explicit operator bool() const noexcept { return value.has_value(); }
};

struct cycle_error : std::logic_error {
    using std::logic_error::logic_error;
};

template <class action_type>
concept action = requires {
    { action_type::name } -> std::convertible_to<std::string_view>;
    { action_type::revision } -> std::convertible_to<std::uint32_t>;
    typename action_type::subject_type;
    typename action_type::value_type;
    typename action_type::diagnostic_type;
};
template <action action_type> using outcome_of = outcome<typename action_type::value_type, typename action_type::diagnostic_type>;

template <action action_type> consteval auto tag_size() -> std::size_t {
    std::size_t digits = 1;
    for (std::uint32_t rest = action_type::revision; rest >= 10; rest /= 10)
        ++digits;
    return std::string_view{action_type::name}.size() + 1 + digits;
}
template <action action_type>
inline constexpr std::array<char, tag_size<action_type>()> tag_text = [] consteval {
    std::array<char, tag_size<action_type>()> out{};
    const std::string_view name{action_type::name};
    std::ranges::copy(name, out.begin());
    out[name.size()] = '/';
    std::uint32_t rest = action_type::revision;
    for (auto at = out.size(); at > name.size() + 1; rest /= 10)
        out[--at] = static_cast<char>('0' + rest % 10);
    return out;
}();
template <action action_type> inline constexpr std::string_view tag{tag_text<action_type>.data(), tag_text<action_type>.size()};

template <action action_type> struct evaluated {
    std::shared_ptr<const outcome_of<action_type>> outcome{};
    content::ref<outcome_of<action_type>> digest{};
    provenance dependencies{};
    explicit operator bool() const noexcept { return static_cast<bool>(outcome); }
    auto operator->() const noexcept -> const outcome_of<action_type>* { return outcome.get(); }
};

template <action action_type> inline constexpr read_kind kind_of = read_kind::derived;
template <action action_type>
    requires requires {
        { action_type::kind } -> std::convertible_to<read_kind>;
    }
inline constexpr read_kind kind_of<action_type> = action_type::kind;

struct identity {
    content::hash digest{};
    original bytes{};
    explicit operator bool() const noexcept { return static_cast<bool>(bytes); }
};
template <class value_type> auto identify(const value_type& value) -> identity {
    auto bytes = std::make_shared<const std::string>(canonical::write(value));
    auto digest = content::hash_of(*bytes);
    return {std::move(digest), std::move(bytes)};
}
template <action action_type> auto producer_of(const typename action_type::subject_type& subject) -> producer {
    auto [digest, bytes] = identify(subject);
    return {std::string{tag<action_type>}, std::move(digest), std::move(bytes)};
}
template <action action_type> auto node_of(const identity& subject, projection view = {}) -> node_id {
    return node_id{evaluation{std::string{tag<action_type>}, subject.digest, std::move(view), subject.bytes}};
}
template <class query_type> auto selected(const query_type& query) -> projection {
    auto [digest, bytes] = identify(query);
    return part::selection{std::move(digest), std::move(bytes)};
}

struct caller {
    std::string_view action{};
    std::string node{};
    auto empty() const noexcept -> bool { return node.empty(); }
};
using originals = std::vector<std::pair<content::hash, original>>;

inline void collect(const node_id& node, originals& out) {
    const auto key = node.as<evaluation>();
    if (!key)
        return;
    out.emplace_back(key->subject, key->spelled.get());
    if (const auto chosen = std::get_if<part::selection>(&key->view))
        out.emplace_back(chosen->digest, chosen->query.get());
}

template <action action_type> auto projected(const evaluated<action_type>& node, const projection& view) -> content::hash {
    if (const auto chosen = std::get_if<part::selection>(&view)) {
        if constexpr (requires { typename action_type::selection_type; }) {
            const auto& bytes = chosen->query.get();
            const auto query = bytes ? canonical::read<typename action_type::selection_type>(*bytes) : std::nullopt;
            if (!query) [[unlikely]]
                throw std::invalid_argument(std::format("expected a readable {} selection", std::string_view{action_type::name}));
            return content::refer(action_type::select(*node.outcome, *query)).blob();
        } else
            throw std::invalid_argument(std::format("expected {} to declare selections", std::string_view{action_type::name}));
    }
    if (std::holds_alternative<part::whole>(view) || !node.outcome->value)
        return node.digest.blob();
    if constexpr (requires { action_type::project(*node.outcome, view); })
        return action_type::project(*node.outcome, view);
    else if constexpr (requires { action_type::project(*node.outcome->value, view); })
        return action_type::project(*node.outcome->value, view);
    else
        throw std::invalid_argument(std::format("expected {} to declare projections", std::string_view{action_type::name}));
}

struct budgets {
    std::uint64_t record_bytes = 64u << 20;
    std::uint64_t value_bytes = 256u << 20;
};

template <class parser> struct parsed_source {
    template <class context_type> static auto input(context_type& context, const std::string& path) -> coroutine::task<content::hash> {
        co_await context.read(input::exists{path});
        co_return (co_await context.template parse<parser>(path)).digest.blob();
    }

    template <class context_type, class derived = parser>
    static auto run(context_type& context, const std::string& path) -> coroutine::task<outcome_of<derived>> {
        const auto parsed = co_await context.template parse<derived>(path);
        co_return *parsed.outcome;
    }
};

template <class kernel_type> class context {
public:
    using scheduler_type = typename kernel_type::scheduler_type;
    using world_type = typename kernel_type::world_type;

    using traversal = typename kernel_type::traversal;

    context(kernel_type& kernel, scheduler_type scheduler, world_type world, caller node, std::shared_ptr<traversal> visit = {})
        : kernel_(kernel), scheduler_(std::move(scheduler)), world_(std::move(world)), node_(std::move(node)),
          visit_(visit ? std::move(visit) : std::make_shared<traversal>()) {}

    auto scheduler() const -> const scheduler_type& { return scheduler_; }
    auto world() const -> const world_type& { return world_; }
    auto store() const -> typename kernel_type::store_type& { return kernel_.get().store(); }
    auto pool() const -> execution::thread_pool& { return kernel_.get().pool(); }
    auto admit() const -> coroutine::semaphore::acquire_sender<scheduler_type> { return kernel_.get().admit(scheduler_); }
    template <action action_type> auto implementation() const -> action_type& { return kernel_.get().template implementation<action_type>(); }

    template <class compute> auto local(std::string_view name, const std::string& subject, compute fn) -> coroutine::task<std::invoke_result_t<compute&>> {
        edge input;
        auto result = co_await io::blocking(scheduler_, pool(), [&] {
            calculation node{name, subject, std::ref(kernel_.get().local_nodes)};
            auto value = fn();
            input = node.finish();
            return value;
        });
        note(std::move(input.fact), std::move(input.inputs));
        co_return result;
    }

    void measure(metrics::measurements& work)
        requires kernel_type::measured
    {
        measurements_ = work;
    }

    auto native_work() const -> std::conditional_t<kernel_type::measured, std::optional<metrics::intervals::scope>, std::monostate> {
        if constexpr (kernel_type::measured)
            return measurements_ ? std::optional<metrics::intervals::scope>{std::in_place, measurements_->get().native}
                                 : std::optional<metrics::intervals::scope>{};
        else
            return std::monostate{};
    }

    void record_reused_declarations(std::uint64_t count) const {
        tally([&](auto& work) { work.reused_declarations.add(count); });
    }

    auto publish(cas::blob bytes, cas::layout placement = cas::layout::file) const -> coroutine::task<content::hash> {
        tally([&](auto& work) { work.add(bytes->size()); });
        auto key = co_await store().put(scheduler_, std::move(bytes), placement);
        if (auto& recorder = kernel_.get().recorder_) [[unlikely]]
            recorder->published(node_.action, key);
        co_return key;
    }

    auto save_product(std::string_view bytes) const -> content::hash {
        tally([&](auto& work) { work.add(bytes.size()); });
        auto key = store().local_files().save(bytes);
        if (auto& recorder = kernel_.get().recorder_) [[unlikely]]
            recorder->published(node_.action, key);
        return key;
    }

    template <action parser> auto parse(const std::string& path) -> coroutine::task<evaluated<parser>> {
        auto result = co_await kernel_.get().template parse<parser>(scheduler_, world_, path, visit_);
        if (result.dependencies)
            for (const auto& dep : result.dependencies->facts)
                note(dep.fact, dep.inputs);
        co_return result;
    }

    auto take_dependencies() -> provenance { return kernel_.get().interests.traces.share(std::move(dependencies_)); }

    auto finish(record& entry) -> provenance {
        auto graph = take_dependencies();
        std::ranges::sort(immutable_, {}, [](const engine::read& item) { return std::tie(item.node, item.digest); });
        immutable_.erase(std::ranges::unique(immutable_).begin(), immutable_.end());
        entry.reads.reserve((graph ? graph->facts.size() : 0) + immutable_.size());
        if (graph)
            for (const auto& item : graph->facts)
                entry.reads.push_back(item.fact);
        entry.reads.append_range(std::views::as_rvalue(immutable_));
        entry.dependencies->store(graph);
        return graph;
    }

    template <action action_type> auto stage(typename action_type::subject_type subject) -> coroutine::task<evaluated<action_type>> {
        auto node = co_await kernel_.get().template demand<action_type>(scheduler_, world_, std::move(subject), node_, visit_);
        if (node.dependencies)
            for (const auto& edge : node.dependencies->facts)
                note(edge.fact, edge.inputs);
        co_return node;
    }

    template <action action_type, bool digest_only = false>
    auto read(typename action_type::subject_type subject, projection view = {})
        -> coroutine::task<std::conditional_t<digest_only, content::hash, evaluated<action_type>>> {
        auto id = identify(subject);
        auto key = node_of<action_type>(id, view);
        auto& item = visit_->lookup(kind_of<action_type>, key);
        if constexpr (digest_only) {
            if (item.ready.load(std::memory_order_acquire)) [[likely]] {
                note({kind_of<action_type>, std::move(key), item.digest}, item.inputs);
                co_return item.digest;
            }
        }
        auto node = co_await kernel_.get().template demand<action_type>(scheduler_, world_, std::move(subject), node_, visit_, std::move(id));
        item.publish([&] { return projected(node, view); }, node.dependencies);
        note({kind_of<action_type>, std::move(key), item.digest}, item.inputs);
        if constexpr (digest_only)
            co_return item.digest;
        else
            co_return node;
    }

    template <action action_type>
    auto project(const typename action_type::subject_type& subject, const evaluated<action_type>& node, const projection& view) -> content::hash {
        auto key = node_of<action_type>(identify(subject), view);
        auto& item = visit_->lookup(kind_of<action_type>, key);
        item.publish([&] { return projected(node, view); }, node.dependencies);
        note({kind_of<action_type>, std::move(key), item.digest}, item.inputs);
        return item.digest;
    }

    template <action action_type>
    auto select(typename action_type::subject_type subject, typename action_type::selection_type query)
        -> coroutine::task<decltype(action_type::select(std::declval<const outcome_of<action_type>&>(), query))> {
        auto id = identify(subject);
        auto key = node_of<action_type>(id, selected(query));
        auto node = co_await kernel_.get().template demand<action_type>(scheduler_, world_, std::move(subject), node_, visit_, std::move(id));
        auto chosen = action_type::select(*node.outcome, query);
        auto& item = visit_->lookup(kind_of<action_type>, key);
        item.publish([&] { return content::refer(chosen).blob(); }, node.dependencies);
        note({kind_of<action_type>, std::move(key), item.digest}, item.inputs);
        co_return chosen;
    }

    template <action action_type>
    auto read_all(std::vector<typename action_type::subject_type> subjects, projection view = {}) -> coroutine::task<std::vector<evaluated<action_type>>> {
        auto nodes = co_await kernel_.get().template demand_all<action_type>(scheduler_, world_, subjects, node_, visit_);
        for (auto&& [subject, node] : std::views::zip(subjects, nodes))
            project<action_type>(subject, node, view);
        co_return nodes;
    }

    template <action action_type, class subject_of>
        requires std::same_as<std::invoke_result_t<subject_of&, std::size_t, std::span<const evaluated<action_type>>>, typename action_type::subject_type>
    auto chain(std::span<const std::vector<std::size_t>> dependencies, std::span<const std::size_t> wanted, subject_of make, projection view = {})
        -> coroutine::task<std::vector<evaluated<action_type>>> {
        std::vector<std::optional<typename action_type::subject_type>> subjects(dependencies.size());
        std::vector<evaluated<action_type>> nodes(dependencies.size());
        const auto settled = std::make_unique<std::atomic<bool>[]>(dependencies.size());
        coroutine::singleflight<std::size_t, void> flights;
        const auto pull = [&](this const auto& self, std::size_t index) -> coroutine::task<> {
            if (settled[index].load(std::memory_order_acquire)) [[likely]]
                co_return;
            co_await flights.run(index, scheduler_, [&, index]() -> coroutine::task<> {
                if (settled[index].load(std::memory_order_acquire)) [[unlikely]]
                    co_return;
                co_await coroutine::when_all(dependencies[index] | std::views::transform(std::cref(self)));
                if (std::ranges::all_of(dependencies[index], [&](std::size_t dependency) { return nodes[dependency] && nodes[dependency]->value; }))
                    [[likely]] {
                    subjects[index] = make(index, std::span<const evaluated<action_type>>{nodes});
                    nodes[index] = co_await kernel_.get().template demand<action_type>(scheduler_, world_, *subjects[index], node_, visit_);
                }
                settled[index].store(true, std::memory_order_release);
            });
        };
        co_await coroutine::finally(coroutine::when_all(wanted | std::views::transform(std::cref(pull))), flights.shutdown(scheduler_));
        for (auto&& [subject, node] : std::views::zip(subjects, nodes))
            if (node)
                project<action_type>(*subject, node, view);
        co_return nodes;
    }

    auto read(read_kind kind, node_id key) -> coroutine::task<content::hash> {
        provenance inputs;
        const auto digest = co_await kernel_.get().answer(scheduler_, world_, kind, key, node_, inputs, visit_);
        if (!digest) [[unlikely]]
            throw std::runtime_error("expected the subject of a read evaluation in the content store");
        note({kind, std::move(key), *digest}, std::move(inputs));
        co_return *digest;
    }
    auto read(world_input given) -> coroutine::task<content::hash> { return read(read_kind::environment, node_id{std::move(given)}); }

    auto look(std::vector<world_input> keys) -> coroutine::task<std::vector<content::hash>> {
        co_return co_await io::blocking(scheduler_, pool(), [world = world_, keys = std::move(keys)] {
            return keys | std::views::transform([&](const world_input& key) { return world.look(key); }) | std::ranges::to<std::vector>();
        });
    }

    void adopt(std::vector<engine::read> seen) {
        const auto begin = dependencies_.size();
        dependencies_.reserve(begin + seen.size());
        for (auto& item : seen)
            append(std::move(item), {});
        if constexpr (requires { world_.interest; })
            if (world_.interest && begin != dependencies_.size()) {
                const auto added = std::span{dependencies_}.subspan(begin);
                world_.interest.record(kernel_.get().interests.traces.share(trace{added.begin(), added.end()}));
            }
    }

private:
    template <class step_type> void tally(step_type step) const {
        if constexpr (kernel_type::measured)
            if (measurements_)
                step(measurements_->get());
    }

    auto append(engine::read seen, provenance inputs) -> bool {
        if (seen.kind == read_kind::immutable) [[unlikely]] {
            immutable_.push_back(std::move(seen));
            return false;
        }
        dependencies_.push_back({std::move(seen), std::move(inputs)});
        return true;
    }
    void note(engine::read seen, provenance inputs = {}) {
        if (!append(std::move(seen), std::move(inputs)))
            return;
        if constexpr (requires { world_.interest; })
            if (world_.interest && !dependencies_.back().inputs)
                world_.interest.record(kernel_.get().interests.traces.share({dependencies_.back()}));
    }

    std::reference_wrapper<kernel_type> kernel_;
    scheduler_type scheduler_;
    world_type world_;
    caller node_;
    std::vector<engine::read> immutable_;
    std::shared_ptr<traversal> visit_;
    trace dependencies_{};
    [[no_unique_address]] std::conditional_t<kernel_type::measured, std::optional<std::reference_wrapper<metrics::measurements>>, std::monostate>
        measurements_{};
};

template <class environment_type, action... actions_type>
    requires(sizeof...(actions_type) > 0)
class kernel {
public:
    using scheduler_type = typename environment_type::scheduler_type;
    using world_type = typename environment_type::world_type;
    using store_type = typename environment_type::store_type;
    using database_type = typename environment_type::database_type;
    struct traversal;
    template <action action_type> using results = std::unordered_map<std::string, evaluated<action_type>>;

    struct leaf {
        std::once_flag once;
        std::atomic<bool> ready{};
        content::hash digest;
        provenance inputs;

        template <class producer> void publish(producer compute, provenance dependencies = {}) {
            std::call_once(once, [&] {
                digest = compute();
                inputs = std::move(dependencies);
                ready.store(true, std::memory_order_release);
            });
        }
    };

    struct input_bucket {
        std::mutex mutex;
        std::map<read_kind, std::unordered_map<node_id, leaf>> digests;
    };

    struct traversal {
        inline static std::atomic<std::uint64_t> created{};
        const std::uint64_t serial = created.fetch_add(1, std::memory_order_relaxed);
        projections local;
        std::array<input_bucket, 16> leaves;

        auto lookup(read_kind kind, const node_id& key) -> leaf& {
            auto& bucket = leaves[std::hash<node_id>{}(key) % leaves.size()];
            std::lock_guard held(bucket.mutex);
            return bucket.digests[kind][key];
        }

        std::mutex mutex;
        std::tuple<results<actions_type>...> resolved;

        template <action action_type> auto find(const std::string& key) -> std::optional<evaluated<action_type>> {
            std::lock_guard held(mutex);
            const auto& entries = std::get<results<action_type>>(resolved);
            const auto at = entries.find(key);
            if (at == entries.end())
                return {};
            return at->second;
        }
    };

    using context_type = context<kernel>;
    static constexpr bool measured = requires { requires environment_type::measured; };

    auto statistics() const -> metrics::actions
        requires measured
    {
        metrics::actions result;
        const auto collect = [&]<class action_type>() {
            auto snapshot = std::get<metrics::counters<action_type>>(counts_).snapshot();
            {
                std::lock_guard held(std::get<lane<action_type>>(lanes_).guard);
                snapshot.values = std::get<lane<action_type>>(lanes_).values.statistics();
            }
            result.emplace(std::string{action_type::name}, snapshot);
        };
        (collect.template operator()<actions_type>(), ...);
        local_nodes.report(result);
        return result;
    }

    auto record_statistics() const -> cas::cache_statistics
        requires measured
    {
        std::lock_guard held(records_mutex_);
        return records_.statistics();
    }

    const std::shared_ptr<repetitions> recorder_;
    kernel(store_type& store, database_type& database, execution::thread_pool& pool, budgets limits = {}, std::shared_ptr<repetitions> recorder = {})
        : recorder_(std::move(recorder)), store_(store), database_(database), pool_(pool), limits_(limits) {
        local_nodes.recorder = recorder_;
        database_.get().template migrate<evaluations, dependency_edges, stored_interests>();
    }
    kernel(const kernel&) = delete;

    template <action action_type> auto implementation() -> action_type& { return std::get<lane<action_type>>(lanes_).implementation; }
    auto store() const -> store_type& { return store_; }
    auto pool() const -> execution::thread_pool& { return pool_; }
    auto admit(scheduler_type scheduler) -> coroutine::semaphore::acquire_sender<scheduler_type> { return admission_.acquire(std::move(scheduler)); }

    template <action parser>
    auto parse(scheduler_type scheduler, world_type world, std::string path, std::shared_ptr<traversal> visit) -> coroutine::task<evaluated<parser>> {
        const auto key = std::format("{}{}{}", tag<parser>, separator, path);
        const auto source = co_await io::blocking(scheduler, pool(), [&] {
            auto identity = key + world.root().generic_string();
            if constexpr (requires { parser::runtime(world); })
                identity += parser::runtime(world).str();
            return world.template projection_cell<evaluated<parser>>(path, identity);
        });
        if (!source) [[unlikely]] {
            auto result = std::make_shared<const outcome_of<parser>>(parser::missing(path));
            co_return evaluated<parser>{result, content::refer(*result)};
        }
        if (auto hit = source->get()) [[likely]]
            co_return *hit;
        auto& flights = validations_[std::hash<std::string>{}(key) % validations_.size()];
        co_await flights.run(std::format("parse{}{:x}", separator, std::bit_cast<std::uintptr_t>(source.get())), scheduler,
                             [this, scheduler, world, path, source, key, visit]() -> coroutine::task<> {
                                 if (source->get()) [[unlikely]]
                                     co_return;
                                 context_type reader{*this, scheduler, world, {tag<parser>, key}, visit};
                                 auto& implementation = std::get<lane<parser>>(lanes_).implementation;
                                 auto facts = std::make_shared<const outcome_of<parser>>(co_await implementation.parse(reader, path));
                                 auto digest = co_await io::blocking(scheduler, pool(), [&] { return content::refer(*facts); });
                                 if (recorder_) [[unlikely]]
                                     recorder_->extracted(tag<parser>, path, digest.blob());
                                 source->publish(std::make_shared<const evaluated<parser>>(std::move(facts), digest, reader.take_dependencies()));
                             });
        co_return *source->get();
    }

    template <action action_type>
        requires(std::same_as<action_type, actions_type> || ...)
    auto demand(scheduler_type scheduler, world_type world, typename action_type::subject_type subject, caller from = {}, std::shared_ptr<traversal> visit = {},
                identity requested = {}) -> coroutine::task<evaluated<action_type>> {
        auto& action = std::get<lane<action_type>>(lanes_).implementation;
        [[maybe_unused]] auto interest = [&] {
            if constexpr (requires { action.processes.watch(world.client(), subject); })
                return action.processes.watch(world.client(), subject);
            else
                return std::monostate{};
        }();
        const bool standalone = !visit;
        if (standalone)
            visit = std::make_shared<traversal>();
        count<action_type>([&](auto& counts) {
            counts.demands.add();
            if (from.empty())
                counts.roots.add();
        });
        if (!requested)
            requested = identify(subject);
        [[maybe_unused]] auto duration = timed<action_type, &metrics::counters<action_type>::demand_ns, &metrics::counters<action_type>::max_demand_ns>();
        if constexpr (requires { action_type::place(world, subject); } || requires { action_type::place(visit->local); }) {
            const auto key = std::format("{}{}{}{}", tag<action_type>, separator, requested.digest.view(), separator);
            if (const auto hit = visit->template find<action_type>(key)) [[likely]] {
                count<action_type>([](auto& counts) { counts.validation_reuses.add(); });
                co_return *hit;
            }
            const auto slot = co_await io::blocking(scheduler, pool(), [&] {
                const auto& owner = [&]() -> const projections& {
                    if constexpr (requires { action_type::place(visit->local); })
                        return action_type::place(visit->local);
                    else
                        return action_type::place(world, subject);
                }();
                return std::pair{owner.template cell<evaluated<action_type>>(key), owner.generation};
            });
            if (!slot.first->get()) [[unlikely]] {
                const auto flight = std::format("{}{}{}", key, separator, slot.second);
                waiting wait{*this, from.node, flight};
                auto& flights = validations_[std::hash<std::string>{}(flight) % validations_.size()];
                co_await flights.run(
                    flight, scheduler,
                    [this, scheduler, world, subject, slot, requested, visit, flight]() -> coroutine::task<> {
                        if (slot.first->get()) [[unlikely]]
                            co_return;
                        context_type reader{*this, scheduler, world, {tag<action_type>, flight}, visit};
                        std::conditional_t<measured, typename metrics::counters<action_type>::execution, metrics::untimed> timing;
                        if constexpr (measured) {
                            auto& counts = std::get<metrics::counters<action_type>>(counts_);
                            timing.begin(counts, co_await coroutine::current_token);
                            reader.measure(counts.work);
                        }
                        auto output = std::make_shared<const outcome_of<action_type>>(co_await action_type::run(reader, subject));
                        timing.ran();
                        auto dependencies = reader.take_dependencies();
                        const auto issues = output->diagnostics.size(), edges = dependencies ? dependencies->facts.size() : 0;
                        content::ref<outcome_of<action_type>> digest;
                        if constexpr (requires { action_type::identity(*output); })
                            digest = content::ref<outcome_of<action_type>>{action_type::identity(*output)};
                        slot.first->publish(std::make_shared<const evaluated<action_type>>(std::move(output), std::move(digest), std::move(dependencies)));
                        if (recorder_) [[unlikely]]
                            recorder_->realized(tag<action_type>, requested.digest.view(), slot.second);
                        timing.stored();
                        timing.finish(issues, edges, 0);
                    },
                    [this] noexcept { count<action_type>([](auto& counts) { counts.joined.add(); }); });
            } else [[likely]]
                count<action_type>([](auto& counts) { counts.cache_hits.add(); });
            auto result = *slot.first->get();
            {
                std::lock_guard held(visit->mutex);
                std::get<results<action_type>>(visit->resolved).try_emplace(key, result);
            }
            if (world.interest && result.dependencies)
                world.interest.record(result.dependencies);
            if (from.empty())
                co_await observe(scheduler, world, requested, result);
            co_return result;
        } else {
            const auto request = std::format("{}{}{}{}", tag<action_type>, separator, requested.digest.view(), separator);
            if (!standalone)
                if (auto hit = visit->template find<action_type>(request)) [[likely]] {
                    count<action_type>([](auto& counts) { counts.validation_reuses.add(); });
                    if (from.empty())
                        co_await observe(scheduler, world, requested, *hit);
                    co_return *hit;
                }
            const bool root = from.empty();
            context_type inputs{*this, scheduler, world, root ? caller{tag<action_type>, request} : from, visit};
            auto arguments = co_await action_type::input(inputs, subject);
            const auto input = content::refer(arguments).blob();
            auto spelled = requested;
            auto work = [&] {
                if constexpr (requires { action_type::bind(subject, arguments, spelled); })
                    return action_type::bind(subject, arguments, spelled);
                else
                    return std::move(subject);
            }();
            const auto local = std::format("{}{}{}", spelled.digest.view(), separator, input.view());
            const auto full = std::format("{}{}{}", tag<action_type>, separator, local);
            const auto finish = [&](evaluated<action_type> result) {
                result.dependencies = interests.traces.merge(std::move(result.dependencies), inputs.take_dependencies());
                if (!standalone) {
                    std::lock_guard held(visit->mutex);
                    std::get<results<action_type>>(visit->resolved).try_emplace(request, result);
                }
                if constexpr (requires { world.interest; })
                    if (world.interest && result.dependencies)
                        world.interest.record(result.dependencies);
                return result;
            };
            auto settled =
                standalone && root
                    ? finish(co_await resolve<action_type>(scheduler, world, std::move(work), spelled, input, local, full, visit))
                    : finish(co_await once<action_type>(
                          scheduler, visit, from, full, [this, scheduler, world, subject = std::move(work), spelled, input, local, full, visit]() mutable {
                              return resolve<action_type>(scheduler, world, std::move(subject), spelled, input, local, full, visit);
                          }));
            if (root)
                co_await observe(scheduler, world, requested, settled);
            co_return settled;
        }
    }

private:
    template <action action_type, class compute_type>
    auto once(scheduler_type scheduler, const std::shared_ptr<traversal>& visit, const caller& from, const std::string& full, compute_type compute)
        -> coroutine::task<evaluated<action_type>> {
        if (auto hit = visit->template find<action_type>(full)) [[likely]] {
            count<action_type>([](auto& counts) { counts.validation_reuses.add(); });
            co_return std::move(*hit);
        }
        waiting wait{*this, from.node, full};
        auto& validations = validations_[std::hash<std::string>{}(full) % validations_.size()];
        co_await validations.run(
            std::format("{}{}{}", visit->serial, separator, full), scheduler,
            [this, visit, full, compute = std::move(compute)]() mutable { return validate<action_type>(visit, full, std::move(compute)); },
            [this] noexcept { count<action_type>([](auto& counts) { counts.validation_reuses.add(); }); });
        co_return visit->template find<action_type>(full).value();
    }

    template <action action_type, class compute_type>
    auto validate(std::shared_ptr<traversal> visit, std::string full, compute_type compute) -> coroutine::task<> {
        if (visit->template find<action_type>(full)) [[unlikely]] {
            count<action_type>([](auto& counts) { counts.validation_reuses.add(); });
            co_return;
        }
        auto result = co_await compute();
        std::lock_guard held(visit->mutex);
        std::get<results<action_type>>(visit->resolved).emplace(std::move(full), std::move(result));
    }

    template <action action_type>
    auto resolve(scheduler_type scheduler, world_type world, auto subject, const identity& spelled, const content::hash& input, const std::string& local,
                 const std::string& full, const std::shared_ptr<traversal>& visit) -> coroutine::task<evaluated<action_type>> {
        const caller self{tag<action_type>, full};
        const auto known = co_await candidates<action_type>(scheduler, full, spelled.digest, input);
        auto page = known;
        std::size_t offset = 0;
        std::unordered_set<std::string_view> tried;
        for (;;) {
            for (const auto& candidate : page->items) {
                if (page != known && tried.contains(candidate->reads_key)) [[unlikely]]
                    continue;
                if (auto hit = co_await reuse<action_type>(scheduler, world, *candidate, self, visit)) [[likely]] {
                    if (page != known) [[unlikely]]
                        remember(full, candidate);
                    count<action_type>([](auto& counts) { counts.cache_hits.add(); });
                    co_return hit;
                }
            }
            if (!page->more) [[likely]]
                break;
            if (page == known)
                for (const auto& candidate : known->items)
                    tried.emplace(candidate->reads_key);
            offset += page->prefix;
            page = co_await read_page(scheduler, std::string{tag<action_type>}, spelled.digest, input, offset);
        }
        const auto origin = std::string{world.id()};
        const auto shared_flight = local, own_flight = std::format("{}{}{}", local, separator, origin);
        for (const auto& flight : {shared_flight, own_flight}) {
            const auto done = co_await std::get<lane<action_type>>(lanes_).flights.run(
                flight, scheduler,
                [this, scheduler, world, subject, spelled, input, full, known, visit] {
                    return execute<action_type>(scheduler, world, subject, spelled, input, full, known, visit);
                },
                [this] noexcept { count<action_type>([](auto& counts) { counts.joined.add(); }); });
            if (done.origin == origin) [[likely]]
                co_return done.result;
            if (auto hit = co_await reuse<action_type>(scheduler, world, *done.entry, self, visit, done.result)) [[likely]] {
                count<action_type>([](auto& counts) { counts.cross_world_reuse.add(); });
                co_return hit;
            }
        }
        throw std::runtime_error(std::format("expected {} to keep its result until it is read", std::string_view{action_type::name}));
    }

public:
    template <action action_type>
        requires(std::same_as<action_type, actions_type> || ...)
    auto demand_all(scheduler_type scheduler, world_type world, std::span<const typename action_type::subject_type> subjects, caller from = {},
                    std::shared_ptr<traversal> visit = {}) -> coroutine::task<std::vector<evaluated<action_type>>> {
        if (!visit)
            visit = std::make_shared<traversal>();
        std::vector<evaluated<action_type>> nodes(subjects.size());
        co_await coroutine::when_all(std::views::iota(0uz, subjects.size()) | std::views::transform([&](std::size_t i) -> coroutine::task<> {
                                         nodes[i] = co_await demand<action_type>(scheduler, world, subjects[i], from, visit);
                                     }));
        co_return nodes;
    }

    auto answer(scheduler_type scheduler, world_type world, read_kind kind, node_id key, const caller& from,
                std::optional<std::reference_wrapper<provenance>> dependencies = {}, std::shared_ptr<traversal> visit = {})
        -> coroutine::task<std::optional<content::hash>> {
        if (!visit)
            visit = std::make_shared<traversal>();
        auto& item = visit->lookup(kind, key);
        if (item.ready.load(std::memory_order_acquire)) [[likely]] {
            if (dependencies)
                dependencies->get() = item.inputs;
            co_return item.digest;
        }
        if (const auto given = key.template as<world_input>()) {
            co_await io::blocking(scheduler, pool_.get(), [&] { item.publish([&] { return world.look(*given); }); });
            co_return item.digest;
        }
        const auto wanted = key.template as<evaluation>();
        if (!wanted) [[unlikely]]
            throw std::invalid_argument("expected an evaluation to read a world input or a registered action");
        static constexpr auto readers = std::array{std::pair{tag<actions_type>, &kernel::node<actions_type>}...};
        const auto reader = std::ranges::find(readers, std::string_view{wanted->action}, [](const auto& entry) { return entry.first; });
        if (reader == readers.end()) [[unlikely]]
            throw std::invalid_argument(std::format("expected an evaluation to read a registered action, not {}", wanted->action));
        provenance inputs;
        auto digest = co_await std::invoke(reader->second, *this, scheduler, world, *wanted, from, std::ref(inputs), visit);
        if (!digest) [[unlikely]]
            co_return std::nullopt;
        item.publish([&] { return std::move(*digest); }, std::move(inputs));
        if (dependencies)
            dependencies->get() = item.inputs;
        co_return item.digest;
    }

    template <action action_type>
    auto subject_of(scheduler_type scheduler, const evaluation& key) -> coroutine::task<std::optional<typename action_type::subject_type>> {
        const auto bytes = co_await original_of(scheduler, key.subject, key.spelled.get());
        if (!bytes) [[unlikely]]
            co_return std::nullopt;
        auto decoded = canonical::read<typename action_type::subject_type>(*bytes);
        if (!decoded) [[unlikely]]
            throw std::invalid_argument(std::format("expected an evaluation to name a readable {} subject", std::string_view{action_type::name}));
        co_return decoded;
    }

    auto complete(scheduler_type scheduler, projection view) -> coroutine::task<std::optional<projection>> {
        if (const auto chosen = std::get_if<part::selection>(&view); chosen && !chosen->query.get()) [[unlikely]] {
            auto bytes = co_await original_of(scheduler, chosen->digest, {});
            if (!bytes) [[unlikely]]
                co_return std::nullopt;
            chosen->query = std::move(bytes);
        }
        co_return view;
    }

    dependency_index interests;
    local_graph local_nodes{interests.traces};
    template <std::invocable run_type>
    auto perform(scheduler_type scheduler, std::string_view action, std::string_view subject, run_type run) -> coroutine::task<> {
        return engine::perform(std::move(scheduler), pool(), local_nodes, action, subject, std::move(run));
    }

    auto subscribe(world_type& world) -> dependency_index::request { return {interests, world.observer(), world.revision(), world.interest}; }

    template <class visitor> static auto visit_action(std::string_view name, visitor&& visit) -> bool {
        const auto dispatch = [&]<class action_type>() {
            if constexpr (requires { visit.template operator()<action_type>(); })
                if (name == tag<action_type>) {
                    visit.template operator()<action_type>();
                    return true;
                }
            return false;
        };
        return (dispatch.template operator()<actions_type>() || ...);
    }

    void forget(std::string_view observer) {
        interests.forget(observer);
        const auto release = [&](auto& action) {
            if constexpr (requires { action.processes.forget(observer); })
                action.processes.forget(observer);
        };
        (release(std::get<lane<actions_type>>(lanes_).implementation), ...);
    }

    void persist(bool enabled) { interests.persist(enabled); }

    auto write(std::string_view journal, bool wait) -> std::size_t {
        std::size_t count = 0;
        interests.drain(journal, wait, [&](std::string_view scope, std::span<const dependency_index::change> batch) {
            database_.get().template apply<dependency_edges, stored_interests>(batch, [&]<class table_type>(std::type_identity<table_type>) {
                return database_.get().template select<table_type>(sql::eq<&table_type::record_type::scope>(std::string{scope}));
            });
            count += batch.size();
        });
        return count;
    }

    auto suspend(std::string_view journal) -> std::size_t {
        interests.capture(journal);
        const auto count = write(journal, true);
        interests.evict(journal);
        return count;
    }

    auto resume(std::string_view journal) -> std::size_t {
        const auto edges = database_.get().template select<dependency_edges>(sql::eq<&dependency_edge::scope>(std::string{journal}));
        const auto rows = database_.get().template select<stored_interests>(sql::eq<&interest::scope>(std::string{journal}));
        return interests.restore(journal, edges, rows);
    }

    auto records() -> database_type& { return database_.get(); }

    auto shutdown(scheduler_type scheduler) -> coroutine::task<> {
        for (auto& validation : validations_)
            co_await validation.shutdown(scheduler);
        co_await drain<0>(scheduler);
        co_await store_.get().shutdown(scheduler);
    }

private:
    static constexpr std::size_t page_size_ = 16;
    struct history {
        std::vector<std::shared_ptr<const record>> items;
        bool more{};
        std::size_t prefix{};
        std::uint64_t bytes{};
        void append(std::shared_ptr<const record> item) {
            bytes += item->weight;
            items.push_back(std::move(item));
        }
    };

    template <action action_type> struct completed {
        std::shared_ptr<const record> entry;
        std::string origin;
        evaluated<action_type> result;
    };

    template <action action_type> struct lane {
        coroutine::singleflight<std::string, completed<action_type>> flights;
        mutable std::mutex guard;
        cas::hot_cache<outcome_of<action_type>> values{};
        [[no_unique_address]] action_type implementation{};
    };

    class waiting {
    public:
        waiting(kernel& owner, const std::string& from, const std::string& to) : owner_(owner) {
            if (from.empty())
                return;
            std::lock_guard held(owner.waits_mutex_);
            if (from == to) [[unlikely]]
                throw cycle_error(std::format("expected the evaluation of {} not to depend on itself", from));
            if (!owner.waits_.contains(to)) [[likely]] {
                edge_ = owner.waits_.emplace(from, to);
                return;
            }
            std::vector<std::string_view> pending{to};
            std::set<std::string_view> seen;
            while (!pending.empty()) {
                const auto at = pending.back();
                pending.pop_back();
                if (at == from) [[unlikely]]
                    throw cycle_error(std::format("expected the evaluation of {} not to depend on itself", from));
                if (!seen.insert(at).second)
                    continue;
                for (auto [next, last] = owner.waits_.equal_range(at); next != last; ++next)
                    pending.push_back(next->second);
            }
            edge_ = owner.waits_.emplace(from, to);
        }
        waiting(const waiting&) = delete;
        ~waiting() { release(); }
        void release() noexcept {
            if (!edge_)
                return;
            std::lock_guard held(owner_.get().waits_mutex_);
            owner_.get().waits_.erase(*std::exchange(edge_, {}));
        }

    private:
        std::reference_wrapper<kernel> owner_;
        std::optional<std::multimap<std::string, std::string, std::less<>>::iterator> edge_{};
    };

    template <action action_type, class step_type> void count(step_type step) {
        if constexpr (measured)
            step(std::get<metrics::counters<action_type>>(counts_));
    }

    template <action action_type, auto total, auto maximum = std::monostate{}> auto timed() {
        if constexpr (measured) {
            auto& counts = std::get<metrics::counters<action_type>>(counts_);
            if constexpr (std::same_as<decltype(maximum), std::monostate>)
                return metrics::duration{{}, counts.*total, std::nullopt};
            else
                return metrics::duration{{}, counts.*total, std::optional{std::ref(counts.*maximum)}};
        } else
            return std::monostate{};
    }

    auto original_of(scheduler_type scheduler, const content::hash& digest, original attached) -> coroutine::task<original> {
        if (attached) [[likely]]
            co_return attached;
        co_return co_await store_.get().load_result(scheduler, digest);
    }

    auto retain(scheduler_type scheduler, originals kept) -> coroutine::task<> {
        {
            std::lock_guard held(retained_mutex_);
            if (retained_.size() > retained_limit_) [[unlikely]]
                retained_.clear();
            std::erase_if(kept, [&](const auto& item) { return !item.second || !retained_.insert(item.first).second; });
        }
        for (auto& [digest, bytes] : kept)
            co_await store_.get().save_result(scheduler, std::move(digest), std::move(bytes));
    }

    template <action action_type>
    auto observe(scheduler_type scheduler, const world_type& world, const identity& subject, const evaluated<action_type>& result) -> coroutine::task<> {
        if constexpr (requires { world.observer(); }) {
            const auto observer = world.observer();
            if (observer.empty() || !result.dependencies)
                co_return;
            originals kept;
            const auto watch = [&](const read& contract, const provenance& inputs) {
                interests.observe(observer, world.revision(), contract, inputs);
                collect(contract.node, kept);
            };
            if constexpr (kind_of<action_type> == read_kind::contract)
                watch({read_kind::contract, node_of<action_type>(subject), result.digest.blob()}, result.dependencies);
            if constexpr (requires { action_type::direct_contracts; }) {
                for (const auto& item : result.dependencies->facts)
                    if (item.fact.kind == read_kind::contract && item.inputs)
                        watch(item.fact, item.inputs);
            } else
                for (const edge& item : result.dependencies->contracts())
                    watch(item.fact, item.inputs);
            co_await retain(scheduler, std::move(kept));
        }
        co_return;
    }

    template <std::size_t position_index> auto drain(scheduler_type scheduler) -> coroutine::task<> {
        if constexpr (position_index < sizeof...(actions_type)) {
            auto& channel = std::get<position_index>(lanes_);
            co_await channel.flights.shutdown(scheduler);
            if constexpr (requires { channel.implementation.processes.clear(); })
                channel.implementation.processes.clear();
            co_await drain<position_index + 1>(scheduler);
        }
        co_return;
    }

    template <action action_type>
    auto execute(scheduler_type scheduler, world_type world, auto subject, identity spelled, content::hash input, std::string full,
                 std::shared_ptr<const history> checked, std::shared_ptr<traversal> visit) -> coroutine::task<completed<action_type>> {
        const auto latest = co_await candidates<action_type>(scheduler, full, spelled.digest, input);
        if (latest != checked) [[unlikely]]
            for (const auto& candidate : latest->items) {
                if (std::ranges::contains(checked->items, candidate))
                    continue;
                if (auto hit = co_await reuse<action_type>(scheduler, world, *candidate, caller{tag<action_type>, full}, visit)) [[likely]]
                    co_return completed<action_type>{candidate, std::string{world.id()}, std::move(hit)};
            }
        std::conditional_t<measured, typename metrics::counters<action_type>::execution, metrics::untimed> timing;
        record entry{.action = std::string{tag<action_type>}, .subject = spelled.digest, .input = std::move(input), .output = {}};
        auto origin = std::string{world.id()};
        context_type running{*this, scheduler, std::move(world), {tag<action_type>, full}, visit};
        if constexpr (measured) {
            auto& counts = std::get<metrics::counters<action_type>>(counts_);
            timing.begin(counts, co_await coroutine::current_token);
            running.measure(counts.work);
        }
        auto& implementation = std::get<lane<action_type>>(lanes_).implementation;
        auto result = std::make_shared<const outcome_of<action_type>>(co_await implementation.run(running, subject));
        timing.ran();
        auto dependencies = running.finish(entry);
        auto bytes = co_await io::blocking(scheduler, pool_.get(), [&] {
            auto encoded = std::make_shared<const std::string>(canonical::write(*result));
            entry.output = content::hash_of(*encoded);
            return encoded;
        });
        const auto size = bytes->size();
        co_await store_.get().save_result(scheduler, entry.output, std::move(bytes));
        timing.stored();
        originals kept{{spelled.digest, std::move(spelled.bytes)}};
        for (const auto& seen : entry.reads)
            collect(seen.node, kept);
        co_await retain(scheduler, std::move(kept));
        co_await io::blocking(scheduler, pool_.get(), [&] {
            auto reads = canonical::write(entry.reads);
            entry.reads_key = content::hash_of(reads).str();
            entry.weight = sizeof(record) + reads.size() + entry.reads.size() * sizeof(read);
            const auto now = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            database_.get().template upsert<evaluations>(
                {entry.action, entry.subject.str(), entry.input.str(), entry.reads_key, entry.output.str(), {std::move(reads)}, now});
        });
        if (recorder_) [[unlikely]]
            recorder_->completed(entry.action, entry.subject.view(), entry.input, entry.reads_key, entry.output);
        timing.finish(result->diagnostics.size(), entry.reads.size(), size);
        {
            auto& warm = std::get<lane<action_type>>(lanes_);
            std::lock_guard held(warm.guard);
            warm.values.put(entry.output.str(), result, size, limits_.value_bytes);
        }
        auto saved = std::make_shared<const record>(std::move(entry));
        remember(full, saved);
        co_return completed<action_type>{
            saved, std::move(origin), {std::move(result), content::ref<outcome_of<action_type>>{saved->output}, std::move(dependencies)}};
    }

    void remember(const std::string& full, const std::shared_ptr<const record>& saved) {
        auto next = std::make_shared<history>();
        next->append(saved);
        std::lock_guard held(records_mutex_);
        if (const auto before = records_.find(full)) {
            next->more = before->more;
            next->prefix = before->prefix;
            next->items.reserve(before->items.size() + 1);
            for (const auto& older : before->items)
                if (older->reads_key != saved->reads_key) {
                    if (next->bytes + older->weight + full.size() > limits_.record_bytes) [[unlikely]] {
                        next->more = true;
                        next->prefix = 0;
                        break;
                    }
                    next->append(older);
                }
        } else
            next->more = true;
        records_.put(full, next, full.size() + next->bytes, limits_.record_bytes);
    }

    auto read_page(scheduler_type scheduler, std::string action, const content::hash& subject, const content::hash& input, std::size_t offset)
        -> coroutine::task<std::shared_ptr<const history>> {
        co_return co_await io::blocking(scheduler, pool_.get(), [&]() -> std::shared_ptr<const history> {
            auto rows = database_.get().template select<evaluations>(
                sql::and_(sql::eq<&evaluation_row::action>(action), sql::eq<&evaluation_row::subject>(subject.str()),
                          sql::eq<&evaluation_row::input>(input.str())),
                sql::order_by<sql::desc<&evaluation_row::at>, sql::asc<&evaluation_row::reads_digest>>{}, {.limit = page_size_, .offset = offset});
            auto loaded = std::make_shared<history>();
            loaded->more = rows.size() == page_size_;
            loaded->prefix = rows.size();
            for (auto& row : rows) {
                auto reads = canonical::read<std::vector<read>>(row.reads.data);
                if (!reads) [[unlikely]]
                    throw std::runtime_error("expected stored evaluation dependencies to be canonically encoded reads");
                record entry{std::move(row.action), std::move(row.subject), std::move(row.input), std::move(row.output), std::move(*reads)};
                entry.reads_key = std::move(row.reads_digest);
                entry.weight = sizeof(record) + row.reads.data.size() + entry.reads.size() * sizeof(read);
                loaded->append(std::make_shared<const record>(std::move(entry)));
            }
            return loaded;
        });
    }

    template <action action_type>
    auto candidates(scheduler_type scheduler, const std::string& full, const content::hash& subject, const content::hash& input)
        -> coroutine::task<std::shared_ptr<const history>> {
        {
            std::lock_guard held(records_mutex_);
            if (auto hot = records_.find(full)) [[likely]]
                co_return hot;
        }
        auto loaded = co_await read_page(scheduler, std::string{tag<action_type>}, subject, input, 0);
        std::lock_guard held(records_mutex_);
        if (auto raced = records_.find(full)) [[unlikely]]
            co_return raced;
        records_.put(full, loaded, full.size() + loaded->bytes, limits_.record_bytes);
        co_return loaded;
    }

    template <action action_type> auto load(scheduler_type scheduler, content::hash output) -> coroutine::task<evaluated<action_type>> {
        {
            std::lock_guard held(std::get<lane<action_type>>(lanes_).guard);
            if (auto hot = std::get<lane<action_type>>(lanes_).values.find(output.str())) [[likely]]
                co_return evaluated<action_type>{std::move(hot), content::ref<outcome_of<action_type>>{std::move(output)}};
        }
        const auto bytes = co_await store_.get().load_result(scheduler, output);
        if (!bytes) [[unlikely]]
            co_return evaluated<action_type>{};
        auto decoded = co_await io::blocking(scheduler, pool_.get(), [&] { return canonical::read<outcome_of<action_type>>(*bytes); });
        if (!decoded) [[unlikely]]
            co_return evaluated<action_type>{};
        const auto resolve = [this, scheduler]<class dependency>(const content::hash& key) { return this->template load<dependency>(scheduler, key); };
        if constexpr (requires { action_type::restore(*decoded->value, resolve); })
            if (decoded->value && !(co_await action_type::restore(*decoded->value, resolve))) [[unlikely]]
                co_return evaluated<action_type>{};
        auto result = std::make_shared<const outcome_of<action_type>>(std::move(*decoded));
        std::lock_guard held(std::get<lane<action_type>>(lanes_).guard);
        std::get<lane<action_type>>(lanes_).values.put(output.str(), result, bytes->size(), limits_.value_bytes);
        co_return evaluated<action_type>{std::move(result), content::ref<outcome_of<action_type>>{std::move(output)}};
    }

    template <action action_type>
    auto reuse(scheduler_type scheduler, world_type world, const record& entry, caller from, const std::shared_ptr<traversal>& visit,
               evaluated<action_type> result = {}) -> coroutine::task<evaluated<action_type>> {
        count<action_type>([](auto& counts) { counts.candidate_attempts.add(); });
        [[maybe_unused]] auto validation = timed<action_type, &metrics::counters<action_type>::validation_ns>();
        const auto given = [](const read& seen) { return seen.node.template as<world_input>(); };
        const auto dynamic = entry.variable_reads();
        if (dynamic.size() < entry.reads.size())
            count<action_type>([&](auto& counts) { counts.immutable_reads.add(entry.reads.size() - dynamic.size()); });
        std::vector<std::pair<std::reference_wrapper<leaf>, std::reference_wrapper<const read>>> missing;
        std::vector<std::size_t> derived;
        std::uint64_t shared = 0;
        for (const auto& [index, seen] : dynamic | std::views::enumerate) {
            if (!given(seen)) {
                derived.push_back(static_cast<std::size_t>(index));
                continue;
            }
            auto& item = visit->lookup(seen.kind, seen.node);
            if (!item.ready.load(std::memory_order_acquire))
                missing.emplace_back(item, seen);
            else if (item.digest != seen.digest) [[unlikely]] {
                count<action_type>([](auto& counts) { counts.changed_inputs.add(); });
                co_return evaluated<action_type>{};
            } else [[likely]]
                ++shared;
        }
        std::uint64_t checked = 0;
        const bool valid = missing.empty() || co_await io::blocking(scheduler, pool_.get(), [&] {
                               for (const auto& [slot, wanted] : missing) {
                                   leaf& item = slot;
                                   const read& seen = wanted;
                                   bool computed = false;
                                   item.publish([&] {
                                       computed = true;
                                       return world.look(*given(seen));
                                   });
                                   ++(computed ? checked : shared);
                                   if (item.digest != seen.digest) [[unlikely]]
                                       return false;
                               }
                               return true;
                           });
        count<action_type>([&](auto& counts) {
            counts.validated_reads.add(checked);
            counts.shared_reads.add(shared);
        });
        if (!valid) [[unlikely]] {
            count<action_type>([](auto& counts) { counts.changed_inputs.add(); });
            co_return evaluated<action_type>{};
        }
        std::vector<provenance> linked;
        linked.reserve(derived.size());
        for (const auto index : derived) {
            const auto& seen = dynamic[index];
            if (co_await answer(scheduler, world, seen.kind, seen.node, from, linked.emplace_back(), visit) != seen.digest) [[unlikely]] {
                count<action_type>([](auto& counts) { counts.changed_dependencies.add(); });
                co_return evaluated<action_type>{};
            }
        }
        auto cached = entry.dependencies->load();
        trace dependencies;
        if (!cached) [[unlikely]]
            dependencies.reserve(dynamic.size());
        std::size_t index = 0, child = 0;
        for (const auto& seen : dynamic) {
            provenance inputs;
            if (!given(seen))
                inputs = std::move(linked[child++]);
            if (cached && cached->facts[index].inputs != inputs) [[unlikely]] {
                dependencies.reserve(dynamic.size());
                dependencies.assign(cached->facts.begin(), cached->facts.begin() + static_cast<std::ptrdiff_t>(index));
                cached.reset();
            }
            if (!cached) [[unlikely]]
                dependencies.push_back({seen, std::move(inputs)});
            ++index;
        }
        if (!result)
            result = co_await load<action_type>(scheduler, entry.output);
        if (!result) [[unlikely]]
            count<action_type>([](auto& counts) { counts.missing_results.add(); });
        if (!cached && !dependencies.empty()) [[unlikely]] {
            cached = interests.traces.share(std::move(dependencies));
            entry.dependencies->store(cached);
        }
        result.dependencies = std::move(cached);
        co_return result;
    }

    template <action action_type>
    auto node(scheduler_type scheduler, world_type world, const evaluation& key, const caller& from,
              std::optional<std::reference_wrapper<provenance>> dependencies, const std::shared_ptr<traversal>& visit)
        -> coroutine::task<std::optional<content::hash>> {
        const auto view = co_await complete(scheduler, key.view);
        if (!view) [[unlikely]]
            co_return std::nullopt;
        auto result = visit->template find<action_type>(std::format("{}{}{}{}", tag<action_type>, separator, key.subject.view(), separator));
        if (!result) {
            auto subject = co_await subject_of<action_type>(scheduler, key);
            if (!subject) [[unlikely]]
                co_return std::nullopt;
            result = co_await demand<action_type>(scheduler, world, std::move(*subject), from, visit);
        }
        if (dependencies)
            dependencies->get() = result->dependencies;
        co_return projected(*result, *view);
    }

    std::reference_wrapper<store_type> store_;
    std::reference_wrapper<database_type> database_;
    std::reference_wrapper<execution::thread_pool> pool_;
    budgets limits_;
    static constexpr std::size_t retained_limit_ = 1uz << 16;
    mutable std::mutex records_mutex_, waits_mutex_, retained_mutex_;
    std::unordered_set<content::hash> retained_;
    cas::hot_cache<history> records_;
    std::multimap<std::string, std::string, std::less<>> waits_;
    [[no_unique_address]] std::conditional_t<measured, std::tuple<metrics::counters<actions_type>...>, std::monostate> counts_{};
    std::array<coroutine::singleflight<std::string, void>, 16> validations_;
    coroutine::semaphore admission_{pool_.get().available_parallelism()};
    std::tuple<lane<actions_type>...> lanes_;
};

template <action...> struct actions {};

template <class environment_type, class... lists_type> struct composed;
template <class environment_type, action... actions_type> struct composed<environment_type, actions<actions_type...>> {
    using type = kernel<environment_type, actions_type...>;
};
template <class environment_type, action... first_type, action... second_type, class... rest_type>
struct composed<environment_type, actions<first_type...>, actions<second_type...>, rest_type...>
    : composed<environment_type, actions<first_type..., second_type...>, rest_type...> {};
template <class environment_type, class... lists_type> using kernel_of = typename composed<environment_type, lists_type...>::type;
}
