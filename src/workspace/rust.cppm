export module rust;
import std;
import syntax;
import inspection;
import utility;
import async;
import content;
import coroutine;
import engine;
import json;
import languages;
import rustc;
import native;
import semantics;
import sources;
import projectmodel;
import toolchain;
import codegen;

export namespace rust {
struct target {
    std::vector<pipeline::task> tasks;
    bool emit{};
};

struct resolve {
    static constexpr std::string_view name = "rust.resolve";
    static constexpr std::uint32_t revision = 1;
    using subject_type = target;
    using value_type = rustc::crate;
    using diagnostic_type = semantics::diagnostic;
    using result = engine::outcome<value_type, diagnostic_type>;

    template <class context_type> static auto input(context_type&, const target&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }
    template <class context_type> static auto run(context_type& context, const target& selected) -> coroutine::task<result> {
        const auto& units = selected.tasks;
        result report;
        std::map<std::string, std::size_t> indices;
        std::vector<std::vector<std::size_t>> links(units.size());
        for (const auto& [position, unit, depends] : std::views::zip(std::views::iota(std::size_t{0}), units, links)) {
            if (unit.depends_on)
                depends.append_range(*unit.depends_on | std::views::transform([&](const auto& name) { return indices.at(name); }));
            indices.emplace(unit.id, position);
        }
        std::vector<std::map<std::string, content::hash>> libraries(units.size());
        std::vector<std::string> names(units.size());
        const auto last = units.size() - 1;
        using built = std::span<const engine::evaluated<rustc::frontend>>;
        const auto command_at = [&](std::size_t index, built outputs) {
            const auto& task = units[index];
            rustc::crate command{.path = task.path, .name = task.id, .disambiguator = task.id};
            if (task.features)
                command.features = *task.features;
            for (const auto& dep : links[index]) {
                command.dependencies.push_back({.name = units[dep].id, .filename = names[dep], .metadata = outputs[dep]->value->metadata});
                command.libraries.insert_range(libraries[dep]);
            }
            return command;
        };
        const auto outputs = co_await context.template chain<rustc::frontend>(
            links, links[last],
            [&](std::size_t index, built finished) -> rustc::crate {
                auto command = command_at(index, finished);
                command.encode_mir = selected.emit;
                libraries[index] = command.libraries;
                for (const auto& dependency : command.dependencies)
                    libraries[index].try_emplace(dependency.filename, dependency.metadata);
                names[index] = std::format("lib{}-{}.rmeta", command.name, command.disambiguator);
                return command;
            },
            engine::part::facet{"metadata"});
        for (const auto& output : outputs)
            if (output)
                report.diagnostics.append_range(output->diagnostics);
        for (const auto& dep : links[last])
            if (!outputs[dep] || !outputs[dep]->value)
                co_return report;
        auto command = command_at(last, outputs);
        command.emit = selected.emit;
        report.value = std::move(command);
        co_return report;
    }
};

struct compiled {
    std::vector<codegen::member> members{};
    std::map<std::string, codegen::defined_at> defined{};
    bool failed{};
};

struct compile {
    static constexpr std::string_view name = "rust.compile";
    static constexpr std::uint32_t revision = 1;
    using subject_type = rustc::crate;
    using value_type = compiled;
    using diagnostic_type = semantics::diagnostic;
    using result = engine::outcome<compiled, diagnostic_type>;

    static auto project(const result& facts, const engine::projection& view) -> content::hash {
        if (const auto found = codegen::project_compiled(facts, view))
            return *found;
        throw std::invalid_argument("expected a known rust compiler projection");
    }

    template <class context_type> static auto input(context_type& context, const rustc::crate& unit) -> coroutine::task<content::hash> {
        co_return co_await rustc::frontend::input(context, unit);
    }

    template <class context_type> static auto run(context_type& context, rustc::crate unit) -> coroutine::task<result> {
        unit.emit = true;
        const auto checked = co_await context.template read<rustc::frontend>(unit);
        std::vector<std::string> paths{unit.path};
        if (checked->value)
            for (const auto& item : checked->value->definitions)
                paths.push_back(item.path);
        for (const auto& issue : checked->diagnostics)
            if (!issue.path.empty())
                paths.push_back(issue.path);
        const auto found = co_await codegen::regions(context, std::move(paths));
        cas::blob bitcode;
        std::map<std::string, pipeline::entity> owner;
        if (checked->value) {
            bitcode = co_await context.store().get(context.scheduler(), checked->value->bitcode);
            if (!bitcode)
                throw std::runtime_error("expected rust bitcode in the content store");
            owner = codegen::owners(found, checked->value->definitions);
        }
        auto split = co_await codegen::attribute(context, unit.path, found, owner, std::move(bitcode), checked->diagnostics);
        co_return {.value = compiled{std::move(split.members), std::move(split.defined), !checked->value}, .diagnostics = checked->diagnostics};
    }
};

struct domain {
    using contracts = rustc::source_domain;
    static constexpr std::string_view frontend_name = "rust.frontend", assembly_name = "rust.assembly", configuration = toolchain::rust_target;
    using diagnostic = semantics::diagnostic;
    using host = compile;
    using target = codegen::llvm_domain;
    using verdict = codegen::image;

    static auto spec(pipeline::build_mode) -> std::string_view { return codegen::llvm_domain::spec; }

    static auto locate(const pipeline::entry& from, const pipeline::entity& at) -> pipeline::site { return {at, from.scope, from.tasks}; }

    template <class context_type>
    static auto host_of(context_type& context, const pipeline::site& of) -> coroutine::task<engine::outcome<rustc::crate, diagnostic>> {
        if (of.tasks.empty())
            co_return {.value = rustc::crate{.path = of.scope, .emit = true}};
        const auto resolved = co_await context.template read<rust::resolve>(::rust::target{of.tasks, true});
        if (!resolved->value)
            co_return {.diagnostics = resolved->diagnostics};
        co_return {.value = *resolved->value};
    }

    template <class context_type> static auto roots(context_type& context, const pipeline::entry& from) -> coroutine::task<std::vector<pipeline::entity>> {
        auto unit = co_await host_of(context, locate(from, {from.path, {}}));
        if (!unit.value)
            co_return std::vector<pipeline::entity>{{from.path, {}}};
        const auto compiled = co_await context.template read<compile>(std::move(*unit.value), engine::part::facet{"roots"});
        if (!compiled->value || compiled->value->members.empty())
            co_return std::vector<pipeline::entity>{{from.path, {}}};
        co_return compiled->value->members | std::views::transform(&codegen::member::at) | std::ranges::to<std::vector>();
    }

    template <class context_type>
    static auto resolve(context_type& context, const pipeline::entry& from, const pipeline::entity& owner, const std::string& external)
        -> coroutine::task<std::optional<pipeline::entity>> {
        auto unit = co_await host_of(context, locate(from, owner));
        if (!unit.value)
            co_return std::nullopt;
        const auto found = co_await context.template read<compile>(std::move(*unit.value), engine::part::facet{"defines", external});
        if (!found->value)
            co_return std::nullopt;
        const auto at = found->value->defined.find(external);
        if (at == found->value->defined.end() || at->second.shared)
            co_return std::nullopt;
        co_return at->second.at;
    }

    template <class context_type>
    static auto link(context_type& context, std::vector<pipeline::backend_unit> units, const pipeline::entry& from)
        -> coroutine::task<engine::outcome<codegen::image, diagnostic>> {
        if (from.mode == pipeline::build_mode::executable)
            co_return {.diagnostics = {{.path = from.path, .severity = semantics::level::error, .message = "rust executable linking is unavailable"}}};
        co_return co_await codegen::link_units<codegen::link>(context, units, from);
    }
};

using actions = engine::actions<resolve, compile, pipeline::contract<domain>, pipeline::assembly<domain>>;

struct source_analyzer {
    using frontend = rustc::frontend;
    using contract_domain = domain;

    static auto accepts(const inspection::request& query) -> bool { return frontend::accepts(query.language, query.path); }

    static auto accepts_path(std::string_view path) -> bool { return syntax::language_of(path) == frontend::language; }

    static auto selects(const semantics::selection& query) -> bool { return accepts_path(query.path); }

    static auto validate_task(syntax::language_id language, const pipeline::task& task) -> std::optional<std::string> {
        if (language != frontend::language)
            return std::nullopt;
        if (task.defines || task.includes)
            return "expected defines and includes only for C++ tasks";
        if (task.id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != task.id.npos)
            return "expected a crate name as task ID";
        return std::string{};
    }

    template <class context_type> static auto select(context_type& context, const semantics::selection& query) -> coroutine::task<semantics::resolution> {
        co_return co_await context.template select<frontend>(rustc::crate{.path = query.path, .emit = query.emit}, query);
    }

    template <class session_type> static auto inspect(const session_type& at, inspection::request& query) -> coroutine::task<bool> {
        if (!accepts(query))
            co_return false;
        at.projected();
        if (query.link) {
            at.unavailable(query.path, "rust executable linking is unavailable");
            co_return true;
        }
        if (query.object)
            co_await at.template produce<domain>(pipeline::entry{query.path, {}, pipeline::build_mode::object, query.path, {}, query.tasks}, frontend::label);
        else if (!query.tasks.empty()) {
            const auto resolved = co_await at.template demand<resolve>({query.tasks, false});
            at.append(query.path, frontend::label, resolved->diagnostics);
            if (resolved->value)
                co_await at.template diagnose<frontend>(*resolved->value, query.path, frontend::label);
        } else if (!query.selecting())
            co_await languages::inspect_check<frontend>(at, query);
        if (!query.selecting())
            co_return true;
        auto chosen = query.selected();
        const bool instance = chosen.name.contains("::<") && chosen.name.ends_with('>'), rooted = chosen.name.starts_with("::");
        if (instance || rooted)
            at.present(co_await at.template demand<rustc::symbol_query>({std::move(chosen.path), std::move(chosen.name), instance}), query.path,
                       frontend::label, true);
        else
            co_await at.select(std::move(chosen), query.path, frontend::label, !query.producing());
        co_return true;
    }
};
}
