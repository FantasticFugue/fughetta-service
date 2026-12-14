export module lean;
import std;
import fields;
import inspection;
import utility;
import async;
import content;
import coroutine;
import durability;
import engine;
import json;
import languages;
import native;
import semantics;
import sources;
import syntax;
import toolchain;
import codegen;

namespace lean {
[[noreturn]] void absent_source(std::string_view path) { throw std::invalid_argument(std::format("expected a lean source file at {}", path)); }

using diagnostic = semantics::diagnostic;
template <class value> using result = engine::outcome<value, diagnostic>;
using artifacts = std::map<std::string, content::hash>;

struct product {
    std::string suffix;
    std::size_t size{};
};

struct header {
    std::string messages;
    std::vector<product> products;
    std::uint64_t reused{};
};

struct position {
    std::size_t line{}, column{};
};
struct message {
    position pos;
    std::optional<position> end_pos;
    semantics::level severity;
    std::string data;
};

auto diagnostics(std::string_view path, std::string_view source, std::string_view text) -> std::vector<diagnostic> {
    std::vector<diagnostic> issues;
    std::vector<std::size_t> starts{0};
    const auto offset = [&](position at) {
        while (starts.size() < at.line) {
            const auto next = syntax::next_line(source, starts.back());
            if (!next)
                return source.size();
            starts.push_back(*next);
        }
        auto byte = starts[at.line ? at.line - 1 : 0];
        while (at.column && byte < source.size() && source[byte] != '\n') {
            ++byte;
            while (byte < source.size() && (static_cast<std::uint8_t>(source[byte]) & 0xc0) == 0x80)
                ++byte;
            --at.column;
        }
        return byte;
    };
    for (auto line : std::views::split(text, '\n')) {
        if (line.empty())
            continue;
        auto parsed = json::read<message, json::camel_case>(std::string_view{line});
        if (!parsed) {
            issues.push_back({.path = std::string{path}, .severity = semantics::level::error, .message = std::string{line.begin(), line.end()}});
            continue;
        }
        const auto first = offset(parsed->pos);
        const auto last = offset(parsed->end_pos.value_or(position{parsed->pos.line, parsed->pos.column + 1}));
        issues.push_back({.path = std::string{path},
                          .line = parsed->pos.line,
                          .column = parsed->pos.column + 1,
                          .offset = first,
                          .end = last,
                          .severity = parsed->severity,
                          .message = std::move(parsed->data)});
    }

    return issues;
}

struct driver {
    using job_type = languages::invocation<workspaces::projection>;
};

auto root() -> std::filesystem::path { return std::filesystem::path{toolchain::lean}.parent_path().parent_path(); }

void prepare(driver::job_type& job) {
    const auto library = root() / "lib/lean";
    job.isolate("/runtime:/lean/lib/lean");
    job.depend(toolchain::sandbox);
    job.depend(toolchain::lean_executable);
    job.mount(toolchain::lean_executable, "/lean/bin/driver");
    job.mount(library, "/lean/lib/lean");
    for (const auto name : toolchain::lean_runtime) {
        if (name.empty())
            continue;
        const std::filesystem::path file{name};
        job.depend(file);
        if (file.parent_path() != library)
            job.library(file);
    }
}

void launch(driver::job_type& job, const std::string& path, std::string mode) {
    auto& args = job.command.argv;
    args.insert(args.end(), {"--dev-bind",
                             "/dev/urandom",
                             "/dev/urandom",
                             "--proc",
                             "/proc",
                             "--setenv",
                             "LEAN_SYSROOT",
                             "/lean",
                             "--setenv",
                             "LEAN_NUM_THREADS",
                             std::to_string(std::max(1u, static_cast<unsigned>(std::sqrt(std::thread::hardware_concurrency())))),
                             "--setenv",
                             "LEAN_PATH",
                             "/project:/lean/lib/lean",
                             "--remount-ro",
                             "/",
                             "--",
                             "/lean/bin/driver",
                             std::move(mode),
                             "/project/" + path});
}

struct worker {
    std::filesystem::path root, source;
    artifacts modules;
    std::vector<engine::read> runtime;
    native::scheduler scheduler;
    std::optional<native::process> child;

    ~worker() {
        std::error_code ignored;
        std::filesystem::remove(source, ignored);
    }

    void update(std::string_view text) const {
        std::ofstream file;
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.open(source, std::ios::binary | std::ios::trunc);
        file << text;
        file.close();
    }

    auto exchange(std::string_view request) -> coroutine::task<std::pair<header, std::string>> {
        while (!request.empty()) {
            const auto sent = co_await child->write_some(std::as_bytes(std::span{request}));
            if (!sent)
                throw std::runtime_error("expected the lean driver to read its input");
            request.remove_prefix(sent);
        }
        std::array<std::byte, 16384> buffer;
        std::string bytes;
        std::optional<header> response;
        std::size_t payload_size{};
        do {
            const auto size = co_await child->read_some(buffer);
            if (!size)
                throw std::runtime_error(std::format("expected lean driver output: exit status {}", co_await io::async_wait(*child)));
            bytes += util::text_of(std::span{buffer}.first(size));
            if (!response) {
                const auto newline = bytes.find('\n');
                if (newline == bytes.npos)
                    continue;
                auto parsed = json::read<header>(std::string_view{bytes}.substr(0, newline));
                if (!parsed)
                    throw std::runtime_error("expected valid lean compiler output");
                response.emplace(std::move(*parsed));
                bytes.erase(0, newline + 1);
                for (const auto& part : response->products)
                    payload_size += part.size;
            }
        } while (!response || bytes.size() < payload_size);
        co_return {std::move(*response), std::move(bytes)};
    }
};

class workers : public languages::idle_workers<std::shared_ptr<worker>> {

public:
    template <class context_type>
    auto acquire(context_type& context, const std::string& path, const artifacts& imports, const std::vector<engine::read>& libraries,
                 const workspaces::document& document) -> std::shared_ptr<worker> {
        const auto& files = context.store().local_files();
        driver::job_type job{
            .world = context.world(),
            .command = {.argv = {}, .cwd = files.root(), .env = std::map<std::string, std::string, std::less<>>{}, .stdio = io::process_stdio::blocking}};
        prepare(job);
        job.inputs.append_range(libraries);
        auto active = take(path, [&](const auto& entry) {
                          return entry->scheduler == context.scheduler() && entry->root == context.world().root() && entry->runtime == job.inputs &&
                                 entry->modules == imports;
                      }).value_or(nullptr);
        if (!active)
            active = std::make_shared<worker>(context.world().root(), durability::temporary_path(files.root() / "source", ".lean"), imports, job.inputs,
                                              context.scheduler(), std::nullopt);
        active->update(document.text());
        if (!active->child) {
            job.mount(active->source, "/project/" + path);
            for (const auto& [name, digest] : imports)
                job.mount(files.path(digest), "/project/" + name);
            launch(job, path, "serve");
            active->child.emplace(io::spawn_process(context.scheduler(), job.command));
        }
        return active;
    }
};
}

export namespace lean {
inline constexpr bool available = toolchain::lean_executable[0] != 0;

struct unit {
    std::string path;
    bool emit{};
    bool imported{}, public_only{};
};

struct commands : engine::parsed_source<commands> {
    template <class context_type> static auto input(context_type& context, const std::string& path) -> coroutine::task<content::hash> {
        co_await context.template read<workspaces::edit::complete>(path);
        co_return co_await engine::parsed_source<commands>::input(context, path);
    }
    static constexpr std::string_view name = "lean.commands";
    static constexpr std::uint32_t revision = 1;
    using subject_type = std::string;
    using diagnostic_type = diagnostic;
    struct value_type {
        std::string header;
        std::vector<std::string> commands, modules;
        std::optional<std::string> last_signature;
        bool exported{};
    };
    static auto project(const value_type& tree, const engine::projection& view) -> content::hash {
        if (engine::facet(view, "public")) {
            if (!tree.last_signature)
                return content::refer(tree).blob();
            auto rows = tree.commands;
            rows.back() = *tree.last_signature;
            return content::refer(std::tie(tree.header, rows)).blob();
        }
        if (engine::facet(view, "imports"))
            return content::refer(std::tie(tree.modules, tree.exported)).blob();
        throw std::invalid_argument("expected a known lean syntax projection");
    }
    struct syntax_response {
        std::optional<value_type> tree;
        std::optional<std::string> error;
    };
    languages::idle_workers<languages::driver_worker> processes;
    static auto missing(const std::string& path) -> result<value_type> {
        return {.diagnostics = {{.path = path, .severity = semantics::level::error, .message = "missing Lean source"}}};
    }
    static auto runtime(const workspaces::world& world) -> content::hash {
        driver::job_type job{.world = world, .command = {.argv = {}, .cwd = {}}};
        prepare(job);
        return content::refer(job.inputs).blob();
    }
    template <class context_type> auto parse(context_type& context, const std::string& path) -> coroutine::task<result<value_type>> {
        driver::job_type job{.world = context.world(), .command = {.argv = {}, .cwd = {}, .env = std::map<std::string, std::string, std::less<>>{}}};
        auto active = co_await io::blocking(context.scheduler(), context.pool(), [&] {
            job.source = context.world().complete(path);
            if (!job.source)
                absent_source(path);
            prepare(job);
            launch(job, path, "commands");
            return languages::acquire(context, job, processes, path);
        });
        auto parsed = co_await languages::compile<syntax_response>(context, active, job.source->document->text());
        processes.release(path, std::move(active), context.pool().available_parallelism());
        context.adopt(std::move(job.inputs));
        if (parsed.error)
            co_return {.diagnostics = {{.path = path, .severity = semantics::level::error, .message = std::move(*parsed.error)}}};
        co_return {.value = std::move(parsed.tree.value())};
    }
};

struct imports {
    static constexpr std::string_view name = "lean.imports";
    static constexpr std::uint32_t revision = 1;
    using subject_type = std::string;
    using diagnostic_type = diagnostic;
    struct value_type {
        std::string source{};
        std::optional<engine::read> library{};
    };
    template <class context_type> static auto input(context_type&, const std::string&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }
    template <class context_type> static auto run(context_type& context, std::string module) -> coroutine::task<result<value_type>> {
        std::ranges::replace(module, '.', '/');
        const std::string source{content::checked_path(module + ".lean")};
        if (!(co_await context.read(engine::input::exists{source})).empty())
            co_return {.value = value_type{.source = source}};
        const engine::world_input key = engine::input::host{(root() / "lib/lean" / (module + ".olean")).string()};
        const auto digest = co_await context.read(key);
        if (digest.empty())
            co_return {.diagnostics = {{.severity = semantics::level::error, .message = "unknown Lean module " + module}}};
        co_return {.value = value_type{.library = engine::read{engine::read_kind::environment, engine::node_id{key}, digest}}};
    }
};

struct export_module {
    static constexpr std::string_view name = "lean.export";
    static constexpr std::uint32_t revision = 1;
    static constexpr auto kind = engine::read_kind::immutable;
    struct subject_type {
        std::string path;
        bool public_only{};
        content::hash declarations, environment;
        meta::skip<std::shared_ptr<worker>> process{};
    };
    using value_type = artifacts;
    using diagnostic_type = diagnostic;
    template <class context_type> static auto input(context_type&, const subject_type&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }
    template <class context_type> static auto run(context_type& context, const subject_type& module) -> coroutine::task<result<value_type>> {
        auto admitted = std::optional{co_await context.admit()};
        auto [response, text] = co_await module.process.get()->exchange(module.public_only ? "export\n" : "full\n");
        admitted.reset();
        artifacts outputs;
        auto bytes = std::string_view{text};
        for (const auto& product : response.products) {
            if (product.size > bytes.size())
                throw std::runtime_error("expected a complete lean module");
            auto piece = std::make_shared<const std::string>(bytes.substr(0, product.size));
            bytes.remove_prefix(product.size);
            outputs.emplace(module.path.substr(0, module.path.size() - 5) + product.suffix, co_await context.publish(std::move(piece)));
        }
        co_return {.value = std::move(outputs)};
    }
};

struct generate {
    static constexpr std::string_view name = "lean.generate";
    static constexpr std::uint32_t revision = 1;
    static constexpr auto kind = engine::read_kind::immutable;
    struct subject_type {
        std::string path;
        content::hash runtime, compiler;
        meta::skip<std::shared_ptr<worker>> process{};
    };
    using value_type = content::hash;
    using diagnostic_type = diagnostic;
    template <class context_type> static auto input(context_type&, const subject_type&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }
    template <class context_type> static auto run(context_type& context, const subject_type& module) -> coroutine::task<result<value_type>> {
        auto admitted = std::optional{co_await context.admit()};
        auto [response, text] = co_await module.process.get()->exchange("generate\n");
        admitted.reset();
        if (response.products.size() != 1 || response.products.front().suffix != ".c" || response.products.front().size != text.size())
            throw std::runtime_error("expected one complete .c product from lean code generation");
        co_return {.value = co_await context.publish(std::make_shared<const std::string>(std::move(text)))};
    }
};

struct lower {
    static constexpr std::string_view name = "lean.bitcode";
    static constexpr std::uint32_t revision = 1;
    using subject_type = content::hash;
    using value_type = content::hash;
    using diagnostic_type = diagnostic;

    template <class context_type> static auto input(context_type&, const subject_type&) -> coroutine::task<std::string> {
        co_return std::string{toolchain::frontend};
    }
    template <class context_type> static auto run(context_type& context, const subject_type& code) -> coroutine::task<result<value_type>> {
        auto completed = co_await languages::execute<driver>(context, [&](auto& job, const auto& files) {
            job.isolate();
            job.depend(toolchain::driver);
            job.depend(toolchain::sandbox);
            job.mount(toolchain::driver, "/clang");
            for (const auto name : toolchain::clang_runtime)
                if (!name.empty()) {
                    job.depend(std::filesystem::path{name});
                    job.library(std::filesystem::path{name});
                }
            job.mount(toolchain::clang_resources, "/resource");
            job.mount("/usr/include", "/usr/include");
            job.mount(root() / "include", "/lean/include");
            job.depend(root() / "include/lean/lean.h");
            job.mount(files.path(code), "/project/unit.c");
            auto& args = job.command.argv;
            args.insert(args.end(), {"--dev",
                                     "/dev",
                                     "--proc",
                                     "/proc",
                                     "--setenv",
                                     "TMPDIR",
                                     "/out",
                                     "--remount-ro",
                                     "/",
                                     "--",
                                     "/clang",
                                     "-resource-dir=/resource",
                                     "-I/lean/include",
                                     "-fPIC",
                                     "-fvisibility=hidden",
                                     "-ffp-contract=off",
                                     "-O1",
                                     "-w",
                                     "-emit-llvm",
                                     "-c",
                                     "/project/unit.c",
                                     "-o",
                                     "-"});
            context.world().compilation.start();
        });
        context.adopt(std::move(completed.job.inputs));
        if (completed.status || !completed.text.starts_with("BC\xc0\xde"))
            co_return {.diagnostics = {{.severity = semantics::level::error, .message = completed.text.substr(0, 1024)}}};
        co_return {.value = co_await context.publish(std::make_shared<const std::string>(std::move(completed.text)), cas::layout::packed)};
    }
};

struct declaration {
    std::string name, type, body;
    bool theorem{};
    std::uint64_t line{}, column{}, offset{}, begin{}, end{};
};

struct compiled {
    meta::skip<semantics::index_cache> index{};
    workspaces::sliced declarations{};
    std::vector<semantics::occurrence> symbols{};
    artifacts modules{};
    std::vector<std::string> imports{};
    std::vector<codegen::member> members{};
    std::map<std::string, codegen::defined_at> defined{};
    bool failed{};
};

struct mapped {
    std::string linkage, owner;
    std::uint64_t begin{}, end{};
};

struct compile {
    workers processes;
    static constexpr std::string_view name = "lean.compile";
    static constexpr std::uint32_t revision = 1;
    using subject_type = unit;
    using value_type = compiled;
    using diagnostic_type = diagnostic;
    using outcome = result<compiled>;
    using selection_type = semantics::selection;

    static auto select(const outcome& facts, const selection_type& query) -> semantics::resolution { return semantics::select<compile>(facts, query); }

    static auto public_artifact(std::string_view name) -> bool { return !name.ends_with(".olean.private") && !name.ends_with(".olean.server"); }
    static auto project(const outcome& facts, const engine::projection& view) -> content::hash {
        if (const auto found = codegen::project_compiled(facts, view))
            return *found;
        const auto& value = *facts.value;
        if (engine::facet(view, "declarations"))
            return content::refer(value.declarations).blob();
        if (std::holds_alternative<engine::part::contract>(view) || std::holds_alternative<engine::part::body>(view))
            return workspaces::slices::project(value.declarations, view);
        if (engine::facet(view, "exported")) {
            if (value.failed)
                return content::refer(facts.diagnostics).blob();
            artifacts exported;
            for (const auto& [name, digest] : value.modules)
                if (public_artifact(name))
                    exported.emplace(name, digest);
            return content::refer(std::tie(exported, value.imports)).blob();
        }
        if (engine::facet(view, "interfaces"))
            return value.failed ? content::refer(facts.diagnostics).blob() : content::refer(std::tie(value.modules, value.imports)).blob();
        throw std::invalid_argument("expected a known lean compiler projection");
    }

    template <class context_type> static auto input(context_type& context, const unit& source) -> coroutine::task<content::hash> {
        co_return co_await context.template read<commands, true>(source.path);
    }

    template <class context_type> auto run(context_type& context, const unit& source) -> coroutine::task<outcome> {
        const auto& path = source.path;
        const auto required = co_await context.template read<commands>(path, engine::part::facet{"imports"});
        if (!required->value)
            co_return {.diagnostics = required->diagnostics};
        outcome report{.value = compiled{}};
        auto& output = *report.value;
        artifacts imported;
        const bool exported = required->value->exported;
        std::set<std::string> seen;
        std::vector<std::string> pending;
        const auto direct = co_await context.template read_all<imports>(required->value->modules);
        std::vector<engine::read> libraries;
        for (const auto& item : direct) {
            if (!item->value) {
                auto issues = item->diagnostics;
                for (auto& issue : issues)
                    issue.path = path;
                co_return {.diagnostics = std::move(issues)};
            }
            if (const auto& library = item->value->library)
                libraries.push_back(*library);
            else if (seen.insert(item->value->source).second)
                pending.push_back(item->value->source);
        }
        while (!pending.empty()) {
            auto dependencies = co_await context.template read_all<compile>(pending | std::views::transform([&](const std::string& dependency) {
                                                                                return unit{dependency, false, true, exported};
                                                                            }) | std::ranges::to<std::vector>(),
                                                                            engine::part::facet{exported ? "exported" : "interfaces"});
            pending.clear();
            for (const auto& found : dependencies) {
                if (!found->value || found->value->failed)
                    co_return {.diagnostics = found->diagnostics};
                for (const auto& [name, digest] : found->value->modules)
                    if (!exported || public_artifact(name))
                        imported.emplace(name, digest);
                for (const auto& dependency : found->value->imports)
                    if (seen.insert(dependency).second)
                        pending.push_back(dependency);
            }
        }
        output.imports.assign_range(seen);
        auto [active, source_file] = co_await io::blocking(context.scheduler(), context.pool(), [&] {
            auto file = context.world().complete(path);
            if (!file)
                absent_source(path);
            context.world().compilation.start();
            return std::pair{processes.acquire(context, path, imported, libraries, *file->document), std::move(file)};
        });
        context.adopt(active->runtime);
        auto admitted = std::optional{co_await context.admit()};
        auto [response, text] = co_await active->exchange(source.imported ? "module\n" : source.emit ? "emit\n" : "check\n");
        admitted.reset();
        context.record_reused_declarations(response.reused);
        report.diagnostics = diagnostics(path, source_file->document->text(), response.messages);
        std::optional<content::hash> code;
        std::string map, runtime;
        co_await io::blocking(context.scheduler(), context.pool(), [&] {
            auto bytes = std::string_view{text};
            for (const auto& part : response.products) {
                if (part.size > bytes.size())
                    throw std::runtime_error("expected a complete lean product");
                const auto piece = bytes.substr(0, part.size);
                bytes.remove_prefix(part.size);
                if (part.suffix == ".decls") {
                    const auto rows = json::read<std::vector<declaration>>(piece);
                    if (!rows)
                        throw std::runtime_error("expected valid lean declarations");
                    std::vector<syntax::source_slice> declarations;
                    for (const auto& row : *rows) {
                        const auto body = content::refer(row.body).blob();
                        const auto signature = content::refer(std::tuple(row.name, row.type, row.theorem ? content::hash{} : body)).blob();
                        declarations.push_back({row.name,
                                                row.theorem ? "theorem" : "definition",
                                                row.name,
                                                content::ref<syntax::contract_form>{signature},
                                                content::ref<syntax::body_form>{body},
                                                {{row.begin, row.end}}});
                        output.symbols.push_back({path, row.line, row.column, path + "#" + row.name, row.name, row.type, "definition", row.offset});
                    }
                    output.declarations = {std::move(declarations)};
                } else if (part.suffix == ".map")
                    map = piece;
                else if (part.suffix == ".runtime")
                    runtime = piece;
                else
                    throw std::runtime_error(std::format("expected a known lean compiler product, not {}", part.suffix));
            }
        });
        output.failed = response.products.empty();
        if (source.imported && !output.failed) {
            const auto declarations = co_await context.template read<commands, true>(
                path, source.public_only ? engine::projection{engine::part::facet{"public"}} : engine::projection{});
            export_module::subject_type subject{path, source.public_only, declarations, content::refer(std::tie(active->runtime, imported)).blob(), {active}};
            const auto exported_module = co_await context.template read<export_module>(subject);
            output.modules = exported_module->value.value();
        }
        if (source.emit && !output.failed) {
            if (runtime.empty())
                throw std::runtime_error("expected lean runtime declarations");
            generate::subject_type subject{path, content::refer(runtime).blob(), content::refer(active->runtime).blob(), {active}};
            auto generated = co_await context.template read<generate>(subject);
            code = generated->value;
        }
        processes.release(path, std::move(active), context.pool().available_parallelism());
        if (!source.emit)
            co_return report;
        std::vector<codegen::region> found;
        std::vector<semantics::definition> definitions;
        if (!output.failed) {
            const auto rows = json::read<std::vector<mapped>>(map);
            if (!rows)
                throw std::runtime_error("expected a valid lean symbol map");
            for (const auto& row : *rows) {
                const pipeline::entity at{path, row.owner};
                if (std::ranges::find(found, at, &codegen::region::at) == found.end())
                    found.push_back({at, {{row.begin, row.end}}});
                definitions.push_back({row.linkage, path, row.begin});
            }
        }
        cas::blob bitcode;
        if (code) {
            const auto lowered = co_await context.template read<lower>(*code);
            report.diagnostics.append_range(lowered->diagnostics);
            if (lowered->value) {
                bitcode = co_await context.store().get(context.scheduler(), *lowered->value);
                if (!bitcode)
                    throw std::runtime_error("expected lean bitcode in the content store");
            }
        }
        auto split = co_await codegen::attribute(context, path, found, codegen::owners(found, definitions), std::move(bitcode), report.diagnostics);
        output.members = std::move(split.members);
        output.defined = std::move(split.defined);
        co_return report;
    }
};

struct runtime_library {
    static constexpr std::string_view name = "lean.link";

    template <class context_type> static auto extend(context_type& context, std::vector<std::string>& argv) -> coroutine::task<> {
        const auto library = root() / "lib/lean";
        argv.push_back("-Wl,-rpath," + library.string());
        for (const auto path : toolchain::lean_runtime)
            if (std::filesystem::path{path}.parent_path() == library) {
                co_await context.read(engine::input::host{std::string{path}});
                argv.emplace_back(path);
            }
    }
};

using runtime_link = codegen::linker<runtime_library>;

struct declarations {
    static constexpr std::string_view name = "lean.declarations";
    static constexpr std::uint32_t revision = 1;
    using subject_type = workspaces::source;
    using value_type = workspaces::sliced;
    using diagnostic_type = diagnostic;

    template <class context_type> static auto input(context_type&, const subject_type&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }

    template <class context_type> static auto run(context_type& context, const subject_type& source) -> coroutine::task<result<value_type>> {
        const auto checked = co_await context.template read<compile>(unit{source.path}, engine::part::facet{"declarations"});
        if (!checked->value)
            co_return {.diagnostics = checked->diagnostics};
        co_return {.value = checked->value->declarations};
    }

    static auto project(const value_type& value, const engine::projection& view) -> content::hash { return workspaces::slices::project(value, view); }
};

struct domain {
    using index = declarations;
    template <class context_type>
    static auto slice(context_type& context, const pipeline::entity& at, engine::projection view) -> coroutine::task<content::hash> {
        co_return co_await context.template read<compile, true>(unit{at.module, true}, std::move(view));
    }
    static constexpr std::string_view contract_name = "lean.contract", frontend_name = "lean.frontend", assembly_name = "lean.assembly",
                                      configuration = toolchain::lean;
    using diagnostic = lean::diagnostic;
    using host = compile;
    using target = codegen::llvm_domain;
    using verdict = codegen::image;

    static auto spec(pipeline::build_mode) -> std::string_view { return codegen::llvm_domain::spec; }

    template <class context_type> static auto host_of(context_type&, const pipeline::site& of) -> coroutine::task<engine::outcome<unit, diagnostic>> {
        co_return {.value = unit{of.at.module, true}};
    }

    template <class context_type> static auto roots(context_type& context, const pipeline::entry& from) -> coroutine::task<std::vector<pipeline::entity>> {
        auto paths = from.sources.empty() ? std::vector<std::string>{from.path} : from.sources;
        const auto compiled = co_await context.template read_all<compile>(
            paths | std::views::transform([](const std::string& path) { return unit{path, true}; }) | std::ranges::to<std::vector>(),
            engine::part::facet{"roots"});
        std::vector<pipeline::entity> out;
        for (const auto& [path, found] : std::views::zip(paths, compiled))
            if (found->value && !found->value->members.empty())
                out.append_range(found->value->members | std::views::transform(&codegen::member::at));
            else
                out.push_back({path, {}});
        co_return out;
    }

    template <class context_type>
    static auto defined(context_type& context, const std::string& path, const std::string& external) -> coroutine::task<std::optional<codegen::defined_at>> {
        const auto found = co_await context.template read<compile>(unit{path, true}, engine::part::facet{"defines", external});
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
        if (const auto own = co_await defined(context, owner.module, external))
            co_return own->shared ? std::nullopt : std::optional{own->at};
        if (from.mode != pipeline::build_mode::executable)
            co_return std::nullopt;
        const auto modules = co_await context.template read<compile>(unit{owner.module, true}, engine::part::facet{"interfaces"});
        if (!modules->value)
            co_return std::nullopt;
        for (const auto& path : modules->value->imports)
            if (const auto found = co_await defined(context, path, external))
                co_return found->at;
        co_return std::nullopt;
    }

    template <class context_type>
    static auto link(context_type& context, std::vector<pipeline::backend_unit> units, const pipeline::entry& from)
        -> coroutine::task<engine::outcome<codegen::image, diagnostic>> {
        co_return co_await codegen::link_units<runtime_link>(context, units, from);
    }
};

using actions = engine::actions<commands, imports, export_module, generate, lower, compile, declarations, pipeline::contract<domain>, runtime_link,
                                pipeline::assembly<domain>>;

struct analyzer {
    static constexpr std::string_view label = "lean";
    using contract_domain = domain;

    static auto accepts(const inspection::request& query) -> bool { return available && query.language == syntax::language_id::lean; }

    static auto accepts_path(std::string_view path) -> bool { return available && path.ends_with(".lean"); }

    static auto selects(const semantics::selection& query) -> bool { return accepts_path(query.path); }

    template <class context_type> static auto select(context_type& context, const semantics::selection& query) -> coroutine::task<semantics::resolution> {
        co_return co_await context.template select<compile>(unit{query.path, query.emit}, query);
    }

    template <class context_type, class groups_type>
    static auto bind(context_type& context, const semantics::selection& query, const groups_type& groups) -> coroutine::task<> {
        if (query.emit)
            co_return;
        std::vector<pipeline::entity> observed;
        for (const auto& group : groups)
            for (const auto& item : *group->value)
                observed.push_back({item.path, item.name});
        if (!observed.empty())
            co_await context.template read_all<pipeline::contract<domain>>(std::move(observed));
    }

    template <class kernel_type>
    static auto locate_declaration(kernel_type& graph, typename kernel_type::scheduler_type io, const typename kernel_type::world_type& world,
                                   const std::string& path, const std::string& symbol) -> coroutine::task<inspection::declaration_lookup> {
        if (!accepts_path(path))
            co_return {};
        const auto index = co_await graph.template demand<declarations>(io, world, {path});
        if (!index->value)
            co_return {.handled = true,
                       .error = index->diagnostics.empty() ? std::format("expected lean declarations for {}", path)
                                                           : std::format("expected lean declarations for {}: {}", path, index->diagnostics.front().message)};
        const auto& symbols = index->value->symbols;
        auto found = std::ranges::find(symbols, symbol, &syntax::source_slice::id);
        if (found == symbols.end())
            found = std::ranges::find(symbols, "«" + symbol + "»", &syntax::source_slice::id);
        if (found == symbols.end() || found->origin.empty())
            co_return {.handled = true};
        co_return {.handled = true, .range = found->origin.front()};
    }

    template <class session_type> static auto inspect(const session_type& at, inspection::request& query) -> coroutine::task<bool> {
        if (!accepts(query))
            co_return false;
        at.projected();
        if (query.selecting())
            co_await at.select(query.selected(), query.path, label, !query.producing());
        if (query.producing()) {
            auto sources = query.link ? std::move(*query.link) : std::vector<std::string>{query.path};
            if (!query.link)
                for (const auto& dependency : query.tasks)
                    if (dependency.path != query.path)
                        sources.push_back(dependency.path);
            auto path = sources.front();
            co_await at.template produce<domain>(
                pipeline::entry{std::move(path), {}, query.link ? pipeline::build_mode::executable : pipeline::build_mode::object, {}, std::move(sources)},
                label);
        } else if (!query.selecting()) {
            if (query.tasks.empty())
                co_await at.template diagnose<compile>(unit{query.path}, query.path, label);
            for (const auto& task : query.tasks)
                co_await at.template diagnose<compile>(unit{task.path}, task.path, label);
        }
        co_return true;
    }
};
}
