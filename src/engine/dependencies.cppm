export module dependencies;
import std;
import fields;
import canonical;
import content;
import coroutine;
import number;
import utility;
import storage;
import projectmodel;
export import repetitions;

export namespace engine {
template <class value> class resident {
    mutable std::once_flag once_;
    mutable std::atomic<bool> ready_{};
    mutable std::shared_ptr<const value> result_;

public:
    auto get() const -> std::shared_ptr<const value> { return ready_.load(std::memory_order_acquire) ? result_ : nullptr; }
    template <class compute> auto demand(compute produce) const -> std::shared_ptr<const value> {
        std::call_once(once_, [&] {
            result_ = produce();
            ready_.store(true, std::memory_order_release);
        });
        return result_;
    }
    auto publish(std::shared_ptr<const value> next) const -> std::shared_ptr<const value> {
        return demand([&] { return std::move(next); });
    }
};

inline constexpr char separator = '\x1f';

template <class value> class derived;
class projections {
    inline static std::atomic_uint64_t next_{};

public:
    static auto allocate() -> std::uint64_t { return next_.fetch_add(1, std::memory_order_relaxed) + 1; }
    const std::uint64_t generation = allocate();
    template <class value, class compute> auto derive(std::string_view name, std::string subject, compute produce) const -> std::shared_ptr<const value> {
        using ptr = std::shared_ptr<derived<value>>;
        ptr action;
        {
            std::lock_guard held(mutex_);
            auto& slot = cells_[std::format("{}\n{}", name, subject)];
            if (!slot.has_value())
                slot = std::make_shared<derived<value>>(name, std::move(subject), generation);
            action = std::any_cast<ptr>(slot);
        }
        return action->demand(std::move(produce));
    }
    template <class value> auto cell(const std::string& key) const -> std::shared_ptr<resident<value>> {
        std::lock_guard held(mutex_);
        auto& slot = cells_[key];
        using ptr = std::shared_ptr<resident<value>>;
        if (!slot.has_value())
            slot = std::make_shared<resident<value>>();
        return std::any_cast<ptr>(slot);
    }

private:
    mutable std::mutex mutex_;
    mutable std::map<std::string, std::any> cells_;
};

enum class read_kind : std::uint8_t { contract, environment, derived, immutable };
using original = std::shared_ptr<const std::string>;

namespace part {
struct whole {
    friend auto operator==(const whole&, const whole&) -> bool = default;
};
struct contract {
    std::string id;
    friend auto operator==(const contract&, const contract&) -> bool = default;
};
struct body {
    std::string id;
    friend auto operator==(const body&, const body&) -> bool = default;
};
struct member {
    std::string unit, module, name;
    friend auto operator==(const member&, const member&) -> bool = default;
};
struct selection {
    content::hash digest;
    meta::skip<original> query{};
    friend auto operator==(const selection& a, const selection& b) -> bool { return a.digest == b.digest; }
};
struct facet {
    std::string name, argument{};
    friend auto operator==(const facet&, const facet&) -> bool = default;
};
}
using projection = std::variant<part::whole, part::contract, part::body, part::member, part::selection, part::facet>;

inline auto facet(const projection& of, std::string_view name) -> const part::facet* {
    const auto found = std::get_if<part::facet>(&of);
    return found && found->name == name ? found : nullptr;
}

namespace input {
struct module_name {
    std::string path;
};
struct declarations {
    std::string path;
};
struct locations {
    std::string path;
};
struct exists {
    std::string path;
};
struct directory {
    std::string path;
};
struct layout {
    std::string pattern;
};
struct host {
    std::string path;
};
}
using world_input = std::variant<input::module_name, input::declarations, input::locations, input::exists, input::directory, input::layout, input::host>;

struct producer {
    std::string action{};
    content::hash subject{};
    meta::skip<original> spelled{};
    auto empty() const -> bool { return action.empty(); }
    friend auto operator==(const producer& a, const producer& b) -> bool { return std::tie(a.action, a.subject) == std::tie(b.action, b.subject); }
    friend auto operator<=>(const producer& a, const producer& b) -> std::strong_ordering {
        return std::tie(a.action, a.subject) <=> std::tie(b.action, b.subject);
    }
};

struct evaluation {
    std::string action;
    content::hash subject;
    projection view{};
    meta::skip<original> spelled{};
    auto source() const -> producer { return {action, subject, spelled}; }
};
struct computed {
    std::string name, subject;
    std::uint64_t generation{};
};
struct mark {
    std::string name;
    std::vector<std::string> scope{};
    std::int64_t revision{};
};
using node_key = std::variant<evaluation, world_input, computed, mark>;

template <class type, class variant_type> inline constexpr bool alternative_of = false;
template <class type, class... options> inline constexpr bool alternative_of<type, std::variant<options...>> = (std::same_as<type, options> || ...);

class node_id {
    struct state {
        node_key key;
        content::hash id;
    };
    std::shared_ptr<const state> state_;
    inline static const state absent_{};

public:
    using wire_type = node_key;
    node_id() = default;
    explicit node_id(node_key key) {
        auto id = content::hash_of(canonical::write(key));
        state_ = std::make_shared<const state>(std::move(key), std::move(id));
    }
    template <class alternative>
        requires(!std::same_as<std::remove_cvref_t<alternative>, node_id> && !std::same_as<std::remove_cvref_t<alternative>, node_key> &&
                 std::constructible_from<node_key, alternative>)
    node_id(alternative&& key) : node_id(node_key{std::forward<alternative>(key)}) {}

    explicit operator bool() const noexcept { return static_cast<bool>(state_); }
    explicit operator const node_key&() const noexcept { return key(); }
    auto key() const noexcept -> const node_key& { return state_ ? state_->key : absent_.key; }
    auto id() const noexcept -> const content::hash& { return state_ ? state_->id : absent_.id; }
    template <class alternative> auto as() const noexcept -> const alternative* {
        if constexpr (alternative_of<alternative, node_key>)
            return std::get_if<alternative>(&key());
        else {
            const auto given = std::get_if<world_input>(&key());
            return given ? std::get_if<alternative>(given) : nullptr;
        }
    }
    friend auto operator==(const node_id& a, const node_id& b) -> bool { return a.state_ == b.state_ || a.id() == b.id(); }
    friend auto operator<=>(const node_id& a, const node_id& b) -> std::strong_ordering { return a.id() <=> b.id(); }
};

}

export template <> struct std::hash<engine::node_id> {
    auto operator()(const engine::node_id& node) const noexcept -> std::size_t { return std::hash<std::string_view>{}(node.id().view()); }
};

export namespace engine {
inline auto node_of(const producer& from, projection view = {}) -> node_id {
    return node_id{evaluation{from.action, from.subject, std::move(view), from.spelled}};
}

struct read {
    read_kind kind{};
    node_id node;
    content::hash digest;
    friend auto operator==(const read&, const read&) -> bool = default;
};

struct edge;
using trace = std::vector<edge>;
struct dependency_graph;
using provenance = std::shared_ptr<const dependency_graph>;
struct edge {
    read fact;
    provenance inputs{};
    friend auto operator==(const edge&, const edge&) -> bool = default;
};

struct dependency_graph {
    explicit dependency_graph(trace value) : facts(std::move(value)) {}
    trace facts;

    auto digest() const -> const content::hash& {
        std::call_once(named_, [&] {
            std::vector<std::string> spelled;
            for (const auto& item : facts) {
                const auto inputs = item.inputs ? item.inputs->digest().view() : std::string_view{};
                spelled.push_back(canonical::write(std::tie(item.fact.kind, item.fact.node.id(), item.fact.digest, inputs)));
            }
            std::ranges::sort(spelled);
            digest_ = content::hash_of(canonical::write(spelled));
        });
        return digest_;
    }

    auto contracts() const -> std::span<const std::reference_wrapper<const edge>> {
        std::call_once(indexed_, [&] {
            std::unordered_set<provenance> visited;
            std::unordered_set<node_id> selected;
            std::vector<provenance> pending;
            std::vector<std::reference_wrapper<const edge>> result;
            const auto scan = [&](const dependency_graph& node) {
                for (const auto& item : node.facts) {
                    if (!item.inputs)
                        continue;
                    if (item.fact.kind == read_kind::contract && selected.insert(item.fact.node).second)
                        result.emplace_back(item);
                    pending.push_back(item.inputs);
                }
            };
            scan(*this);
            while (!pending.empty()) {
                const auto node = std::move(pending.back());
                pending.pop_back();
                if (visited.insert(node).second)
                    scan(*node);
            }
            contracts_ = std::move(result);
        });
        return contracts_;
    }

private:
    mutable std::once_flag indexed_;
    mutable std::vector<std::reference_wrapper<const edge>> contracts_;
    mutable std::once_flag named_;
    mutable content::hash digest_;
};

class trace_pool {
    struct bucket {
        std::mutex mutex;
        std::unordered_multimap<std::size_t, std::weak_ptr<const dependency_graph>> nodes;
        std::size_t sweep = 64;
    };
    std::array<bucket, 32> buckets_;
    static auto less(const edge& a, const edge& b) -> bool {
        return std::tie(a.fact.kind, a.fact.node, a.fact.digest, a.inputs) < std::tie(b.fact.kind, b.fact.node, b.fact.digest, b.inputs);
    }

public:
    auto share(trace facts) -> provenance {
        if (facts.empty()) [[unlikely]]
            return {};
        if (!std::ranges::is_sorted(facts, less)) [[unlikely]]
            std::ranges::sort(facts, less);
        facts.erase(std::ranges::unique(facts).begin(), facts.end());
        std::size_t key = facts.size();
        for (const auto& item : facts) {
            key = key * 31 + std::hash<node_id>{}(item.fact.node);
            key = key * 31 + std::hash<std::string_view>{}(item.fact.digest.view());
            key = key * 31 + std::hash<provenance>{}(item.inputs);
        }
        auto& group = buckets_[key % buckets_.size()];
        std::lock_guard lock(group.mutex);
        const auto [begin, end] = group.nodes.equal_range(key);
        for (auto it = begin; it != end; ++it)
            if (auto existing = it->second.lock(); existing && existing->facts == facts) [[likely]]
                return existing;
        if (group.nodes.size() >= group.sweep) [[unlikely]] {
            std::erase_if(group.nodes, [](const auto& item) { return item.second.expired(); });
            group.sweep = std::max<std::size_t>(64, group.nodes.size() * 2);
        }
        auto node = std::make_shared<const dependency_graph>(std::move(facts));
        group.nodes.emplace(key, node);
        return node;
    }

    auto merge(provenance result, provenance primary) -> provenance {
        if (!primary || primary == result) [[likely]]
            return result;
        if (!result)
            return primary;
        if (std::ranges::includes(result->facts, primary->facts, less)) [[likely]]
            return result;
        trace all;
        all.reserve(primary->facts.size() + result->facts.size());
        std::ranges::set_union(result->facts, primary->facts, std::back_inserter(all), less);
        return share(std::move(all));
    }
};

class local_graph {
    mutable std::mutex mutex_;
    struct counters {
        std::uint64_t demands{}, roots{}, cache_hits{}, executions{}, completed{}, aborted{}, read_edges{};
    };
    std::map<std::string, counters> counts_;

public:
    std::shared_ptr<repetitions> recorder{};
    trace_pool& traces;
    explicit local_graph(trace_pool& pool) : traces(pool) {}
    void count(std::string_view action, std::size_t edges, bool hit, bool root, bool failed) {
        std::lock_guard lock(mutex_);
        auto& row = counts_[std::string{action}];
        ++row.demands;
        row.roots += root;
        row.cache_hits += hit;
        row.executions += !hit;
        row.completed += !hit && !failed;
        row.aborted += failed;
        row.read_edges += hit ? 0 : edges;
    }
    void report(auto& result) const {
        std::lock_guard lock(mutex_);
        for (const auto& [name, counts] : counts_) {
            auto& item = result[name];
            item.demands += counts.demands;
            item.roots += counts.roots;
            item.cache_hits += counts.cache_hits;
            item.executions += counts.executions;
            item.completed += counts.completed;
            item.aborted += counts.aborted;
            item.read_edges += counts.read_edges;
        }
    }
};

class calculation {
    inline static thread_local std::optional<std::reference_wrapper<calculation>> active_{};
    std::optional<std::reference_wrapper<calculation>> parent_;
    std::optional<std::reference_wrapper<local_graph>> graph_;
    std::string_view name_;
    computed key_;
    trace reads_;
    bool finished_{};

public:
    calculation(std::string_view name, std::string_view subject, std::optional<std::reference_wrapper<local_graph>> graph = {}, std::uint64_t generation = 0)
        : parent_(active_), graph_(graph     ? graph
                                   : parent_ ? parent_->get().graph_
                                             : std::nullopt),
          name_(name), key_{std::string{name}, std::string{subject}, generation} {
        active_ = std::ref(*this);
    }
    calculation(const calculation&) = delete;
    ~calculation() {
        active_ = parent_;
        if (!finished_ && graph_) [[unlikely]]
            graph_->get().count(name_, reads_.size(), false, !parent_, true);
    }
    void realized(std::string_view subject, std::uint64_t generation) const {
        if (graph_ && graph_->get().recorder) [[unlikely]]
            graph_->get().recorder->realized(name_, subject, generation);
    }
    static void depend(const edge& value) {
        if (active_ && value.fact.node)
            active_->get().reads_.push_back(value);
    }
    static void reuse(std::string_view name, const edge& value) {
        depend(value);
        if (active_ && active_->get().graph_)
            active_->get().graph_->get().count(name, 0, true, false, false);
    }
    auto finish() -> edge {
        if (graph_)
            graph_->get().count(name_, reads_.size(), false, !parent_, false);
        auto inputs = graph_           ? graph_->get().traces.share(std::move(reads_))
                      : reads_.empty() ? provenance{}
                                       : std::make_shared<const dependency_graph>(std::move(reads_));
        edge value{{read_kind::derived, node_id{std::move(key_)}, {}}, std::move(inputs)};
        if (parent_)
            parent_->get().reads_.push_back(value);
        finished_ = true;
        return value;
    }
};

template <class compute> auto evaluate(std::string_view action, std::string_view subject, compute&& fn) -> std::invoke_result_t<compute&> {
    calculation node{action, subject};
    if constexpr (std::is_void_v<std::invoke_result_t<compute&>>) {
        fn();
        node.finish();
    } else {
        auto result = fn();
        node.finish();
        return result;
    }
}

template <class value> class derived {
    std::string_view name_;
    std::string subject_;
    const std::uint64_t generation_;
    resident<value> result_;
    mutable edge origin_;

public:
    explicit derived(std::string_view name, std::string subject = {}, std::uint64_t generation = projections::allocate())
        : name_(name), subject_(std::move(subject)), generation_(generation) {}
    auto get() const -> std::shared_ptr<const value> {
        auto item = result_.get();
        if (item) [[likely]]
            calculation::reuse(name_, origin_);
        return item;
    }
    template <class compute> auto demand(compute produce) const -> std::shared_ptr<const value> {
        bool built = false;
        auto value_ptr = result_.demand([&] {
            calculation node{name_, subject_, {}, generation_};
            auto result = produce();
            origin_ = node.finish();
            node.realized(subject_, generation_);
            built = true;
            return result;
        });
        if (!built) [[likely]]
            calculation::reuse(name_, origin_);
        return value_ptr;
    }
    auto publish(std::shared_ptr<const value> item) const -> std::shared_ptr<const value> {
        return demand([&] { return std::move(item); });
    }
};

struct observation {
    node_id key;
    std::string observer;
    content::hash digest;
    std::uint64_t generation{};
};

struct impact {
    std::vector<observation> readers;
    struct pending {
        std::shared_ptr<coroutine::stop_source> stop;
        std::vector<read> inputs;
    };
    std::vector<pending> running;
};

struct dependency_edge {
    std::string scope{}, node{};
    read_kind kind{};
    sql::encoded<node_id> key{};
    std::string digest{}, inputs{};
};
using dependency_edges = sql::table<"dependency_edges", dependency_edge,
                                    sql::primary_key<&dependency_edge::scope, &dependency_edge::node, &dependency_edge::kind, &dependency_edge::key,
                                                     &dependency_edge::digest, &dependency_edge::inputs>>;

struct interest {
    std::string scope{}, observer{};
    sql::encoded<node_id> key{};
    std::string digest{}, current{};
    std::int64_t revision{};
    sql::encoded<std::vector<std::string>> notified{}, roots{};
};
using stored_interests = sql::table<"interests", interest, sql::primary_key<&interest::observer, &interest::key>, sql::index<sql::asc<&interest::scope>>>;

class dependency_index {
public:
    using change = storage::change<dependency_edges, stored_interests>;
    std::atomic<bool> persisted{};

private:
    using ids = std::unordered_set<std::uint64_t>;
    using sources = std::unordered_map<provenance, std::vector<std::reference_wrapper<const read>>>;
    using routes = std::map<std::string, sources, std::less<>>;
    struct links {
        std::unordered_set<provenance> parents;
        ids readers;
    };
    struct subscription {
        observation seen;
        std::int64_t revision{};
        content::hash current;
        std::set<std::string, std::less<>> notified;
        std::unordered_set<provenance> roots;
        std::shared_ptr<coroutine::stop_source> stop;
    };

    struct scope {
        std::string name;
        const std::atomic<bool>& persisted;
        std::mutex mutex;
        routes paths, patterns;
        std::map<std::string, projectmodel::source_filter, std::less<>> filters;
        std::unordered_map<provenance, links> nodes;
        std::unordered_map<std::uint64_t, subscription> entries;
        std::map<std::string, std::unordered_map<node_id, std::uint64_t>, std::less<>> observers;
        util::ordered_log<change> log;
        bool silent{};

        void record(change item) {
            if (persisted.load() && !silent)
                log.push(std::move(item));
        }

        auto rows(const provenance& node) const -> std::ranges::view auto {
            return node->facts | std::views::transform([&](const edge& item) {
                       return dependency_edge{.scope = name,
                                              .node = node->digest().str(),
                                              .kind = item.fact.kind,
                                              .key = item.fact.node,
                                              .digest = item.fact.digest.str(),
                                              .inputs = item.inputs ? item.inputs->digest().str() : std::string{}};
                   });
        }
        static auto key_of(dependency_edge row) -> storage::key<dependency_edges> {
            return {{std::move(row.scope), std::move(row.node), row.kind, std::move(row.key), std::move(row.digest), std::move(row.inputs)}};
        }
        void record(const provenance& node, bool present) {
            if (!persisted.load() || silent)
                return;
            for (auto row : rows(node))
                if (present)
                    log.push(std::move(row));
                else
                    log.push(key_of(std::move(row)));
        }

        auto row(const subscription& item) const -> interest {
            auto roots = item.roots | std::views::transform([](const provenance& root) { return root->digest().str(); }) | std::ranges::to<std::vector>();
            std::ranges::sort(roots);
            return {.scope = name,
                    .observer = item.seen.observer,
                    .key = item.seen.key,
                    .digest = item.seen.digest.str(),
                    .current = item.current.str(),
                    .revision = item.revision,
                    .notified = std::vector<std::string>{item.notified.begin(), item.notified.end()},
                    .roots = std::move(roots)};
        }

        void capture() {
            log.push(storage::reset{});
            for (const auto& node : nodes | std::views::keys)
                for (auto row : rows(node))
                    log.push(std::move(row));
            for (const auto& item : entries | std::views::values)
                if (!item.stop)
                    log.push(row(item));
        }

        void visit(const provenance& node, auto&& child, auto&& leaf) {
            for (const auto& item : node->facts) {
                if (item.inputs) {
                    child(item.inputs);
                    continue;
                }
                const auto& fact = item.fact;
                const auto given = fact.node.as<world_input>();
                if (!given || fact.kind != read_kind::environment)
                    continue;
                std::visit(
                    [&]<class input_type>(const input_type& seen) {
                        if constexpr (std::same_as<input_type, input::layout>)
                            leaf(patterns, seen.pattern, fact);
                        else if constexpr (!std::same_as<input_type, input::host>)
                            leaf(paths, seen.path, fact);
                    },
                    *given);
            }
        }

        auto connect(const provenance& node) -> links& {
            auto [it, added] = nodes.try_emplace(node);
            auto& edges = it->second;
            if (added)
                record(node, true);
            if (added)
                visit(
                    node, [&](const provenance& child) { connect(child).parents.insert(node); },
                    [&](routes& index, std::string_view path, const read& fact) {
                        if (&index == &patterns)
                            filters.try_emplace(std::string{path}, path);
                        index[std::string{path}][node].emplace_back(fact);
                    });
            return edges;
        }

        void prune(provenance node) {
            auto it = nodes.find(node);
            if (it == nodes.end() || !it->second.readers.empty() || !it->second.parents.empty())
                return;
            nodes.erase(it);
            record(node, false);
            visit(
                node,
                [&](const provenance& child) {
                    if (auto at = nodes.find(child); at != nodes.end() && at->second.parents.erase(node))
                        prune(child);
                },
                [&](routes& index, std::string_view path, const read&) {
                    auto at = index.find(path);
                    if (at != index.end() && at->second.erase(node) && at->second.empty()) {
                        if (&index == &patterns)
                            filters.erase(at->first);
                        index.erase(at);
                    }
                });
        }

        void attach(subscription& item, const provenance& root) {
            if (!root || !item.roots.insert(root).second)
                return;
            connect(root).readers.insert(item.seen.generation);
            if (item.stop)
                for (const auto& edge : root->facts)
                    if (edge.inputs && item.roots.erase(edge.inputs))
                        nodes.at(edge.inputs).readers.erase(item.seen.generation);
        }

        void detach(subscription& item, const provenance& keep = {}) {
            for (const auto& root : item.roots) {
                if (root == keep)
                    continue;
                nodes.at(root).readers.erase(item.seen.generation);
                prune(root);
            }
            if (keep)
                std::erase_if(item.roots, [&](const auto& root) { return root != keep; });
            else
                item.roots.clear();
        }

        void remove(std::uint64_t id) {
            auto it = entries.find(id);
            detach(it->second);
            entries.erase(it);
        }

        struct reach {
            const scope& owner;
            std::string_view writer;
            std::int64_t revision{};
            impact result{};
            std::unordered_map<std::uint64_t, std::size_t> jobs{};
            ids selected{};
            std::unordered_map<provenance, ids> reachable{};
            std::vector<std::pair<provenance, bool>> pending{};
            std::set<std::pair<bool, std::string_view>> included{};

            void include(bool pattern, std::string_view route, const sources& matches) {
                if (!included.emplace(pattern, route).second)
                    return;
                for (const auto& [root, facts] : matches) {
                    pending.emplace_back(root, false);
                    while (!pending.empty()) {
                        const auto [node, finish] = std::move(pending.back());
                        pending.pop_back();
                        if (reachable.contains(node))
                            continue;
                        const auto& edges = owner.nodes.at(node);
                        if (!finish && !edges.parents.empty()) {
                            pending.emplace_back(node, true);
                            for (const auto& parent : edges.parents)
                                if (!reachable.contains(parent))
                                    pending.emplace_back(parent, false);
                            continue;
                        }
                        auto& running = reachable[node];
                        for (const auto& parent : edges.parents)
                            running.insert_range(reachable.at(parent));
                        for (auto id : edges.readers)
                            notice(id, running);
                    }
                    for (auto index : reachable.at(root))
                        for (const read& fact : facts)
                            result.running[index].inputs.push_back(fact);
                }
            }

            void notice(std::uint64_t id, ids& running) {
                const auto& item = owner.entries.at(id);
                if (item.revision > revision)
                    return;
                if (!item.stop) {
                    if (item.seen.observer != writer && selected.insert(id).second)
                        result.readers.push_back(item.seen);
                    return;
                }
                if (item.seen.observer != writer || item.revision == revision)
                    return;
                const auto [pos, first] = jobs.try_emplace(id, result.running.size());
                if (first)
                    result.running.push_back({item.stop, {}});
                running.insert(pos->second);
            }
        };

        auto affected(std::string_view writer, std::int64_t revision, std::span<const std::string> changed, bool subtree) -> impact {
            reach walk{*this, writer, revision};
            for (const auto& path : changed) {
                for (std::string_view at = path;;) {
                    if (auto it = paths.find(at); it != paths.end())
                        walk.include(false, it->first, it->second);
                    const auto slash = at.rfind('/');
                    if (slash == at.npos)
                        break;
                    at = at.substr(0, slash);
                }
                if (!subtree)
                    continue;
                const auto prefix = path + "/";
                for (auto it = paths.lower_bound(prefix); it != paths.end() && it->first.starts_with(prefix); ++it)
                    walk.include(false, it->first, it->second);
            }
            for (const auto& [pattern, readers] : patterns) {
                const auto& filter = filters.at(pattern);
                if (subtree || std::ranges::any_of(changed, [&](const auto& path) { return filter.matches(path); }))
                    walk.include(true, pattern, readers);
            }
            return std::move(walk.result);
        }
    };

    std::shared_mutex registry_;
    std::map<std::string, std::shared_ptr<scope>, std::less<>> scopes_;
    std::atomic_uint64_t next_{};

    static auto journal(std::string_view observer) -> std::string_view { return observer.substr(0, observer.find(separator)); }
    auto find(std::string_view observer) -> std::shared_ptr<scope> {
        std::shared_lock lock(registry_);
        auto it = scopes_.find(journal(observer));
        return it == scopes_.end() ? nullptr : it->second;
    }
    auto acquire(std::string_view observer) -> std::shared_ptr<scope> {
        if (auto area = find(observer))
            return area;
        std::unique_lock lock(registry_);
        auto& area = scopes_[std::string{journal(observer)}];
        if (!area)
            area = std::make_shared<scope>(std::string{journal(observer)}, persisted);
        return area;
    }
    auto all(std::string_view journal) -> std::vector<std::pair<std::string, std::shared_ptr<scope>>> {
        std::shared_lock lock(registry_);
        std::vector<std::pair<std::string, std::shared_ptr<scope>>> out;
        for (const auto& [name, area] : scopes_)
            if (journal.empty() || journal == name)
                out.emplace_back(name, area);
        return out;
    }
    void release(std::string_view observer, const std::shared_ptr<scope>& area) {
        if (!area->entries.empty() || area->log.busy())
            return;
        std::unique_lock lock(registry_);
        if (area.use_count() == 2)
            scopes_.erase(scopes_.find(journal(observer)));
    }

public:
    trace_pool traces;

    struct usage {
        std::size_t nodes{}, routes{}, subscriptions{};
    };

    auto statistics(std::string_view observer) -> usage {
        auto area = find(observer);
        if (!area)
            return {};
        std::lock_guard lock(area->mutex);
        usage out{.nodes = area->nodes.size(), .subscriptions = area->entries.size()};
        for (const routes& index : {std::cref(area->paths), std::cref(area->patterns)})
            for (const auto& matched : index | std::views::values)
                out.routes += matched.size();
        return out;
    }

    struct ticket {
        std::weak_ptr<scope> area;
        std::uint64_t id{};
        explicit operator bool() const { return id != 0; }
        void record(const provenance& facts) const {
            if (auto active = area.lock()) {
                std::lock_guard lock(active->mutex);
                if (auto it = active->entries.find(id); it != active->entries.end())
                    active->attach(it->second, facts);
            }
        }
    };

    class request {
        dependency_index& index_;
        std::shared_ptr<scope> area_;
        std::uint64_t id_;

    public:
        std::shared_ptr<coroutine::stop_source> stop = std::make_shared<coroutine::stop_source>();
        request(dependency_index& index, std::string_view observer, std::int64_t revision, ticket& target)
            : index_(index), area_(index.acquire(observer)), id_(++index.next_) {
            std::lock_guard lock(area_->mutex);
            target = {area_, id_};
            auto& item = area_->entries[id_];
            item.seen = {{}, std::string{observer}, {}, id_};
            item.revision = revision;
            item.stop = stop;
        }
        request(const request&) = delete;
        ~request() {
            std::lock_guard lock(area_->mutex);
            auto observer = std::move(area_->entries.at(id_).seen.observer);
            area_->remove(id_);
            index_.release(observer, area_);
        }
    };

    void observe(std::string_view observer, std::int64_t revision, const read& contract, const provenance& facts) {
        auto area = acquire(observer);
        std::lock_guard lock(area->mutex);
        auto& id = area->observers[std::string{observer}][contract.node];
        if (id && area->entries.at(id).revision > revision)
            return;
        auto old = std::exchange(id, ++next_);
        auto& item = area->entries[id];
        item.seen = {contract.node, std::string{observer}, contract.digest, id};
        item.revision = revision;
        item.current = contract.digest;
        area->attach(item, facts);
        area->record(area->row(item));
        if (old)
            area->remove(old);
    }

    auto affected(std::string_view writer, std::int64_t revision, std::span<const std::string> paths, bool subtree) -> impact {
        auto area = find(writer);
        if (!area)
            return {};
        impact result;
        {
            std::lock_guard lock(area->mutex);
            result = area->affected(writer, revision, paths, subtree);
        }
        for (auto& job : result.running) {
            std::ranges::sort(job.inputs, {}, [](const read& item) { return std::tie(item.kind, item.node, item.digest); });
            job.inputs.erase(std::ranges::unique(job.inputs).begin(), job.inputs.end());
        }
        std::ranges::sort(result.readers, {}, &observation::key);
        return result;
    }

    auto acknowledge(const observation& seen, std::string_view writer, const content::hash& digest, std::int64_t revision, const provenance& inputs) -> bool {
        auto area = find(seen.observer);
        if (!area)
            return false;
        std::lock_guard lock(area->mutex);
        const auto it = area->entries.find(seen.generation);
        if (it == area->entries.end() || it->second.revision > revision)
            return false;
        auto& item = it->second;
        if (inputs && !item.roots.contains(inputs)) {
            area->attach(item, inputs);
            area->detach(item, inputs);
        }
        item.revision = revision;
        if (item.current != digest) {
            item.current = digest;
            item.notified.clear();
        }
        const auto told = digest != item.seen.digest && item.notified.emplace(writer).second;
        if (!item.stop)
            area->record(area->row(item));
        return told;
    }

    void persist(bool enabled) {
        if (persisted.exchange(enabled) || !enabled)
            return;
        for (const auto& area : all({}) | std::views::values) {
            std::lock_guard lock(area->mutex);
            area->capture();
        }
    }

    template <std::invocable<std::string_view, std::span<const change>> write_type> void drain(std::string_view journal, bool wait, write_type write) {
        for (const auto& [name, area] : all(journal)) {
            area->log.drain(wait, [&](std::span<const change> batch) { write(name, batch); });
            std::lock_guard lock(area->mutex);
            release(name, area);
        }
    }

    void capture(std::string_view journal) {
        if (persisted.load())
            return;
        for (const auto& area : all(journal) | std::views::values) {
            std::lock_guard lock(area->mutex);
            area->capture();
        }
    }

    void evict(std::string_view journal) {
        auto area = find(journal);
        if (!area)
            return;
        std::lock_guard lock(area->mutex);
        area->silent = true;
        for (const auto& keys : area->observers | std::views::values)
            for (auto id : keys | std::views::values)
                area->remove(id);
        area->silent = false;
        area->observers.clear();
        release(journal, area);
    }

    auto restore(std::string_view journal, std::span<const dependency_edge> edges, std::span<const interest> interests) -> std::size_t {
        std::unordered_multimap<std::string_view, std::reference_wrapper<const dependency_edge>> rows;
        for (const auto& item : edges)
            rows.emplace(item.node, item);
        std::unordered_map<std::string_view, provenance> known;
        const auto build = [&](this const auto& self, const std::string& name) -> provenance {
            if (auto at = known.find(name); at != known.end())
                return at->second;
            const auto [first, last] = rows.equal_range(name);
            if (first == last)
                throw std::runtime_error("a stored interest must name dependency nodes stored in its scope");
            trace facts;
            for (const dependency_edge& item : std::ranges::subrange(first, last) | std::views::values)
                facts.push_back({{item.kind, item.key.get(), content::hash{item.digest}}, item.inputs.empty() ? provenance{} : self(item.inputs)});
            return known[first->first] = traces.share(std::move(facts));
        };
        auto area = acquire(journal);
        std::lock_guard lock(area->mutex);
        area->silent = true;
        for (const auto& entry : interests) {
            auto& id = area->observers[entry.observer][entry.key.get()];
            if (id)
                continue;
            id = ++next_;
            auto& item = area->entries[id];
            item.seen = {entry.key.get(), entry.observer, content::hash{entry.digest}, id};
            item.revision = entry.revision;
            item.current = content::hash{entry.current};
            item.notified.insert_range(entry.notified.get());
            for (const auto& root : entry.roots.get())
                area->attach(item, build(root));
        }
        area->silent = false;
        const auto live = area->nodes | std::views::keys | std::views::transform([](const provenance& node) { return node->digest().str(); }) |
                          std::ranges::to<std::unordered_set>();
        for (const auto& item : edges)
            if (!live.contains(item.node))
                area->record(scope::key_of(item));
        release(journal, area);
        return interests.size();
    }

    void forget(std::string_view observer) {
        auto area = find(observer);
        if (!area)
            return;
        std::lock_guard lock(area->mutex);
        const auto it = area->observers.find(observer);
        if (it == area->observers.end())
            return;
        for (const auto& key : it->second | std::views::keys)
            area->record(storage::key<stored_interests>{{std::string{observer}, key}});
        for (auto id : it->second | std::views::values)
            area->remove(id);
        area->observers.erase(it);
        release(observer, area);
    }
};
}
