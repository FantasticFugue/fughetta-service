export module pipeline;
import std;
import fields;
import json;
import content;
import syntax;
import coroutine;
import async;
import cas;
export import sources;

export namespace pipeline {
using workspaces::entity;
using workspaces::slices;
using workspaces::source;

struct artifacts {
    std::map<std::string, content::hash> entries{};
};

struct backend_key {
    std::string spec;
    content::hash slice;
};

struct backend_unit {
    std::string spec{};
    content::hash slice{};
    artifacts products{};
    std::vector<std::string> externals{};
};

struct task {
    std::string id, path;
    std::optional<std::vector<std::string>> depends_on{}, defines{}, includes{}, features{};
    friend auto operator<=>(const task&, const task&) -> std::strong_ordering = default;
};

struct site {
    entity at{};
    std::string scope{};
    std::vector<task> tasks{};
    friend auto operator==(const site&, const site&) -> bool = default;
    friend auto operator<=>(const site&, const site&) -> std::strong_ordering = default;
};

enum class build_mode : std::uint8_t { check, object, executable };

struct entry {
    std::string path, id;
    build_mode mode{};
    std::string scope{};
    std::vector<std::string> sources{};
    std::vector<task> tasks{};
};

template <class domain_type> auto locate(const entry& from, const entity& at) -> site {
    if constexpr (requires { domain_type::locate(from, at); })
        return domain_type::locate(from, at);
    else
        return site{at, from.scope};
}

template <class diagnostic_type> struct member {
    entity at{};
    std::vector<content::hash> slices{};
    std::vector<std::string> defines{};
    std::vector<diagnostic_type> diagnostics{};
    bool failed{};
};

struct lowered {
    std::vector<content::hash> slices{};
    std::vector<std::string> defines{};
};

inline auto member_key(const entity& of) -> engine::projection { return engine::part::member{of.unit, of.module, of.name}; }

template <class member_type> auto project_member(const std::vector<member_type>& members, const engine::projection& view) -> content::hash {
    const auto wanted = std::get_if<engine::part::member>(&view);
    if (!wanted)
        return {};
    const auto found = std::ranges::find_if(members, [&](const member_type& item) {
        return std::tie(item.at.unit, item.at.module, item.at.name) == std::tie(wanted->unit, wanted->module, wanted->name);
    });
    return found == members.end() ? content::hash{} : content::refer(*found).blob();
}

template <class domain_type> struct target_of {
    using type = domain_type;
};
template <class domain_type>
    requires requires { typename domain_type::target; }
struct target_of<domain_type> {
    using type = typename domain_type::target;
};
template <class domain_type> using target_t = typename target_of<domain_type>::type;

template <class issue_type> struct failure {
    entity at{};
    issue_type diagnostic{};
    friend auto operator==(const failure&, const failure&) -> bool = default;
};

struct blamed {
    entity at;
    std::vector<workspaces::blame_entry> writes;
};

struct broken_reader {
    std::string observer;
    entity contract;
    std::string current{};
};

struct syntactic {
    static constexpr std::string_view contract_name = "contract", configuration = "syntax";
};

template <class context_type> class detached {
public:
    explicit detached(context_type& context) : context_(context) {}
    auto scheduler() const -> decltype(auto) { return context_.get().scheduler(); }
    auto store() const -> decltype(auto) { return context_.get().store(); }
    auto native_work() const -> decltype(auto) { return context_.get().native_work(); }
    auto publish(cas::blob bytes, cas::layout placement = cas::layout::file) const -> coroutine::task<content::hash> {
        return context_.get().publish(std::move(bytes), placement);
    }
    auto pool() const -> decltype(auto) { return context_.get().pool(); }
    auto admit() const -> decltype(auto) { return context_.get().admit(); }

private:
    std::reference_wrapper<context_type> context_;
};

template <class context_type> auto slice_of(context_type& context, const entity& of, engine::projection view) -> coroutine::task<content::hash> {
    co_return co_await context.template read<slices, true>(source{of.module, of.origin}, std::move(view));
}

template <class domain_type> struct index_of {
    using type = slices;
};
template <class domain_type>
    requires requires { typename domain_type::index; }
struct index_of<domain_type> {
    using type = typename domain_type::index;
};

template <class domain_type> struct contract_domain {
    using type = domain_type;
};
template <class domain_type>
    requires requires { typename domain_type::contracts; }
struct contract_domain<domain_type> {
    using type = typename domain_type::contracts;
};

template <class domain_type> struct contract_action {
    using index = typename index_of<domain_type>::type;
    static constexpr std::string_view name = domain_type::contract_name;
    static constexpr std::uint32_t revision = 1;
    static constexpr auto kind = engine::read_kind::contract;
    using subject_type = entity;
    using value_type = std::map<std::string, content::ref<syntax::contract_form>>;
    using diagnostic_type = std::string;

    struct arguments {
        std::string configuration;
        content::hash group;
        meta::skip<std::shared_ptr<const engine::outcome_of<index>>> declarations;
    };
    struct bound {
        entity group;
        std::shared_ptr<const engine::outcome_of<index>> declarations;
    };

    template <class context_type> static auto input(context_type& context, const entity& group) -> coroutine::task<arguments> {
        const source path{group.module, group.origin};
        const engine::projection projection = engine::part::facet{"group", group.name};
        const auto sliced = co_await context.template read<index>(path, projection);
        co_return arguments{std::string{domain_type::configuration}, context.template project<index>(path, sliced, projection), {sliced.outcome}};
    }

    static auto bind(const entity& group, const arguments& input, engine::identity& key) -> bound {
        if (!input.group.empty())
            key = engine::identify(group.name);
        return {group, input.declarations.get()};
    }

    template <class context_type> static auto run(context_type&, const bound& request) -> coroutine::task<engine::outcome<value_type, std::string>> {
        const auto& [group, sliced] = request;
        engine::outcome<value_type, std::string> out{.value = value_type{}};
        if (sliced->value)
            for (const auto& member : sliced->value->symbols)
                if (entity::within(member.id, group.name))
                    out.value->emplace(member.id, member.contract);
        if (out.value->empty())
            co_return {.diagnostics = {std::format("{} declares no {}", group.module, group.name)}};
        co_return out;
    }

    static auto project(const value_type& members, const engine::projection& view) -> content::hash {
        const auto wanted = std::get_if<engine::part::contract>(&view);
        if (!wanted)
            throw std::invalid_argument("expected a contract projection");
        const auto found = members.find(wanted->id);
        return found == members.end() ? content::hash{} : found->second.blob();
    }
};

template <class domain_type> using contract = contract_action<typename contract_domain<domain_type>::type>;

template <class domain_type = syntactic, class context_type, class positions_type>
auto bind(context_type& context, positions_type& positions, const std::map<std::string, engine::producer, std::less<>>& origins = {}) -> coroutine::task<> {
    std::vector<entity> dependencies;
    for (auto& [path, offsets] : positions) {
        std::ranges::sort(offsets);
        offsets.erase(std::ranges::unique(offsets).begin(), offsets.end());
        auto file = source{std::string{path}};
        if (const auto at = origins.find(path); at != origins.end())
            file.origin = at->second;
        auto groups = co_await context.template select<slices>(file, std::move(offsets));
        for (auto& id : groups)
            dependencies.push_back({file.path, std::move(id), {}, file.origin});
    }
    if (!dependencies.empty())
        co_await context.template read_all<contract<domain_type>>(std::move(dependencies));
}

template <class domain_type> struct frontend {
    static constexpr std::string_view name = domain_type::frontend_name;
    static constexpr std::uint32_t revision = 2;
    using subject_type = site;
    using value_type = lowered;
    using diagnostic_type = typename domain_type::diagnostic;

    template <class context_type>
    static auto input(context_type& context, const site& of) -> coroutine::task<std::tuple<std::string, std::string, content::hash, content::hash>> {
        const auto read = [&](engine::projection view) {
            if constexpr (requires { domain_type::slice(context, of.at, view); })
                return domain_type::slice(context, of.at, std::move(view));
            else {
                if (std::holds_alternative<engine::part::contract>(view) && !of.at.name.empty())
                    return context.template read<contract<domain_type>, true>(entity{of.at.module, of.at.name, {}, of.at.origin}, std::move(view));
                return slice_of(context, of.at, std::move(view));
            }
        };
        const auto contract = co_await read(engine::part::contract{of.at.name}), body = co_await read(engine::part::body{of.at.name});
        co_return std::tuple{std::string{domain_type::configuration}, of.scope, contract, body};
    }

    template <class context_type> static auto run(context_type& context, const site& of) -> coroutine::task<engine::outcome<value_type, diagnostic_type>> {
        co_return co_await domain_type::analyze(context, of);
    }
};

template <class domain_type> struct backend {
    static constexpr std::string_view name = domain_type::backend_name;
    static constexpr std::uint32_t revision = 1;
    static constexpr auto kind = engine::read_kind::immutable;
    using subject_type = backend_key;
    using value_type = backend_unit;
    using diagnostic_type = typename domain_type::diagnostic;

    template <class context_type> static auto input(context_type&, const backend_key&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }

    template <class context_type>
    static auto run(context_type& context, const backend_key& key) -> coroutine::task<engine::outcome<backend_unit, diagnostic_type>> {
        detached<context_type> pure{context};
        co_return co_await domain_type::generate(pure, key);
    }
};

template <class domain_type> struct assembly {
    static constexpr std::string_view name = domain_type::assembly_name;
    static constexpr std::uint32_t revision = 2;
    using subject_type = entry;
    using value_type = typename domain_type::verdict;
    using diagnostic_type = failure<typename domain_type::diagnostic>;
    using generator = backend<target_t<domain_type>>;

    template <class context_type> static auto input(context_type&, const entry& from) -> coroutine::task<std::tuple<std::string, std::string, std::string>> {
        co_return std::tuple{std::string{domain_type::configuration}, std::string{engine::tag<generator>}, std::string{domain_type::spec(from.mode)}};
    }

    template <class context_type> static auto run(context_type& context, const entry& from) -> coroutine::task<engine::outcome<value_type, diagnostic_type>> {
        engine::outcome<value_type, diagnostic_type> out;
        const auto spec = std::string{domain_type::spec(from.mode)};
        std::vector<backend_unit> units;
        auto wave = co_await roots(context, from);
        std::set<entity> reached{wave.begin(), wave.end()};
        std::set<content::hash> generated;
        bool failed = false;
        const auto report = [&](const entity& at, const typename domain_type::diagnostic& issue) {
            if (!std::ranges::contains(out.diagnostics, diagnostic_type{at, issue}))
                out.diagnostics.push_back({at, issue});
        };
        while (!wave.empty()) {
            std::vector<backend_key> keys;
            std::vector<entity> owners;
            const auto accept = [&](const entity& at, const auto& diagnostics, const auto& result) {
                for (const auto& diagnostic : diagnostics)
                    report(at, diagnostic);
                if (!result) {
                    failed = true;
                    return;
                }
                for (const auto& slice : result->get().slices)
                    if (generated.insert(slice).second) {
                        keys.push_back({spec, slice});
                        owners.push_back(at);
                    }
            };
            if constexpr (requires { typename domain_type::host; }) {
                for (const auto& at : wave) {
                    const auto site = locate<domain_type>(from, at);
                    if (!at.name.empty())
                        co_await frontend<domain_type>::input(context, site);
                    auto host = co_await domain_type::host_of(context, site);
                    using item = member<typename domain_type::diagnostic>;
                    using borrowed = std::optional<std::reference_wrapper<const item>>;
                    if (!host.value) {
                        accept(at, host.diagnostics, borrowed{});
                        continue;
                    }
                    const auto compiled = co_await context.template read<typename domain_type::host>(std::move(*host.value), member_key(at));
                    if (!compiled->value) {
                        accept(at, compiled->diagnostics, borrowed{});
                        continue;
                    }
                    const auto& members = compiled->value->members;
                    const auto found = std::ranges::find(members, at, &item::at);
                    if (found == members.end())
                        throw std::logic_error(std::format("expected compiler member {}#{}", at.module, at.name));
                    accept(at, found->diagnostics, found->failed ? borrowed{} : borrowed{std::cref(*found)});
                }
            } else {
                const auto analyzed = co_await context.template read_all<frontend<domain_type>>(
                    wave | std::views::transform([&](const entity& at) { return locate<domain_type>(from, at); }) | std::ranges::to<std::vector>());
                for (const auto& [at, node] : std::views::zip(wave, analyzed))
                    accept(at, node->diagnostics, node->value ? std::optional{std::cref(*node->value)} : std::nullopt);
            }
            std::vector<entity> next;
            const auto built = co_await context.template read_all<generator>(keys);
            for (const auto& [owner, node] : std::views::zip(owners, built)) {
                for (const auto& diagnostic : node->diagnostics)
                    report(owner, diagnostic);
                failed |= !node->value;
                if (!node->value)
                    continue;
                for (const auto& external : node->value->externals)
                    if (auto target = co_await domain_type::resolve(context, from, owner, external); target && reached.insert(*target).second)
                        next.push_back(std::move(*target));
                units.push_back(*node->value);
            }
            wave = std::move(next);
        }
        if (failed)
            co_return out;
        auto linked = co_await domain_type::link(context, std::move(units), from);
        out.value = std::move(linked.value);
        for (const auto& diagnostic : linked.diagnostics)
            report({from.path, from.id}, diagnostic);
        co_return out;
    }

    template <class context_type> static auto roots(context_type& context, const entry& from) -> coroutine::task<std::vector<entity>> {
        if (!from.id.empty())
            co_return std::vector<entity>{{from.path, from.id}};
        if constexpr (requires { domain_type::roots(context, from); })
            co_return co_await domain_type::roots(context, from);
        else {
            auto paths = from.sources.empty() ? std::vector<std::string>{from.path} : from.sources;
            const auto sliced = co_await context.template read_all<slices>(paths | std::views::transform([](const std::string& path) { return source{path}; }) |
                                                                           std::ranges::to<std::vector>());
            std::vector<entity> out;
            for (const auto& [path, found] : std::views::zip(paths, sliced))
                if (found->value)
                    for (const auto& slice : found->value->symbols)
                        if (!slice.id.contains('/'))
                            out.push_back({path, slice.id});
            co_return out;
        }
    }
};

template <class domain_type> struct stages {
    template <class environment_type, class... more_type>
    using kernel = engine::kernel_of<
        environment_type, workspaces::edit_actions,
        engine::actions<slices, contract<domain_type>, frontend<domain_type>, backend<target_t<domain_type>>, assembly<domain_type>, more_type...>>;
};

template <class index = slices, class kernel_type>
auto groups(kernel_type& kernel, typename kernel_type::scheduler_type scheduler, typename kernel_type::world_type world, std::string path,
            std::optional<syntax::byte_range> visible = {}) -> coroutine::task<std::vector<entity>> {
    const auto sliced = co_await kernel.template demand<index>(scheduler, world, source{path});
    std::vector<entity> out;
    if (sliced->value)
        for (const auto& member : sliced->value->symbols)
            if ((!visible || !std::same_as<index, slices> ||
                 !std::ranges::any_of(sliced->value->symbols,
                                      [&](const auto& child) {
                                          return child.id != member.id && entity::within(child.id, member.id) &&
                                                 std::ranges::any_of(child.origin,
                                                                     [&](auto span) { return span.first <= visible->first && visible->second <= span.second; });
                                      })) &&
                (!visible || std::ranges::any_of(member.origin, [&](auto span) { return span.first < visible->second && visible->first < span.second; })))
                out.push_back({path, member.id});
    co_return out;
}

template <class domain_type, class kernel_type>
auto contracts(kernel_type& kernel, typename kernel_type::scheduler_type scheduler, typename kernel_type::world_type world, std::string path,
               std::optional<syntax::byte_range> visible = {}) -> coroutine::task<std::vector<engine::evaluated<contract<domain_type>>>> {
    const auto all = co_await groups<typename contract<domain_type>::index>(kernel, scheduler, world, std::move(path), visible);
    co_return co_await kernel.template demand_all<contract<domain_type>>(scheduler, world, all);
}

struct contract_value {
    entity location;
    content::hash digest;
    engine::provenance inputs;
    std::string excerpt{};
};

template <class producer, class kernel_type>
auto generated_text(kernel_type& kernel, typename kernel_type::scheduler_type scheduler, const typename kernel_type::world_type& snapshot,
                    const engine::producer& origin, const std::string& path) -> coroutine::task<cas::blob> {
    auto key = co_await kernel.template subject_of<producer>(scheduler, engine::evaluation{origin.action, origin.subject, {}, origin.spelled});
    if (!key)
        throw std::runtime_error(std::format("expected the producer of {} in the content store", path));
    const auto result = co_await kernel.template demand<producer>(scheduler, snapshot, std::move(*key));
    if (!result->value)
        co_return cas::blob{};
    co_return co_await kernel.store().get(scheduler, result->value->generated.at(path).text);
}

template <class action_type, class kernel_type>
auto inspect_contract(kernel_type& kernel, typename kernel_type::scheduler_type scheduler, const typename kernel_type::world_type& snapshot,
                      const engine::evaluation& parts, std::span<const engine::observation> readers) -> coroutine::task<contract_value> {
    const auto decoded = co_await kernel.template subject_of<action_type>(scheduler, parts);
    const auto view = co_await kernel.complete(scheduler, parts.view);
    if (!decoded || !view)
        throw std::runtime_error(std::format("expected the observed {} subject in the content store", std::string_view{action_type::name}));
    const auto& subject = *decoded;
    const auto result = co_await kernel.template demand<action_type>(scheduler, snapshot, subject);
    contract_value value{.location = {}, .digest = engine::projected(result, *view), .inputs = result.dependencies};
    if (std::ranges::all_of(readers, [&](const auto& reader) { return reader.digest == value.digest; }))
        co_return value;
    if constexpr (std::same_as<typename action_type::subject_type, entity>) {
        value.location = subject;
        const auto sliced = co_await kernel.template demand<typename action_type::index>(scheduler, snapshot, source{subject.module, subject.origin});
        if (sliced->value) {
            const auto found = std::ranges::find(sliced->value->symbols, subject.name, &syntax::source_slice::id);
            if (found != sliced->value->symbols.end()) {
                cas::blob text;
                if (subject.origin.empty())
                    text = co_await io::blocking(scheduler, kernel.pool(), [&] { return snapshot.file(subject.module).bytes; });
                else {
                    std::optional<coroutine::task<cas::blob>> excerpt;
                    kernel.visit_action(
                        subject.origin.action, [&]<class action>
                            requires requires(const typename action::value_type& value) { value.generated.at(subject.module).text; }
                        { excerpt.emplace(generated_text<action>(kernel, scheduler, snapshot, subject.origin, subject.module)); });
                    text = co_await std::move(excerpt.value());
                }
                if (text)
                    for (const auto& [begin, end] : found->origin) {
                        if (!value.excerpt.empty())
                            value.excerpt += "\n";
                        value.excerpt.append(*text, begin, end - begin);
                    }
            }
        }
    } else {
        if constexpr (std::same_as<typename action_type::subject_type, std::string>)
            value.location = {subject, std::string{action_type::name}};
        else
            value.location = {subject.manifest, subject.name.empty() ? std::string{action_type::name} : subject.name};
        value.excerpt = action_type::describe(*result.outcome);
    }
    co_return value;
}

template <class kernel_type>
auto conflicts(kernel_type& kernel, typename kernel_type::scheduler_type scheduler, const typename kernel_type::world_type& world,
               const std::vector<std::string>& paths, bool subtree = false) -> coroutine::task<std::vector<broken_reader>> {
    const auto snapshot = world.unobserved();
    const auto writer = world.observer();
    auto affected = co_await io::blocking(scheduler, kernel.pool(), [&] { return kernel.interests.affected(writer, world.revision(), paths, subtree); });
    if (!affected.running.empty()) {
        std::vector<std::shared_ptr<coroutine::stop_source>> obsolete;
        co_await io::blocking(scheduler, kernel.pool(), [&] {
            std::unordered_map<engine::node_id, content::hash> checked;
            for (const auto& job : affected.running)
                for (const auto& input : job.inputs) {
                    auto [at, inserted] = checked.try_emplace(input.node);
                    if (inserted)
                        at->second = snapshot.look(*input.node.template as<engine::world_input>());
                    if (at->second != input.digest) {
                        obsolete.push_back(job.stop);
                        break;
                    }
                }
        });
        for (const auto& stop : obsolete)
            stop->request_stop();
    }
    auto groups = affected.readers | std::views::chunk_by([](const auto& a, const auto& b) { return a.key == b.key; });
    std::vector<std::span<const engine::observation>> batches;
    for (auto group : groups)
        batches.emplace_back(group);
    std::vector<contract_value> values(batches.size());
    co_await coroutine::when_all(
        std::views::iota(0uz, batches.size()) | std::views::transform([&](std::size_t index) -> coroutine::task<> {
            const auto group = batches[index];
            const auto& parts = *group.front().key.template as<engine::evaluation>();
            std::optional<coroutine::task<contract_value>> task;
            kernel.visit_action(
                parts.action, [&]<class action_type>
                    requires(engine::kind_of<action_type> == engine::read_kind::contract)
                { task.emplace(inspect_contract<action_type>(kernel, scheduler, snapshot, parts, std::span<const engine::observation>{group})); });
            values[index] = co_await std::move(task.value());
        }));
    std::vector<broken_reader> out;
    std::size_t i = 0;
    for (auto group : groups) {
        const auto& value = values[i++];
        for (const auto& seen : group)
            if (kernel.interests.acknowledge(seen, writer, value.digest, world.revision(), value.inputs)) {
                auto reader = seen.observer.substr(seen.observer.find(engine::separator) + 1);
                if (std::ranges::none_of(out, [&](const auto& other) { return reader == other.observer && other.contract == value.location; }))
                    out.push_back({std::move(reader), value.location, value.excerpt});
            }
    }
    co_return out;
}

template <class action_type, class kernel_type>
auto diagnose(kernel_type& kernel, typename kernel_type::scheduler_type scheduler, typename kernel_type::world_type world,
              typename action_type::subject_type subject) -> coroutine::task<std::vector<typename action_type::diagnostic_type>> {
    const auto checked = co_await kernel.template demand<action_type>(scheduler, std::move(world), std::move(subject));
    co_return checked->diagnostics;
}

template <class domain_type, class kernel_type>
auto verify(kernel_type& kernel, typename kernel_type::scheduler_type scheduler, typename kernel_type::world_type world, entry from)
    -> coroutine::task<engine::evaluated<assembly<domain_type>>> {
    co_return co_await kernel.template demand<assembly<domain_type>>(scheduler, world, std::move(from));
}

template <class index = slices, class kernel_type, std::ranges::input_range failed_type>
auto attribute(kernel_type& kernel, typename kernel_type::scheduler_type scheduler, typename kernel_type::world_type world, failed_type&& failed)
    -> coroutine::task<std::vector<blamed>> {
    std::vector<blamed> out;
    for (const entity& at : failed) {
        if (std::ranges::contains(out, at, &blamed::at))
            continue;
        const auto sliced = co_await kernel.template demand<index>(scheduler, world, source{at.module, at.origin});
        blamed found{at, {}};
        if (sliced->value && at.origin.empty())
            if (const auto slice = std::ranges::find(sliced->value->symbols, at.name, &syntax::source_slice::id); slice != sliced->value->symbols.end())
                for (const auto& [begin, end] : slice->origin)
                    for (auto& write :
                         co_await io::blocking(scheduler, kernel.pool(), [world, path = at.module, begin, end] { return world.blame(path, begin, end); }))
                        if (!std::ranges::contains(found.writes, write.revision, &workspaces::blame_entry::revision))
                            found.writes.push_back(std::move(write));
        out.push_back(std::move(found));
    }
    co_return out;
}

using actions = engine::actions<slices, contract<syntactic>>;
}
