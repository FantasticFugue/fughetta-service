export module analysis;
import std;
import fields;
import json;
import content;
import coroutine;
import syntax;
export import inspection;
export import codegen;
export import translation;
export import languages;
export import rustc;
export import rust;

export import lean;

export namespace analysis {
template <class... domains_type> struct references {
    static constexpr std::string_view name = "semantic.references";
    static constexpr std::uint32_t revision = 1;
    using subject_type = semantics::selection;
    using value_type = std::vector<semantics::occurrence>;
    using diagnostic_type = semantics::diagnostic;
    template <class context_type> static auto input(context_type&, const subject_type&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }
    template <class context_type> static auto run(context_type& context, const subject_type& query) -> coroutine::task<semantics::selected> {
        auto group = co_await resolve<context_type, domains_type...>(context, query);
        if (!group.value)
            co_return {.diagnostics = std::move(group.diagnostics)};
        co_return {.value = std::move(group.value->occurrences)};
    }

    template <class context_type, class first_type, class... rest_type>
    static auto resolve(context_type& context, const subject_type& query) -> coroutine::task<semantics::resolution> {
        if constexpr (requires { first_type::selects(query); })
            if (first_type::selects(query))
                co_return co_await first_type::select(context, query);
        if constexpr (sizeof...(rest_type) > 0)
            co_return co_await resolve<context_type, rest_type...>(context, query);
        else
            co_return semantics::resolution{
                .diagnostics = {{.path = query.path, .severity = semantics::level::error, .message = "no semantic frontend for this source"}}};
    }
};

template <class... domains_type> struct lookup {
    static constexpr std::string_view name = "semantic.lookup";
    static constexpr std::uint32_t revision = 1;
    using subject_type = semantics::selection;
    using posting = references<domains_type...>;
    using diagnostic_type = semantics::diagnostic;
    struct value_type {
        std::vector<content::hash> groups;
        meta::skip<std::vector<std::shared_ptr<const semantics::selected>>> entries{};
        operator std::vector<semantics::occurrence>() const {
            std::vector<semantics::occurrence> result;
            for (const auto& item : entries.get())
                result.append_range(*item->value);
            return result;
        }
    };
    static constexpr bool direct_contracts = true;
    static auto restore(value_type& value, const auto& resolve) -> coroutine::task<bool> {
        for (const auto& digest : value.groups) {
            auto group = co_await resolve.template operator()<posting>(digest);
            if (!group || !group->value)
                co_return false;
            value.entries.get().push_back(std::move(group.outcome));
        }
        co_return true;
    }
    template <class context_type> static auto input(context_type& context, const subject_type& query) -> coroutine::task<semantics::resolution> {
        co_return co_await posting::template resolve<context_type, domains_type...>(context, query);
    }
    struct resolved {
        subject_type query;
        semantics::resolution found;
    };
    static auto bind(const subject_type& query, semantics::resolution& result, engine::identity& key) -> resolved {
        subject_type scope{.path = query.path, .emit = query.emit, .manifest = query.manifest};
        key = engine::identify(scope);
        return {std::move(scope), std::move(result)};
    }
    template <class context_type> static auto run(context_type& context, resolved request) -> coroutine::task<engine::outcome<value_type, diagnostic_type>> {
        auto& [query, found] = request;
        if (!found.value)
            co_return {.diagnostics = std::move(found.diagnostics)};
        std::vector<subject_type> requests;
        for (auto& id : found.value->identities)
            requests.push_back({.path = query.path, .emit = query.emit, .manifest = query.manifest, .identity = std::move(id)});
        auto groups = co_await context.template read_all<posting>(std::move(requests));
        value_type result;
        for (auto& group : groups) {
            if (!group->value)
                co_return {.diagnostics = group->diagnostics};
            result.groups.push_back(group.digest.blob());
            result.entries.get().push_back(std::move(group.outcome));
        }
        co_await bind_contracts<context_type, domains_type...>(context, query, result.entries.get());
        co_return {.value = std::move(result), .diagnostics = std::move(found.diagnostics)};
    }

    template <class context_type, class first_type, class... rest_type>
    static auto bind_contracts(context_type& context, const subject_type& query, const std::vector<std::shared_ptr<const semantics::selected>>& groups)
        -> coroutine::task<> {
        if (first_type::selects(query)) {
            if constexpr (requires { first_type::bind(context, query, groups); })
                co_await first_type::bind(context, query, groups);
            else {
                std::map<std::string_view, std::vector<std::uint64_t>> positions;
                for (const auto& group : groups)
                    for (const auto& item : *group->value)
                        if (!item.path.empty() && item.role != "reference")
                            positions[item.path].push_back(item.offset);
                co_await pipeline::bind<typename first_type::contract_domain>(context, positions);
            }
            co_return;
        }
        if constexpr (sizeof...(rest_type) > 0)
            co_await bind_contracts<context_type, rest_type...>(context, query, groups);
    }
};

template <class... domains_type> struct composition {
    using lookup_type = lookup<domains_type...>;

    static auto available(const inspection::request& query) -> bool { return (domains_type::accepts(query) || ...); }

    static auto observes(std::string_view path) -> bool { return syntax::supports(path) || (domains_type::accepts_path(path) || ...); }

    static auto validate_task(syntax::language_id language, const pipeline::task& task) -> std::optional<std::string> {
        return validate_domain_task<domains_type...>(language, task);
    }

    template <class kernel_type>
    static auto contracts(kernel_type& graph, typename kernel_type::scheduler_type io, typename kernel_type::world_type world, std::string path,
                          std::optional<syntax::byte_range> visible = {}) -> coroutine::task<> {
        co_await dispatch_contracts<kernel_type, domains_type...>(graph, io, std::move(world), std::move(path), visible);
    }

    template <class kernel_type>
    static auto locate_declaration(kernel_type& graph, typename kernel_type::scheduler_type io, const typename kernel_type::world_type& world,
                                   const std::string& path, const std::string& symbol) -> coroutine::task<inspection::declaration_lookup> {
        co_return co_await dispatch_declaration<kernel_type, domains_type...>(graph, io, world, path, symbol);
    }

    template <class kernel_type>
    static auto inspect(kernel_type& graph, typename kernel_type::scheduler_type scheduler, const typename kernel_type::world_type& world,
                        inspection::request query, inspection::report& out) -> coroutine::task<> {
        const inspection::session<kernel_type, lookup_type> at{graph, scheduler, world, out};
        co_await dispatch<kernel_type, domains_type...>(at, query);
    }

    template <class first_type, class... rest_type>
    static auto validate_domain_task(syntax::language_id language, const pipeline::task& task) -> std::optional<std::string> {
        if constexpr (requires { first_type::validate_task(language, task); })
            if (auto checked = first_type::validate_task(language, task))
                return checked->empty() ? std::nullopt : checked;
        if constexpr (sizeof...(rest_type) > 0)
            return validate_domain_task<rest_type...>(language, task);
        if (task.defines || task.includes)
            return "expected defines and includes only for C++ tasks";
        if (task.features)
            return "expected features only for rust tasks";
        return std::nullopt;
    }

    template <class kernel_type, class first_type, class... rest_type>
    static auto dispatch_contracts(kernel_type& graph, typename kernel_type::scheduler_type io, typename kernel_type::world_type world, std::string path,
                                   std::optional<syntax::byte_range> visible) -> coroutine::task<> {
        if (first_type::accepts_path(path)) {
            co_await pipeline::contracts<typename first_type::contract_domain>(graph, io, std::move(world), std::move(path), visible);
            co_return;
        }
        if constexpr (sizeof...(rest_type) > 0)
            co_await dispatch_contracts<kernel_type, rest_type...>(graph, io, std::move(world), std::move(path), visible);
        else
            co_await pipeline::contracts<pipeline::syntactic>(graph, io, std::move(world), std::move(path), visible);
    }

    template <class kernel_type, class first_type, class... rest_type>
    static auto dispatch_declaration(kernel_type& graph, typename kernel_type::scheduler_type io, const typename kernel_type::world_type& world,
                                     const std::string& path, const std::string& symbol) -> coroutine::task<inspection::declaration_lookup> {
        if constexpr (requires { first_type::locate_declaration(graph, io, world, path, symbol); })
            if (auto found = co_await first_type::locate_declaration(graph, io, world, path, symbol); found.handled)
                co_return found;
        if constexpr (sizeof...(rest_type) > 0)
            co_return co_await dispatch_declaration<kernel_type, rest_type...>(graph, io, world, path, symbol);
        else
            co_return {};
    }

    template <class kernel_type, class first_type, class... rest_type>
    static auto dispatch(const inspection::session<kernel_type, lookup_type>& at, inspection::request& query) -> coroutine::task<> {
        if (co_await first_type::inspect(at, query))
            co_return;
        if constexpr (sizeof...(rest_type) > 0)
            co_await dispatch<kernel_type, rest_type...>(at, query);
    }
};

using domains =
    composition<lean::analyzer, languages::analyzer<languages::kotlin_check>, languages::analyzer<languages::scala_check>,
                languages::analyzer<languages::csharp_check>, languages::analyzer<languages::fsharp_check>, rust::source_analyzer, translation::analyzer>;

template <class environment_type>
using kernel = engine::kernel_of<environment_type, workspaces::edit_actions, pipeline::actions, codegen::actions, translation::actions, languages::actions,
                                 rustc::actions, rust::actions, lean::actions, engine::actions<domains::lookup_type::posting, domains::lookup_type>>;
}
