export module translation;
import std;
import fields;
import json;
import inspection;
import utility;
import content;
import coroutine;
import async;
import native;
import toolchain;
import syntax;
export import codegen;
import projectmodel;
export import compiler;

namespace translation {
[[noreturn]] void absent_syntax_tree() { throw std::runtime_error("expected a clang syntax tree in the content store"); }
}

export namespace translation {
struct cpp;
struct module_declaration {
    static constexpr std::string_view name = "cpp.module_declaration";
    static constexpr std::uint32_t revision = 1;
    using subject_type = std::string;
    using value_type = std::string;
    using diagnostic_type = diagnostic;

    template <class context_type> static auto input(context_type& context, const std::string& path) -> coroutine::task<content::hash> {
        co_return co_await context.template read<workspaces::edit::modules, true>(path, engine::part::facet{"provides"});
    }

    template <class context_type> static auto run(context_type& context, const std::string& path) -> coroutine::task<engine::outcome<value_type, diagnostic>> {
        const auto links = co_await context.template read<workspaces::edit::modules>(path, engine::part::facet{"provides"});
        if (!links->value)
            throw std::runtime_error(std::format("expected the module links of {}: {}", path, links->diagnostics.front()));
        co_return {.value = links->value->provides};
    }
};

struct module_index {
    static constexpr std::string_view extensions = ".cppm,.ixx,.mpp";
    static constexpr std::string_view name = "cpp.modules";
    static constexpr std::uint32_t revision = 1;
    using subject_type = std::string;
    using value_type = std::map<std::string, std::string>;
    using diagnostic_type = diagnostic;

    template <class context_type> static auto input(context_type& context, const std::string& filter) -> coroutine::task<content::hash> {
        co_return co_await context.read(engine::input::layout{filter});
    }

    template <class context_type>
    static auto run(context_type& context, const std::string& filter) -> coroutine::task<engine::outcome<value_type, diagnostic>> {
        const auto tree = co_await io::blocking(context.scheduler(), context.pool(), [&] { return context.world().layout({filter}); });
        const auto providers = co_await context.template read_all<module_declaration>(tree->paths);
        value_type found;
        for (const auto& [path, provider] : std::views::zip(tree->paths, providers)) {
            const auto& module = *provider->value;
            if (module.empty())
                continue;
            if (auto [at, unique] = found.try_emplace(module, path); !unique)
                at->second.clear();
        }
        co_return {.value = std::move(found)};
    }
    static auto project(const value_type& entries, const engine::projection& view) -> content::hash {
        const auto at = entries.find(std::get<engine::part::facet>(view).argument);
        return at == entries.end() ? content::hash{} : content::hash_of(at->second);
    }
};

template <class context_type, class session_type>
auto load_interfaces(context_type& context, session_type& job, const std::map<std::string, content::hash>& interfaces) -> coroutine::task<> {
    for (const auto& digest : interfaces | std::views::values) {
        auto bytes = co_await context.store().get(context.scheduler(), digest);
        if (!bytes)
            throw std::runtime_error(std::format("expected interface {} in the content store", digest.str()));
        job.modules.emplace("/__modules__/" + digest.str() + ".pcm", std::move(bytes));
    }
}

struct preamble_key {
    std::string path;
    std::vector<std::string> command;
    std::vector<std::string> includes;
};

struct directives : workspaces::edit::stage {
    static constexpr std::string_view name = "cpp.directives";
    struct value_type {
        std::vector<std::string> includes{};
        std::uint32_t bytes{};
    };
    static auto identity(const engine::outcome<value_type, diagnostic_type>& result) -> content::hash { return content::refer(result).blob(); }
    static auto is_header(std::string_view path) -> bool {
        return path.ends_with(".h") || path.ends_with(".hpp") || path.ends_with(".hh") || path.ends_with(".hxx") || path.ends_with(".inl");
    }
    static auto scan(std::string_view text) -> value_type {
        value_type result;
        std::size_t pos = 0;
        const auto skip_spaces = [&](std::size_t at) {
            while (at < text.size() && (text[at] == ' ' || text[at] == '\t'))
                ++at;
            return at;
        };
        while (pos < text.size()) {
            const auto line_end = text.find('\n', pos);
            const auto end = line_end == text.npos ? text.size() : line_end;
            auto cur = skip_spaces(pos);
            if (cur == end || (cur + 1 == end && text[cur] == '\r')) {
                if (line_end == text.npos)
                    break;
                pos = line_end + 1;
                continue;
            }
            if (text.substr(cur, end - cur).starts_with("//")) {
                if (line_end == text.npos)
                    break;
                pos = line_end + 1;
                continue;
            }
            if (text.substr(cur).starts_with("/*")) {
                const auto close = text.find("*/", cur + 2);
                if (close == text.npos)
                    break;
                const auto after_line = text.find('\n', close + 2);
                if (after_line == text.npos)
                    break;
                auto tail = skip_spaces(close + 2);
                if (tail < after_line && text[tail] == '\r')
                    ++tail;
                if (tail != after_line)
                    break;
                pos = after_line + 1;
                continue;
            }
            if (text[cur] != '#' || line_end == text.npos)
                break;
            cur = skip_spaces(cur + 1);
            if (!text.substr(cur, end - cur).starts_with("include"))
                break;
            cur += 7;
            if (cur >= end || (text[cur] != ' ' && text[cur] != '\t' && text[cur] != '<' && text[cur] != '"'))
                break;
            cur = skip_spaces(cur);
            if (cur >= end || (text[cur] != '<' && text[cur] != '"'))
                break;
            const char closing = text[cur] == '<' ? '>' : '"';
            const auto close = text.find(closing, cur + 1);
            if (close == text.npos || close >= end)
                break;
            auto tail = skip_spaces(close + 1);
            if (tail < end && text[tail] == '\r')
                ++tail;
            if (tail != end)
                break;
            result.includes.emplace_back(text.substr(cur, close - cur + 1));
            pos = line_end + 1;
            result.bytes = static_cast<std::uint32_t>(pos);
        }
        return result;
    }

    template <class context_type>
    static auto run(context_type& context, const std::string& path) -> coroutine::task<engine::outcome<value_type, diagnostic_type>> {
        const auto source = co_await context.template read<workspaces::edit::complete>(path);
        if (!source->value)
            co_return {.diagnostics = source->diagnostics};
        auto prefix = co_await io::blocking(context.scheduler(), context.pool(), [&] { return scan((*source->value)->document->text()); });
        co_return {.value = std::move(prefix)};
    }
};

struct preamble {
    static constexpr std::string_view name = "clang.preamble";
    static constexpr std::uint32_t revision = 1;
    using subject_type = preamble_key;
    struct value_type {
        content::hash image{};
        std::vector<occurrence> symbols{};
    };
    using diagnostic_type = diagnostic;

    template <class context_type> static auto input(context_type&, const preamble_key&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }

    template <class context_type> static auto run(context_type& context, const preamble_key& key) -> coroutine::task<engine::outcome<value_type, diagnostic>> {
        auto job = compiler::start(context.world(), unit{.path = key.path, .command = key.command, .snapshot = true});
        co_await io::blocking(context.scheduler(), context.pool(), [&] {
            for (const auto& operand : key.includes)
                job.prefix += "#include " + operand + "\n";
            context.world().compilation.start();
            [[maybe_unused]] auto work = context.native_work();
            job.run();
        });
        co_await workspaces::adopt_inputs(context, std::move(job.reads));
        if (!job.references.empty())
            co_await pipeline::bind<cpp>(context, job.references);
        if (!job.result.value)
            co_return {.diagnostics = std::move(job.result.diagnostics)};
        const auto image = co_await context.publish(std::move(job.snapshot));
        co_return {.value = value_type{image, std::move(job.result.value->symbols)}, .diagnostics = std::move(job.result.diagnostics)};
    }
};

struct compiled {
    meta::skip<semantics::index_cache> index{};
    std::vector<codegen::member> members{};
    std::map<std::string, codegen::defined_at> defined{};
    content::hash prefix{};
    meta::skip<std::shared_ptr<const engine::outcome_of<preamble>>> inherited{};
    std::vector<occurrence> local{};
    auto symbols() const -> std::ranges::view auto {
        using entries = std::span<const occurrence>;
        const auto& header = inherited.get();
        return std::array<entries, 2>{header ? entries{header->value->symbols} : entries{}, entries{local}} | std::views::join;
    }
    std::vector<std::string> options{};
    std::map<std::string, content::hash> interfaces{};
    content::hash snapshot{};
    std::vector<std::string> modules{};
    bool failed{};
};

struct compile {
    static auto restore(compiled& value, const auto& resolve) -> coroutine::task<bool> {
        if (!value.prefix.empty()) {
            auto header = co_await resolve.template operator()<preamble>(value.prefix);
            if (!header || !header->value)
                co_return false;
            value.inherited.get() = std::move(header.outcome);
        }
        co_return true;
    }

    static constexpr auto language = syntax::language_id::cpp;
    static auto matches(std::string_view qualified, std::string_view name) -> bool {
        return qualified == name || (qualified.ends_with(name) && qualified.substr(0, qualified.size() - name.size()).ends_with("::"));
    }
    static constexpr std::string_view name = toolchain::frontend;
    static constexpr std::uint32_t revision = 2;
    using subject_type = unit;
    using value_type = compiled;
    using diagnostic_type = diagnostic;
    using selection_type = semantics::selection;
    using result = engine::outcome<compiled, diagnostic>;

    template <class context_type> static auto input(context_type& context, const unit& of) -> coroutine::task<content::hash> {
        if (of.interface_only) {
            const workspaces::source source{of.path};
            const auto declarations = co_await context.template read<workspaces::slices>(source, engine::part::facet{"catalog"});
            if (!declarations->value)
                throw std::runtime_error(std::format("expected a C++ module declaration in {}", of.path));
            std::vector<std::pair<std::string, content::hash>> contracts;
            for (const auto& item : declarations->value->symbols)
                contracts.emplace_back(item.id, context.template project<workspaces::slices>(source, declarations, engine::part::contract{item.id}));
            co_return content::refer(contracts).blob();
        }
        co_return co_await workspaces::compiler_input(context, of.path);
    }

    static auto select(const result& facts, const selection_type& query) -> semantics::resolution {
        if (facts.value && facts.value->failed)
            return {.diagnostics = facts.diagnostics};
        return semantics::select<compile>(facts, query);
    }

    static auto project(const result& facts, const engine::projection& view) -> content::hash {
        if (const auto found = codegen::project_compiled(facts, view))
            return *found;
        const auto& value = *facts.value;
        if (engine::facet(view, "interfaces"))
            return value.failed ? content::refer(facts.diagnostics).blob() : content::refer(value.interfaces).blob();
        if (engine::facet(view, "snapshot"))
            return content::refer(std::tie(value.snapshot, value.options, value.interfaces, value.failed, facts.diagnostics)).blob();
        throw std::invalid_argument("expected a known compiler projection");
    }

    template <class context_type> static auto run(context_type& context, const unit& of) -> coroutine::task<result> {
        auto configured = of;
        if (configured.command.empty())
            configured.command = {toolchain::driver, "-std=c++23", "-I.", "-Iinclude"};
        auto job = compiler::start(context.world(), std::move(configured));
        const auto dependencies = co_await context.template read<workspaces::edit::modules>(of.path);
        if (!dependencies->value)
            throw std::runtime_error(std::format("expected the module dependencies of {}: {}", of.path, dependencies->diagnostics.front()));
        const auto& links = *dependencies->value;
        if (of.snapshot && !links.provides.empty())
            co_return {.diagnostics = {{.path = of.path, .severity = semantics::level::error, .message = "module interfaces require a module-aware lookup"}}};
        job.provides = links.provides;
        std::set<std::string> modules;
        for (const auto& name : links.imports) {
            const auto index = co_await context.template read<module_index>(std::string{module_index::extensions}, engine::part::facet{"module", name});
            const auto at = index->value->find(name);
            if (at == index->value->end())
                continue;
            if (at->second.empty())
                co_return {.diagnostics = {diagnostic{.path = of.path, .severity = semantics::level::error, .message = "multiple interfaces for " + name}}};
            const auto imported = co_await context.template read<compile>(
                unit{.path = at->second, .command = of.command, .index_symbols = false, .interface_only = true}, engine::part::facet{"interfaces"});
            if (!imported->value || imported->value->failed)
                co_return {.diagnostics = imported->diagnostics};
            job.facts.interfaces.insert_range(imported->value->interfaces);
            modules.insert(at->second);
            modules.insert_range(imported->value->modules);
        }
        engine::evaluated<preamble> prefix;
        if (!of.snapshot && links.provides.empty() && links.imports.empty() && !directives::is_header(of.path)) {
            const auto prefix_inputs = co_await context.template read<directives>(of.path);
            if (!prefix_inputs->value)
                throw std::runtime_error(std::format("expected the preprocessor directives of {}: {}", of.path, prefix_inputs->diagnostics.front()));
            const auto& [includes, preamble_bytes] = *prefix_inputs->value;
            if (!includes.empty()) {
                job.preamble_bytes = preamble_bytes;
                auto header = co_await context.template read<preamble>(preamble_key{of.path, job.of.command, includes});
                if (!header->value)
                    co_return {.diagnostics = header->diagnostics};
                const auto image = co_await context.store().get(context.scheduler(), header->value->image);
                if (!image)
                    throw std::runtime_error("expected a clang preamble in the content store");
                job.modules.emplace("/__modules__/prefix.pch", image);
                job.result.diagnostics = header->diagnostics;
                if (of.index_symbols)
                    prefix = std::move(header);
            }
        }
        co_await load_interfaces(context, job, job.facts.interfaces);
        co_await io::blocking(context.scheduler(), context.pool(), [&] {
            context.world().compilation.start();
            [[maybe_unused]] auto work = context.native_work();
            job.run();
        });
        co_await workspaces::adopt_inputs(context, std::move(job.reads));
        if (!job.references.empty())
            co_await pipeline::bind<cpp>(context, job.references);
        const bool failed = !job.result.value;
        if (failed && of.interface_only)
            co_await workspaces::compiler_input(context, of.path);
        auto facts = failed ? std::move(job.facts) : std::move(*job.result.value);
        result out{.diagnostics = std::move(job.result.diagnostics)};
        compiled value{.prefix = prefix.digest.blob(),
                       .inherited = std::move(prefix.outcome),
                       .local = std::move(facts.symbols),
                       .options = std::move(facts.options),
                       .interfaces = std::move(facts.interfaces),
                       .modules = modules | std::ranges::to<std::vector>(),
                       .failed = failed};
        if (job.bmi && !failed)
            value.interfaces.emplace(links.provides, co_await context.publish(std::move(job.bmi)));
        if (job.snapshot && !failed)
            value.snapshot = co_await context.publish(std::move(job.snapshot));
        if (of.emit) {
            std::vector<std::string> paths{of.path};
            for (const auto& definition : facts.definitions)
                if (!definition.path.empty())
                    paths.push_back(definition.path);
            auto found = co_await codegen::regions(context, std::move(paths));
            for (auto& region : found)
                if (region.at.module != of.path)
                    region.at.unit = of.path;
            auto split = co_await codegen::attribute(context, of.path, found, codegen::owners(found, facts.definitions), {}, out.diagnostics,
                                                     failed ? std::nullopt : std::move(job.ir));
            value.members = std::move(split.members);
            value.defined = std::move(split.defined);
        }
        out.value = std::move(value);
        co_return out;
    }
};

struct qualified_name {
    std::string path, name;
};

struct template_id {
    qualified_name declaration;
    std::string arguments;
};

template <class context_type> auto query_ast(context_type& context, const qualified_name& target) -> coroutine::task<semantics::selected> {
    const auto input =
        co_await context.template read<compile>(unit{.path = target.path, .snapshot = true, .index_symbols = false}, engine::part::facet{"snapshot"});
    semantics::selected result{.diagnostics = input->diagnostics};
    if (!input->value || input->value->failed)
        co_return result;
    const auto image = co_await context.store().get(context.scheduler(), input->value->snapshot);
    if (!image)
        absent_syntax_tree();
    auto job = compiler::start(context.world(), unit{.path = target.path, .command = input->value->options});
    co_await load_interfaces(context, job, input->value->interfaces);
    co_await io::blocking(context.scheduler(), context.pool(), [&] { job.lookup(*image, target.name); });
    co_await workspaces::adopt_inputs(context, std::move(job.reads));
    result.diagnostics.append_range(job.result.diagnostics | std::views::as_rvalue);
    if (std::ranges::none_of(result.diagnostics, [](const diagnostic& issue) { return issue.severity == semantics::level::error; })) {
        auto positions = semantics::declaration_offsets(job.facts.symbols);
        co_await pipeline::bind<cpp>(context, positions);
        result.value = std::move(job.facts.symbols);
    }
    co_return result;
}

struct name_lookup {
    static constexpr std::string_view name = "clang.lookup";
    static constexpr std::uint32_t revision = 1;
    using subject_type = qualified_name;
    using value_type = std::vector<occurrence>;
    using diagnostic_type = diagnostic;

    template <class context_type> static auto input(context_type&, const subject_type&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }

    template <class context_type> static auto run(context_type& context, const subject_type& target) -> coroutine::task<semantics::selected> {
        co_return co_await query_ast(context, target);
    }
};

struct constraints {
    static constexpr std::string_view name = "clang.constraints";
    static constexpr std::uint32_t revision = 1;
    using subject_type = template_id;
    using diagnostic_type = diagnostic;
    using session = decltype(compiler::start(std::declval<const workspaces::world&>(), unit{}));
    struct continuation {
        cas::blob image;
        session job;
    };
    using value_type = std::shared_ptr<continuation>;
    static auto place(const engine::projections& traversal) -> const engine::projections& { return traversal; }
    template <class context_type>
    static auto run(context_type& context, const subject_type& target) -> coroutine::task<engine::outcome<value_type, diagnostic>> {
        const auto& declaration = target.declaration;
        const auto input =
            co_await context.template read<compile>(unit{.path = declaration.path, .snapshot = true, .index_symbols = false}, engine::part::facet{"snapshot"});
        engine::outcome<value_type, diagnostic> result{.diagnostics = input->diagnostics};
        if (!input->value || input->value->failed)
            co_return result;
        auto image = co_await context.store().get(context.scheduler(), input->value->snapshot);
        if (!image)
            absent_syntax_tree();
        auto state = std::make_shared<continuation>(std::move(image),
                                                    compiler::start(context.world(), unit{.path = declaration.path, .command = input->value->options}));
        auto& job = state->job;
        co_await load_interfaces(context, job, input->value->interfaces);
        co_await io::blocking(context.scheduler(), context.pool(), [&] {
            [[maybe_unused]] auto work = context.native_work();
            job.constrain(*state->image, declaration.name, target.arguments);
        });
        co_await workspaces::adopt_inputs(context, std::exchange(job.reads, {}));
        result.diagnostics.append_range(std::exchange(job.result.diagnostics, {}) | std::views::as_rvalue);
        if (job.definition && std::ranges::none_of(result.diagnostics, [](const diagnostic& d) { return d.severity == semantics::level::error; })) {
            auto positions = semantics::declaration_offsets(job.facts.symbols);
            co_await pipeline::bind<cpp>(context, positions);
            result.value = std::move(state);
        }
        co_return result;
    }
};

struct instantiate {
    static constexpr std::string_view name = "clang.instantiate";
    static constexpr std::uint32_t revision = 1;
    using subject_type = template_id;
    using value_type = std::vector<occurrence>;
    using diagnostic_type = diagnostic;

    template <class context_type> static auto input(context_type&, const subject_type&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }

    template <class context_type> static auto run(context_type& context, const subject_type& target) -> coroutine::task<semantics::selected> {
        const auto checked = co_await context.template stage<constraints>(target);
        semantics::selected result{.diagnostics = checked->diagnostics};
        if (!checked->value)
            co_return result;
        auto& job = (*checked->value)->job;
        co_await io::blocking(context.scheduler(), context.pool(), [&] {
            [[maybe_unused]] auto work = context.native_work();
            job.instantiate();
        });
        co_await workspaces::adopt_inputs(context, std::move(job.reads));
        result.diagnostics.append_range(job.result.diagnostics | std::views::as_rvalue);
        if (std::ranges::none_of(result.diagnostics, [](const diagnostic& d) { return d.severity == semantics::level::error; }))
            result.value = std::move(job.facts.symbols);
        co_return result;
    }
};

struct cpp {
    static constexpr std::string_view contract_name = "cpp.contract", frontend_name = "cpp.frontend", assembly_name = "cpp.assembly",
                                      configuration = toolchain::frontend;
    using diagnostic = translation::diagnostic;
    using host = compile;
    using target = codegen::llvm_domain;
    using verdict = codegen::image;

    static auto spec(pipeline::build_mode) -> std::string_view { return codegen::llvm_domain::spec; }

    static auto locate(const pipeline::entry& from, const pipeline::entity& at) -> pipeline::site {
        pipeline::site result{at, from.scope};
        if (const auto it = std::ranges::find(from.tasks, at.unit.empty() ? at.module : at.unit, &pipeline::task::path); it != from.tasks.end())
            result.tasks.push_back({.id = {}, .path = it->path, .defines = it->defines, .includes = it->includes});
        return result;
    }

    static auto configure(const pipeline::task& task) -> unit {
        unit found{.path = task.path};
        found.command = {toolchain::driver, "-std=c++23"};
        if (task.defines)
            for (const auto& value : *task.defines)
                found.command.push_back("-D" + value);
        if (task.includes)
            for (const auto& dir : *task.includes)
                found.command.push_back("-I" + dir);
        return found;
    }

    template <class context_type> static auto host_of(context_type&, const pipeline::site& of) -> coroutine::task<engine::outcome<unit, diagnostic>> {
        unit found = of.tasks.empty() ? unit{.path = of.at.unit.empty() ? of.at.module : of.at.unit} : configure(of.tasks.front());
        found.emit = true;
        co_return {.value = std::move(found)};
    }

    template <class context_type> static auto roots(context_type& context, const pipeline::entry& from) -> coroutine::task<std::vector<pipeline::entity>> {
        auto paths = from.sources.empty() ? std::vector<std::string>{from.path} : from.sources;
        std::vector<unit> units;
        for (const auto& path : paths) {
            auto host = co_await host_of(context, locate(from, {path, {}}));
            if (!host.value)
                co_return std::vector<pipeline::entity>{{path, {}}};
            units.push_back(std::move(*host.value));
        }
        const auto compiled = co_await context.template read_all<compile>(std::move(units), engine::part::facet{"roots"});
        std::vector<pipeline::entity> out;
        for (const auto& [path, result] : std::views::zip(paths, compiled))
            if (result->value && !result->value->members.empty())
                out.append_range(result->value->members | std::views::transform(&codegen::member::at));
            else
                out.push_back({path, {}});
        co_return out;
    }

    template <class context_type>
    static auto defined(context_type& context, const pipeline::site& of, const std::string& external) -> coroutine::task<std::optional<codegen::defined_at>> {
        auto compiled = co_await host_of(context, of);
        if (!compiled.value)
            co_return std::nullopt;
        const auto found = co_await context.template read<compile>(std::move(*compiled.value), engine::part::facet{"defines", external});
        if (!found->value)
            co_return std::nullopt;
        const auto at = found->value->defined.find(external);
        if (at == found->value->defined.end())
            co_return std::nullopt;
        co_return at->second;
    }

    template <class context_type>
    static auto resolve(context_type& context, const pipeline::entry& from, const pipeline::entity& owner, const std::string& external)
        -> coroutine::task<std::optional<pipeline::entity>> {
        if (const auto own = co_await defined(context, locate(from, owner), external))
            co_return own->shared ? std::nullopt : std::optional{own->at};
        if (from.mode != pipeline::build_mode::executable)
            co_return std::nullopt;
        auto compiled = co_await host_of(context, locate(from, owner));
        if (!compiled.value)
            co_return std::nullopt;
        const auto modules = co_await context.template read<compile>(std::move(*compiled.value), engine::part::facet{"interfaces"});
        if (!modules->value)
            co_return std::nullopt;
        for (const auto& path : modules->value->modules)
            if (const auto found = co_await defined(context, locate(from, {path, {}}), external))
                co_return found->at;
        co_return std::nullopt;
    }

    template <class context_type>
    static auto link(context_type& context, std::vector<pipeline::backend_unit> units, const pipeline::entry& from)
        -> coroutine::task<engine::outcome<codegen::image, diagnostic>> {
        co_return co_await codegen::link_units<codegen::link>(context, units, from);
    }
};

using actions = engine::actions<module_declaration, module_index, directives, preamble, compile, name_lookup, constraints, instantiate, pipeline::contract<cpp>,
                                pipeline::assembly<cpp>>;

struct analyzer {
    static constexpr std::string_view label = "clang";
    using contract_domain = cpp;

    static auto accepts(const inspection::request& query) -> bool { return query.language == compile::language; }

    static auto accepts_path(std::string_view path) -> bool { return syntax::language_of(path) == compile::language; }

    static auto selects(const semantics::selection& query) -> bool { return accepts_path(query.path); }

    static auto validate_task(syntax::language_id language, const pipeline::task& task) -> std::optional<std::string> {
        if (language != compile::language)
            return std::nullopt;
        if (task.features)
            return "expected features only for rust tasks";
        return std::string{};
    }

    template <class context_type> static auto select(context_type& context, const semantics::selection& query) -> coroutine::task<semantics::resolution> {
        co_return co_await context.template select<compile>(unit{.path = query.path, .emit = query.emit}, query);
    }

    template <class session_type> static auto inspect(const session_type& at, inspection::request& query) -> coroutine::task<bool> {
        if (!accepts(query))
            co_return false;
        at.projected();
        auto chosen = query.selected();
        const bool producing = query.producing();
        if (query.link) {
            auto sources = std::move(*query.link);
            auto path = sources.front();
            co_await at.template produce<cpp>(pipeline::entry{std::move(path), {}, pipeline::build_mode::executable, {}, std::move(sources), query.tasks},
                                              label);
        } else if (query.object) {
            auto sources = query.tasks | std::views::transform(&pipeline::task::path) | std::ranges::to<std::vector>();
            co_await at.template produce<cpp>(pipeline::entry{query.path, {}, pipeline::build_mode::object, {}, std::move(sources), query.tasks}, label);
        }
        if (!query.selecting()) {
            if (!producing) {
                if (query.tasks.empty())
                    co_await at.template diagnose<compile>(unit{.path = query.path}, query.path, label);
                for (const auto& task : query.tasks)
                    co_await at.template diagnose<compile>(cpp::configure(task), task.path, label);
            }
            co_return true;
        }
        const std::string_view name = chosen.name;
        const auto open = name.find('<');
        if (open != name.npos && name.ends_with('>') && !name.substr(0, open).ends_with("operator")) {
            template_id instance{{query.path, std::string{name.substr(0, open)}}, std::string{name.substr(open + 1, name.size() - open - 2)}};
            at.present(co_await at.template demand<instantiate>(std::move(instance)), query.path, label, true);
        } else if (name.contains("::"))
            at.present(co_await at.template demand<name_lookup>(qualified_name{query.path, chosen.name}), query.path, label, true);
        else
            co_await at.select(std::move(chosen), query.path, label, !producing);
        co_return true;
    }
};
}
