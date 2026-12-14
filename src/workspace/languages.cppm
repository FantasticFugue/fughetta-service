export module languages;
import std;
import fields;
import inspection;
import utility;
import json;
import canonical;
import content;
import codec;
import native;
import async;
import coroutine;
import syntax;
import sources;
import pipeline;
import semantics;
import toolchain;

export namespace languages {

template <class worker> class idle_workers {
    struct entry {
        std::string key;
        worker value;
    };
    std::mutex mutex_;
    std::list<entry> idle_;
    struct usage {
        std::set<std::string, std::less<>> clients;
        std::size_t holders{};
    };
    std::map<std::string, usage> readers_;

    void drop(const std::string& key) {
        auto it = readers_.find(key);
        if (--it->second.holders == 0)
            readers_.erase(it);
    }

    struct demand {
        idle_workers& pool;
        std::string key;
        demand(idle_workers& owner, std::string name) : pool(owner), key(std::move(name)) {}
        demand(const demand&) = delete;
        ~demand() {
            std::lock_guard held(pool.mutex_);
            pool.drop(key);
        }
    };

public:
    auto watch(std::string_view observer, const std::string& key) -> demand {
        auto name = key;
        std::lock_guard held(mutex_);
        auto& users = readers_[key];
        if (!users.clients.contains(observer))
            users.clients.emplace(observer);
        ++users.holders;
        return {*this, std::move(name)};
    }

    auto watch(std::string_view observer, const std::vector<std::string>& sources) -> demand { return watch(observer, json::write(sources)); }

    template <class subject> auto watch(std::string_view observer, const subject& request) -> demand { return watch(observer, request.path); }

    void forget(std::string_view observer) {
        std::list<entry> expired;
        std::lock_guard held(mutex_);
        for (auto& users : readers_ | std::views::values)
            if (auto it = users.clients.find(observer); it != users.clients.end())
                users.clients.erase(it);
        for (auto it = idle_.begin(); it != idle_.end();) {
            auto current = it++;
            if (readers_.at(current->key).clients.empty()) {
                drop(current->key);
                expired.splice(expired.end(), idle_, current);
            }
        }
    }

    void clear() {
        std::list<entry> expired;
        std::lock_guard held(mutex_);
        expired.swap(idle_);
        for (const auto& item : expired)
            drop(item.key);
    }

    template <class predicate> auto take(const std::string& key, predicate matches) -> std::optional<worker> {
        std::lock_guard held(mutex_);
        const auto found = std::ranges::find_if(idle_, [&](const entry& item) { return item.key == key && matches(item.value); });
        if (found == idle_.end())
            return {};
        auto active = std::move(found->value);
        drop(key);
        idle_.erase(found);
        return active;
    }

    void release(const std::string& key, worker active, std::size_t capacity) {
        std::list<entry> expired;
        std::lock_guard held(mutex_);
        auto it = readers_.find(key);
        if (it == readers_.end() || it->second.clients.empty())
            return;
        idle_.push_front({key, std::move(active)});
        ++it->second.holders;
        if (idle_.size() > capacity) {
            drop(idle_.back().key);
            expired.splice(expired.end(), idle_, std::prev(idle_.end()));
        }
    }
};

template <class projection> struct invocation {
    const workspaces::world& world;
    std::shared_ptr<const projection> source{};
    std::vector<engine::read> inputs{};
    io::command command;

    void depend(const std::filesystem::path& file) {
        inputs.push_back({engine::read_kind::environment, engine::input::host{file.string()}, world.host<false>(file).digest});
    }

    void isolate(std::string library_path = "/runtime") {
        command.argv = {toolchain::sandbox,
                        "--unshare-all",
                        "--die-with-parent",
                        "--new-session",
                        "--clearenv",
                        "--setenv",
                        "LD_LIBRARY_PATH",
                        std::move(library_path),
                        "--tmpfs",
                        "/out",
                        "--dir",
                        "/project",
                        "--chdir",
                        "/project"};
    }
    void library(const std::filesystem::path& file) {
        mount(file, file.filename().string().starts_with("ld-") ? file.string() : "/runtime/" + file.filename().string());
    }

    void mount(const std::filesystem::path& file, const std::string& target) { command.argv.insert(command.argv.end(), {"--ro-bind", file.string(), target}); }
};
}

namespace languages {
struct facts {
    meta::skip<semantics::index_cache> index{};
    std::vector<semantics::occurrence> symbols{};
};

using result = engine::outcome<facts, semantics::diagnostic>;

export template <class frontend> struct completed_invocation {
    typename frontend::job_type job;
    std::string text;
    std::int32_t status;
};

export template <class frontend, class context_type, class prepare_type>
auto execute(context_type& context, prepare_type prepare) -> coroutine::task<completed_invocation<frontend>> {
    const auto admitted = co_await context.admit();
    auto [job, child] = co_await io::blocking(context.scheduler(), context.pool(), [&] {
        const auto& files = context.store().local_files();
        typename frontend::job_type work{.world = context.world(),
                                         .command = {.argv = {}, .cwd = files.root(), .env = std::map<std::string, std::string, std::less<>>{}}};
        prepare(work, files);
        if (work.command.argv.front() == toolchain::sandbox && work.command.stdio == io::process_stdio::captured)
            workspaces::sandbox_arguments(work.command);
        auto process = io::spawn_process(context.scheduler(), work.command);
        return std::pair{std::move(work), std::move(process)};
    });
    std::string text;
    std::array<std::byte, 8192> buffer{};
    while (const auto size = co_await child.read_some(buffer))
        text += util::text_of(std::span{buffer}.first(size));
    const auto status = co_await io::async_wait(child);
    co_return completed_invocation<frontend>{std::move(job), std::move(text), status};
}

export template <class domain = pipeline::syntactic, class context_type>
auto bind_references(context_type& context, const std::vector<semantics::occurrence>& symbols,
                     const std::map<std::string, engine::producer, std::less<>>& origins = {}) -> coroutine::task<> {
    std::map<std::string_view, std::string_view> callers;
    for (const auto& item : symbols)
        if (item.role == "reference") {
            auto [at, first] = callers.try_emplace(item.identity, item.path);
            if (!first && at->second != item.path)
                at->second = {};
        }
    std::map<std::string_view, std::vector<std::uint64_t>> positions;
    for (const auto& item : symbols)
        if (item.role == "definition" || item.role == "template")
            if (const auto caller = callers.find(item.identity); caller != callers.end() && caller->second != item.path)
                positions[item.path].push_back(item.offset);
    co_await pipeline::bind<domain>(context, positions, origins);
}

struct kotlin {
    static constexpr std::string_view driver = toolchain::kotlin;
    static constexpr auto language = syntax::language_id::kotlin;
    static constexpr std::string_view name = "kotlin.check", label = "kotlin", extension = ".kt";
};

struct scala {
    static constexpr auto language = syntax::language_id::scala;
    static constexpr std::string_view name = "scala.check", label = "scala", extension = ".scala", driver = toolchain::scala;
};

template <class language> struct jvm : language {
    static constexpr bool available = toolchain::java[0] != 0 && !language::driver.empty();

    static void launch(invocation<projectmodel::inputs>& job, const cas::directory& files, std::string&) {
        const std::filesystem::path java{toolchain::java}, jar{language::driver};
        job.depend(java);
        job.depend(java.parent_path().parent_path() / "lib/modules");
        for (const auto& directory : {jar.parent_path()})
            for (const auto& item : std::filesystem::directory_iterator{directory})
                if (item.path().extension() == ".jar")
                    job.depend(item.path());
        job.command.argv = {java.string(), "-XX:-UsePerfData", "-Djava.awt.headless=true", "-Djava.io.tmpdir=" + files.root().string(), "-jar", jar.string()};
    }
};

struct csharp {
    static constexpr auto language = syntax::language_id::c_sharp;
    static constexpr std::string_view name = "csharp.check", label = "csharp", extension = ".cs", driver = toolchain::csharp;
};

struct fsharp {
    static constexpr auto language = syntax::language_id::fsharp;
    static constexpr std::string_view name = "fsharp.check", label = "fsharp", extension = ".fs", driver = toolchain::fsharp;
};

template <class language> struct clr : language {
    static constexpr bool available = toolchain::dotnet[0] != 0 && !language::driver.empty();

    static void launch(invocation<projectmodel::inputs>& job, const cas::directory&, std::string&) {
        const std::filesystem::path driver{language::driver};
        job.depend(toolchain::dotnet);
        for (const auto& directory : {driver.parent_path()})
            for (const auto& item : std::filesystem::directory_iterator{directory})
                if (item.path().extension() == ".dll" || item.path().extension() == ".json")
                    job.depend(item.path());
        job.command.argv = {toolchain::dotnet, driver.string()};
    }
};

struct manifest_request {
    std::string manifest;
    std::vector<std::string> sources{};
};

export struct driver_worker {
    native::scheduler scheduler;
    std::filesystem::path root;
    std::vector<engine::read> runtime;
    std::vector<std::string> command;
    native::process process;
    std::uint64_t sequence{};
};

export template <class context_type, class job_type>
auto acquire(context_type& context, job_type& job, idle_workers<driver_worker>& processes, const std::string& key) -> driver_worker {
    const auto& files = context.store().local_files();
    job.command.cwd = files.root();
    job.command.stdio = io::process_stdio::blocking;
    context.world().compilation.start();
    if (auto ready = processes.take(key, [&](const auto& item) {
            return item.scheduler == context.scheduler() && item.root == files.root() && item.runtime == job.inputs && item.command == job.command.argv;
        }))
        return std::move(*ready);
    return {context.scheduler(), files.root(), job.inputs, job.command.argv, io::spawn_process(context.scheduler(), job.command)};
}

template <class parameters> struct driver_request {
    std::uint64_t request_id;
    parameters params;
};

template <class value> struct driver_response {
    std::uint64_t request_id;
    std::optional<value> result{};
    std::optional<std::string> error{};
};

export template <class value, class context_type, class parameters>
auto compile(context_type& context, driver_worker& active, parameters params) -> coroutine::task<value> {
    const auto admitted = co_await context.admit();
    auto request = co_await io::blocking(context.scheduler(), context.pool(),
                                         [&] { return json::write(driver_request<parameters>{++active.sequence, std::move(params)}) + "\n"; });
    std::string_view pending{request};
    while (!pending.empty()) {
        const auto sent = co_await active.process.write_some(std::as_bytes(std::span{pending}));
        if (!sent)
            throw std::runtime_error("expected the language compiler to read its input");
        pending.remove_prefix(sent);
    }
    std::string text;
    std::array<std::byte, 16384> buffer;
    while (!text.ends_with('\n')) {
        const auto size = co_await active.process.read_some(buffer);
        if (!size)
            throw std::runtime_error(
                std::format("expected a language compiler response: exit status {}: {}", co_await io::async_wait(active.process), text.substr(0, 1024)));
        text += util::text_of(std::span{buffer}.first(size));
    }
    co_return co_await io::blocking(context.scheduler(), context.pool(), [&] {
        const auto start = text.rfind("\n{");
        auto parsed = json::read<driver_response<value>>(std::string_view{text}.substr(start == text.npos ? 0 : start + 1));
        if (!parsed || parsed->request_id != active.sequence)
            throw std::runtime_error("expected a valid language compiler response: " + text.substr(0, 1024));
        if (!parsed->result)
            throw std::runtime_error(parsed->error ? "expected a language compiler result: " + *parsed->error : "expected a language compiler result");
        return std::move(*parsed->result);
    });
}

template <class compiler_type> struct module_frontend : compiler_type {
    using job_type = invocation<projectmodel::inputs>;
    static constexpr bool symbols = true;

    struct response {
        std::vector<std::string> references{};
        std::vector<semantics::diagnostic> diagnostics;
        std::vector<semantics::occurrence> symbols;
    };
};

template <class frontend> struct check {
    static constexpr auto name = frontend::name, label = frontend::label;
    static constexpr auto language = frontend::language;
    static constexpr bool symbols = frontend::symbols;
    static auto subject(const std::string&) -> std::vector<std::string> { return {}; }
    static auto accepts(syntax::language_id language, std::string_view path) -> bool {
        return frontend::available && language == frontend::language && path.ends_with(frontend::extension);
    }
    static constexpr std::uint32_t revision = 1;
    using subject_type = std::vector<std::string>;
    using value_type = facts;
    using diagnostic_type = semantics::diagnostic;
    using selection_type = semantics::selection;

    static auto select(const result& checked, const selection_type& query) -> semantics::resolution { return semantics::select<frontend>(checked, query); }

    template <class context_type> static auto input(context_type&, const subject_type&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }

    idle_workers<driver_worker> processes;

    template <class context_type> auto run(context_type& context, const subject_type& sources) -> coroutine::task<result> {
        typename frontend::job_type job{.world = context.world(), .command = {.argv = {}, .cwd = {}, .env = std::map<std::string, std::string, std::less<>>{}}};
        const auto key = json::write(sources);
        const projectmodel::source_set selection{frontend::extension};
        if (!sources.empty()) {
            const auto& names = sources;
            for (const auto& path : names)
                co_await workspaces::compiler_input(context, path);
            job.source = co_await io::blocking(context.scheduler(), context.pool(), [&] {
                auto selected_files = std::make_shared<projectmodel::inputs>();
                auto& files = context.store().local_files();
                for (const auto& path : names) {
                    auto source = context.world().file(path);
                    if (!source.bytes)
                        workspaces::absent_source(path);
                    selected_files->files.emplace(path, files.save(*source.bytes));
                }
                selected_files->digest = content::hash_of(canonical::write(selected_files->files));
                return selected_files;
            });
        } else {
            co_await context.read(engine::input::layout{std::string{selection.pattern}});
            const auto files = co_await io::blocking(context.scheduler(), context.pool(), [&] { return context.world().layout(selection); });
            for (const auto& name : files->paths)
                co_await workspaces::compiler_input(context, name);
        }
        manifest_request request{.manifest = {}, .sources = sources};
        auto active = co_await io::blocking(context.scheduler(), context.pool(), [&] {
            const auto& files = context.store().local_files();
            if (sources.empty())
                job.source = context.world().staged(files, selection);
            request.manifest =
                files.materialize(job.source->digest, [&] { return std::make_shared<const std::string>(json::write(job.source->files)); }).string();
            frontend::launch(job, files, request.manifest);
            return acquire(context, job, processes, key);
        });
        auto response = co_await compile<typename frontend::response>(context, active, std::move(request));
        co_await io::blocking(context.scheduler(), context.pool(), [&] {
            for (const auto& reference : response.references)
                job.depend(reference);
            processes.release(key, std::move(active), context.pool().available_parallelism());
        });
        result output{.value = facts{.symbols = std::move(response.symbols)}, .diagnostics = std::move(response.diagnostics)};
        context.adopt(std::move(job.inputs));
        if constexpr (frontend::symbols)
            if (output.value)
                co_await bind_references(context, output.value->symbols);
        co_return output;
    }
};
}

export namespace languages {
using kotlin_check = check<module_frontend<jvm<kotlin>>>;
using scala_check = check<module_frontend<jvm<scala>>>;
using csharp_check = check<module_frontend<clr<csharp>>>;
using fsharp_check = check<module_frontend<clr<fsharp>>>;

using actions = engine::actions<kotlin_check, scala_check, csharp_check, fsharp_check>;

template <class frontend, class session_type> auto inspect_check(const session_type& at, const inspection::request& query) -> coroutine::task<> {
    if (query.producing() || (query.selecting() && !frontend::symbols)) {
        at.unavailable(query.path, "frontend does not provide this operation");
        co_return;
    }
    at.projected();
    co_await at.template diagnose<frontend>(frontend::subject(query.path), query.path, frontend::label);
}

template <class check_type> struct analyzer {
    using contract_domain = pipeline::syntactic;

    static auto accepts(const inspection::request& query) -> bool { return check_type::accepts(query.language, query.path); }

    static auto accepts_path(std::string_view path) -> bool { return check_type::accepts(syntax::language_of(path), path); }

    static auto selects(const semantics::selection& query) -> bool { return accepts_path(query.path); }

    template <class context_type> static auto select(context_type& context, const semantics::selection& query) -> coroutine::task<semantics::resolution> {
        co_return co_await context.template select<check_type>(check_type::subject(query.path), query);
    }

    template <class session_type> static auto inspect(const session_type& at, inspection::request& query) -> coroutine::task<bool> {
        if (!accepts(query))
            co_return false;
        if (query.selecting() && !query.producing()) {
            at.projected();
            co_await at.select(query.selected(), query.path, check_type::label, true);
        } else if (!query.tasks.empty() && !query.producing()) {
            at.projected();
            co_await at.template diagnose<check_type>(query.tasks | std::views::transform(&pipeline::task::path) | std::ranges::to<std::vector>(), query.path,
                                                      check_type::label);
        } else
            co_await inspect_check<check_type>(at, query);
        co_return true;
    }
};
}
