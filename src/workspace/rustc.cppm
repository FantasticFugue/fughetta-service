export module rustc;
import std;
import fields;
import utility;
import json;
import content;
import native;
import async;
import coroutine;
import syntax;
import sources;
import pipeline;
import semantics;
import toolchain;
import host;
import languages;

export namespace rustc {
struct source_domain {
    static constexpr std::string_view contract_name = "rust.contract", configuration = toolchain::rust_target;
};
struct dependency {
    std::string name, filename;
    content::hash metadata;
};

struct crate {
    std::string path, name = "project", edition = "2021", crate_type = "lib", disambiguator{};
    bool emit{}, encode_mir{};
    std::vector<std::string> features{};
    std::vector<dependency> dependencies{};
    std::map<std::string, content::hash> libraries{};
};
}

namespace rustc {
struct source_span {
    std::string file_name;
    std::uint64_t byte_start{}, byte_end{}, line_start{}, column_start{};
    bool is_primary{};
};

struct compiler_message {
    std::string level, message;
    std::vector<source_span> spans;
};

auto severity_of(std::string_view level) -> semantics::level {
    if (level.starts_with("error"))
        return semantics::level::error;
    if (level == "warning")
        return semantics::level::warning;
    if (level == "help")
        return semantics::level::help;
    return semantics::level::note;
}

struct facts {
    meta::skip<semantics::index_cache> index{};
    std::vector<semantics::occurrence> symbols{};
    std::vector<semantics::specialization> instances{};
    std::vector<semantics::definition> definitions{};
    content::hash metadata{}, bitcode{};
};

using result = engine::outcome<facts, semantics::diagnostic>;

enum class query_kind : std::uint8_t { crate, lookup, bounds, instantiate };

}

export namespace rustc {
struct frontend {
    using job_type = languages::invocation<projectmodel::inputs>;
    static constexpr auto language = syntax::language_id::rust;
    static constexpr std::string_view label = "rustc", extension = ".rs";
    static constexpr bool available = toolchain::rust_driver[0] != 0;

    static auto matches(std::string_view qualified, std::string_view name) -> bool {
        return qualified == name || (qualified.ends_with(name) && qualified.substr(0, qualified.size() - name.size()).ends_with("::"));
    }

    static auto driver() -> std::filesystem::path {
        std::error_code error;
        const auto executable = std::filesystem::canonical(host::executable(), error);
        if (!error) {
            const auto sibling = executable.parent_path() / "fughetta-rust";
            if (std::filesystem::is_regular_file(sibling))
                return sibling;
        }
        return toolchain::rust_driver;
    }

    static void prepare(job_type& job, const cas::directory& files, const crate& unit, query_kind operation, std::string_view name) {
        const auto executable = driver();
        job.depend(toolchain::sandbox);
        job.depend(executable);
        job.isolate();
        job.mount(executable, "/rust/bin/fughetta-rust");
        for (const auto library : toolchain::rust_runtime) {
            if (library.empty())
                continue;
            const std::filesystem::path file{library};
            job.depend(file);
            job.library(file);
        }
        const auto relative = std::filesystem::path{"lib/rustlib"} / toolchain::rust_target / "lib";
        const auto home = std::filesystem::path{toolchain::rustc}.parent_path().parent_path();
        for (const auto metadata : toolchain::rust_std) {
            if (metadata.empty())
                continue;
            const auto file = relative / metadata;
            job.depend(home / file);
            job.mount(home / file, ("/rust" / file).string());
        }
        if (operation == query_kind::crate)
            job.command.argv.insert(job.command.argv.end(), {"--tmpfs", "/project"});
        else
            for (const auto& [source, digest] : job.source->files)
                job.mount(files.path(digest), "/project/" + source);

        auto libraries = unit.libraries;
        for (const auto& item : unit.dependencies) {
            const auto [entry, fresh] = libraries.try_emplace(item.filename, item.metadata);
            if (!fresh && entry->second != item.metadata)
                throw std::invalid_argument("expected consistent rust dependency metadata");
        }
        auto& args = job.command.argv;
        if (!libraries.empty())
            args.insert(args.end(), {"--dir", "/deps"});
        for (const auto& [file, digest] : libraries) {
            content::checked_name(file);
            job.mount(files.path(digest), "/deps/" + file);
        }
        args.insert(args.end(),
                    {"--remount-ro", "/", "--", "/rust/bin/fughetta-rust", "--sysroot", "/rust", "--crate-type", unit.crate_type, "--crate-name", unit.name,
                     "--edition", unit.edition, "--error-format=json", "--out-dir", "/out", "-Cdebuginfo=0", "-Crelocation-model=pic", "-Ccodegen-units=1"});
        if (!unit.disambiguator.empty())
            args.push_back("-Cmetadata=" + unit.disambiguator);
        if (!libraries.empty())
            args.push_back("-Ldependency=/deps");
        for (const auto& item : unit.dependencies)
            args.insert(args.end(), {"--extern", item.name + "=/deps/" + item.filename});
        for (const auto& feature : unit.features)
            args.insert(args.end(), {"--cfg", "feature=" + json::write(feature)});
        if (operation == query_kind::crate) {
            args.emplace_back("-Cincremental=/out/incremental");
            args.push_back(unit.emit ? "--emit=metadata=/out/project.rmeta,llvm-bc=/out/project.bc" : "--emit=metadata=/out/project.rmeta");
        } else
            args.push_back("--emit=metadata");
        args.push_back("/project/" + std::string{content::checked_path(unit.path)});
        if (operation != query_kind::crate)
            args.insert(args.end(), {operation == query_kind::lookup   ? "--fughetta-lookup"
                                     : operation == query_kind::bounds ? "--fughetta-bounds"
                                                                       : "--fughetta-instantiate",
                                     std::string{name}});
        if (unit.encode_mir)
            args.emplace_back("--fughetta-encode-mir");
    }

    struct products {
        std::size_t metadata{}, bitcode{};
        bool failed{};
    };

    template <class context_type>
    static auto decode(job_type& job, context_type& context, const crate& unit, query_kind operation, std::string_view text, std::int32_t status) -> result {
        result out{.value = facts{}};
        const auto append = [&]<class item>(std::vector<item>& values, std::string_view encoded) {
            if (auto value = json::read<item>(encoded))
                values.push_back(std::move(*value));
            else
                throw std::runtime_error("expected a valid rust compiler observation");
        };
        bool failed = false, emitted = false;
        while (!text.empty()) {
            const auto newline = text.find('\n');
            const auto row = text.substr(0, newline);
            text.remove_prefix(newline == text.npos ? text.size() : newline + 1);
            if (row.starts_with("products ")) {
                const auto head = json::read<products>(row.substr(9));
                if (!head || head->metadata > text.size() || head->bitcode != text.size() - head->metadata)
                    throw std::runtime_error("expected rust compiler products matching their lengths");
                if (head->failed)
                    failed = true;
                else {
                    if (head->metadata)
                        out.value->metadata = context.save_product(text.substr(0, head->metadata));
                    if (head->bitcode)
                        out.value->bitcode = context.save_product(text.substr(head->metadata));
                }
                emitted = true;
                break;
            }
            if (row.starts_with("symbol ")) {
                append(out.value->symbols, row.substr(7));
                continue;
            }
            if (row.starts_with("instance ")) {
                append(out.value->instances, row.substr(9));
                continue;
            }
            if (row.starts_with("definition ")) {
                append(out.value->definitions, row.substr(11));
                continue;
            }
            if (row.starts_with("query error ")) {
                failed = true;
                out.diagnostics.push_back({.path = unit.path, .severity = semantics::level::error, .message = std::string{row.substr(12)}});
                continue;
            }
            if (row.starts_with("source ") || row.starts_with("exists ")) {
                auto name = json::read<std::string>(row.substr(7));
                if (!name)
                    throw std::runtime_error("expected a valid rust source observation");
                auto path = std::filesystem::path{*name}.lexically_normal().generic_string();
                content::checked_path(path);
                if (row.starts_with("source ")) {
                    if (!job.source->files.contains(path))
                        throw std::runtime_error(std::format("expected rust source {} to be declared", path));
                    workspaces::observe_source(context.world(), job.inputs, path);
                } else {
                    const engine::world_input key = engine::input::exists{path};
                    job.inputs.push_back({engine::read_kind::environment, engine::node_id{key}, context.world().look(key)});
                }
                continue;
            }
            if (row.empty())
                continue;
            auto message = json::read<compiler_message>(row);
            if (!message)
                throw std::runtime_error(std::format("expected a rust frontend message: exit status {}: {}", status, row.substr(0, 1024)));
            const auto span = std::ranges::find(message->spans, true, &source_span::is_primary);
            if (span == message->spans.end()) {
                if (severity_of(message->level) == semantics::level::error && !failed) {
                    failed = true;
                    out.diagnostics.push_back({.path = unit.path, .severity = severity_of(message->level), .message = std::move(message->message)});
                }
                continue;
            }
            failed |= severity_of(message->level) == semantics::level::error;
            constexpr std::string_view root = "/project/";
            if (span->file_name.starts_with(root))
                span->file_name.erase(0, root.size());
            out.diagnostics.push_back({std::move(span->file_name), span->line_start, span->column_start, span->byte_start, span->byte_end,
                                       severity_of(message->level), std::move(message->message)});
        }
        if (failed)
            out.value.reset();
        else if (status != 0 || (operation == query_kind::crate && (!emitted || out.value->metadata.empty() || (unit.emit && out.value->bitcode.empty()))))
            throw std::runtime_error(std::format("expected the rust frontend to succeed: exit status {}", status));
        return out;
    }

    struct worker {
        native::scheduler scheduler;
        std::vector<std::string> command;
        std::vector<engine::read> runtime;
        native::process process;
        std::shared_ptr<const projectmodel::inputs> sources{};
    };

    struct changes {
        std::vector<std::string> removed{};
        std::map<std::string, std::string> files{};
    };

    template <class context_type> auto run(context_type& context, const crate& unit) -> coroutine::task<result> {
        job_type job{.world = context.world(),
                     .command = {.argv = {}, .cwd = {}, .env = std::map<std::string, std::string, std::less<>>{}, .stdio = io::process_stdio::merged}};
        std::string request;
        auto admitted = std::optional{co_await context.admit()};
        auto active = co_await io::blocking(context.scheduler(), context.pool(), [&] {
            const auto& files = context.store().local_files();
            job.command.cwd = files.root();
            context.world().compilation.start();
            job.source = context.world().inputs({extension});
            prepare(job, files, unit, query_kind::crate, {});
            auto cached = processes.take(unit.path, [&](const worker& item) {
                return item.scheduler == context.scheduler() && item.command == job.command.argv && item.runtime == job.inputs;
            });
            if (!cached) {
                [[maybe_unused]] auto work = context.native_work();
                cached.emplace(context.scheduler(), job.command.argv, job.inputs, io::spawn_process(context.scheduler(), job.command));
            }
            changes delta;
            if (cached->sources)
                for (const auto& path : cached->sources->files | std::views::keys)
                    if (!job.source->files.contains(path))
                        delta.removed.push_back(path);
            for (const auto& [path, digest] : job.source->files) {
                if (cached->sources) {
                    const auto found = cached->sources->files.find(path);
                    if (found != cached->sources->files.end() && found->second == digest)
                        continue;
                }
                content::checked_path(path);
                delta.files.emplace(path, *context.world().file(path).bytes);
            }
            request = json::write(delta) + "\n";
            cached->sources = job.source;
            return std::move(*cached);
        });
        std::string_view pending{request};
        while (!pending.empty()) {
            const auto sent = co_await active.process.write_some(std::as_bytes(std::span{pending}));
            if (!sent)
                throw std::runtime_error("expected the rust compiler to read source updates");
            pending.remove_prefix(sent);
        }
        std::string text;
        std::array<std::byte, 16384> buffer;
        std::size_t offset{};
        std::optional<std::size_t> expected;
        std::int32_t status{};
        while (!expected || text.size() < *expected) {
            const auto size = co_await active.process.read_some(buffer);
            if (!size) {
                status = co_await io::async_wait(active.process);
                break;
            }
            text += util::text_of(std::span{buffer}.first(size));
            while (!expected) {
                const auto end = text.find('\n', offset);
                if (end == text.npos)
                    break;
                const auto line = std::string_view{text}.substr(offset, end - offset);
                offset = end + 1;
                if (line.starts_with("products ")) {
                    const auto sizes = json::read<products>(line.substr(9));
                    if (!sizes)
                        throw std::runtime_error("expected valid rust compiler product lengths");
                    expected = offset + sizes->metadata + sizes->bitcode;
                }
            }
        }
        admitted.reset();
        auto out = co_await io::blocking(context.scheduler(), context.pool(), [&] {
            auto result = decode(job, context, unit, query_kind::crate, text, status);
            if (expected)
                processes.release(unit.path, std::move(active), context.pool().available_parallelism());
            return result;
        });
        co_await workspaces::adopt_inputs(context, std::move(job.inputs));
        if (out.value)
            co_await languages::bind_references<source_domain>(context, out.value->symbols);
        co_return out;
    }
    languages::idle_workers<worker> processes;
    static constexpr std::string_view name = "rust.check";
    static constexpr bool symbols = true;
    static constexpr std::uint32_t revision = 1;
    using subject_type = crate;
    using value_type = facts;
    using diagnostic_type = semantics::diagnostic;
    using selection_type = semantics::selection;

    static auto accepts(syntax::language_id language, std::string_view path) -> bool {
        return frontend::available && language == frontend::language && path.ends_with(frontend::extension);
    }

    static auto subject(const std::string& path) -> crate { return {.path = path}; }

    static auto select(const result& checked, const selection_type& query) -> semantics::resolution { return semantics::select<frontend>(checked, query); }

    static auto project(const result& checked, const engine::projection& view) -> content::hash {
        const auto& facts = *checked.value;
        if (engine::facet(view, "metadata"))
            return content::refer(std::tie(facts.metadata, checked.diagnostics)).blob();
        if (engine::facet(view, "object"))
            return content::refer(std::tie(facts.bitcode, facts.instances, checked.diagnostics)).blob();
        if (engine::facet(view, "instances"))
            return content::refer(facts.instances).blob();
        throw std::invalid_argument("expected a known rust compiler projection");
    }

    template <class context_type> static auto input(context_type& context, const crate& unit) -> coroutine::task<content::hash> {
        co_return co_await workspaces::compiler_input(context, unit.path);
    }
};

struct bounds {
    static constexpr std::string_view name = "rust.bounds";
    static constexpr std::uint32_t revision = 1;
    struct subject_type {
        std::string path, name;
    };
    struct value_type {
        std::string application;
        std::optional<semantics::occurrence> specialization;
    };
    using diagnostic_type = semantics::diagnostic;
    template <class context_type> static auto input(context_type& context, const subject_type& query) -> coroutine::task<content::hash> {
        co_return co_await workspaces::compiler_input(context, query.path);
    }
    template <class context_type>
    static auto run(context_type& context, const subject_type& query) -> coroutine::task<engine::outcome<value_type, diagnostic_type>>;
};

struct symbol_query {
    static constexpr std::string_view name = "rust.query";
    static constexpr std::uint32_t revision = 1;
    struct subject_type {
        std::string path, name;
        bool instantiate{};
    };
    using value_type = std::vector<semantics::occurrence>;
    using diagnostic_type = semantics::diagnostic;

    template <class context_type> static auto input(context_type& context, const subject_type& query) -> coroutine::task<content::hash> {
        co_return co_await workspaces::compiler_input(context, query.path, {}, !query.instantiate);
    }

    struct worker {
        native::scheduler scheduler;
        std::shared_ptr<const projectmodel::inputs> source;
        std::vector<engine::read> inputs;
        native::process process;
    };
    languages::idle_workers<worker> processes;

    template <class context_type> auto run(context_type& context, const subject_type& query) -> coroutine::task<semantics::selected> {
        if (query.instantiate) {
            const auto checked = co_await context.template read<bounds>({query.path, query.name});
            if (!checked->value->specialization)
                co_return {.diagnostics = checked->diagnostics};
            co_return co_await execute(context, query, query_kind::instantiate, std::cref(*checked->value->specialization));
        }
        co_return co_await execute(context, query, query_kind::lookup);
    }

    template <class context_type>
    auto execute(context_type& context, const subject_type& query, query_kind operation,
                 std::optional<std::reference_wrapper<const semantics::occurrence>> checked = std::nullopt) -> coroutine::task<semantics::selected> {
        const crate unit{.path = query.path};
        frontend::job_type job{.world = context.world(), .command = {.argv = {}, .env = std::map<std::string, std::string, std::less<>>{}}};
        bool reused = false;
        auto admitted = std::optional{co_await context.admit()};
        auto active = co_await io::blocking(context.scheduler(), context.pool(), [&]() -> worker {
            const auto& files = context.store().local_files();
            job.command.cwd = files.root();
            context.world().compilation.start();
            std::vector<worker> other;
            auto candidate = [&]() -> std::optional<worker> {
                while (auto item = processes.take(unit.path, [&](const worker& current) { return current.scheduler == context.scheduler(); })) {
                    if (std::ranges::all_of(item->inputs, [&](const auto& input) {
                            return context.world().look(*input.node.template as<engine::world_input>()) == input.digest;
                        }))
                        return item;
                    other.emplace_back(std::move(*item));
                }
                return {};
            }();
            for (auto& item : other | std::views::reverse)
                processes.release(unit.path, std::move(item), context.pool().available_parallelism());
            if (candidate) {
                reused = true;
                job.source = candidate->source;
                job.inputs = candidate->inputs;
                return std::move(*candidate);
            }
            [[maybe_unused]] auto work = context.native_work();
            job.source = context.world().staged(files, {frontend::extension});
            frontend::prepare(job, files, unit, operation, query.name);
            workspaces::sandbox_arguments(job.command);
            if (job.command.standard_input.empty())
                job.command.stdio = io::process_stdio::merged;
            return {context.scheduler(), job.source, {}, io::spawn_process(context.scheduler(), job.command)};
        });
        if (reused) {
            auto request = json::write(std::array<std::string_view, 2>{operation == query_kind::bounds ? "bounds"
                                                                       : query.instantiate             ? "instantiate"
                                                                                                       : "lookup",
                                                                       query.name}) +
                           "\n";
            std::string_view remaining{request};
            while (!remaining.empty()) {
                auto sent = co_await active.process.write_some(std::as_bytes(std::span{remaining}));
                if (!sent)
                    throw std::runtime_error("expected the rust query stream to stay open");
                remaining.remove_prefix(sent);
            }
        }
        std::string text;
        std::array<std::byte, 16384> buffer;
        constexpr std::string_view marker = "query complete\n";
        std::int32_t status = 0;
        bool ready = false;
        for (;;) {
            const auto size = co_await active.process.read_some(buffer);
            if (!size) {
                status = co_await io::async_wait(active.process);
                break;
            }
            text += util::text_of(std::span{buffer}.first(size));
            if (text.ends_with(marker)) {
                text.resize(text.size() - marker.size());
                ready = reused || job.command.stdio == io::process_stdio::merged;
                break;
            }
        }
        admitted.reset();
        auto result = co_await io::blocking(context.scheduler(), context.pool(), [&] {
            auto output = frontend::decode(job, context, unit, operation, text, status);
            if (ready && output.value && output.diagnostics.empty()) {
                active.inputs = job.inputs;
                processes.release(unit.path, std::move(active), context.pool().available_parallelism());
            }
            return output;
        });
        co_await workspaces::adopt_inputs(context, std::move(job.inputs), !query.instantiate && result.value && result.diagnostics.empty());
        if (result.value && checked) {
            if (result.value->instances.size() != 1 || result.value->instances.front().origin != checked->get().identity)
                throw std::runtime_error("expected the rust instance to belong to the checked declaration");
            auto instance = checked->get();
            instance.identity = std::move(result.value->instances.front().linkage);
            instance.role = "instantiation";
            result.value->symbols.push_back(std::move(instance));
        } else if (result.value) {
            auto positions = semantics::declaration_offsets(result.value->symbols);
            co_await pipeline::bind<source_domain>(context, positions);
        }
        co_return {.value = result.value ? std::optional{std::move(result.value->symbols)} : std::nullopt, .diagnostics = std::move(result.diagnostics)};
    }
};

template <class context_type>
auto bounds::run(context_type& context, const subject_type& query) -> coroutine::task<engine::outcome<value_type, diagnostic_type>> {
    auto& driver = context.template implementation<symbol_query>();
    const symbol_query::subject_type target{query.path, query.name, true};
    auto selected = co_await driver.execute(context, target, query_kind::bounds);
    value_type value{.application = query.name, .specialization = {}};
    if (selected.value) {
        if (selected.value->size() != 1)
            throw std::runtime_error("expected one checked rust specialization");
        value.specialization = std::move(selected.value->front());
    }
    co_return {.value = std::move(value), .diagnostics = std::move(selected.diagnostics)};
}

inline constexpr bool available = frontend::available;

using actions = engine::actions<frontend, bounds, symbol_query>;
}
