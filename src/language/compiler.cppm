export module compiler;
export import :bridge;
import std;
import toolchain;
import content;
import sources;
export import semantics;

export namespace translation {
struct unit {
    std::string path{};
    std::vector<std::string> command{};
    bool emit{}, snapshot{}, index_symbols = true, interface_only{};
};

using semantics::definition;
using semantics::diagnostic;
using semantics::occurrence;

struct checked {
    std::uint64_t inputs{};
    std::vector<occurrence> symbols{};
    std::vector<definition> definitions{};
    std::vector<std::string> options{};
    std::map<std::string, content::hash> interfaces{};
};
}

namespace compiler {
struct fragments {
    struct part {
        std::string linkage{};
        content::hash ir{};
        std::shared_ptr<const encoder> encode{};
        std::vector<std::string> defines{};
    };
    std::vector<part> parts{};
    std::string error{};
};
struct session {
    session(const workspaces::world& snapshot, translation::unit source) : world(snapshot), of(std::move(source)) {}
    workspaces::world world;
    translation::unit of;
    std::vector<engine::read> reads{};
    std::map<std::string, std::vector<std::uint64_t>> references{};
    engine::outcome<translation::checked, semantics::diagnostic> result{};
    translation::checked facts{};
    std::string_view buffer{};
    std::optional<fragments> ir{};
    cas::blob bmi{}, snapshot{};
    std::string prefix{};
    std::uint32_t preamble_bytes{};
    std::string provides{};
    std::map<std::string, cas::blob> modules{};
    std::exception_ptr failure{};

    auto fetch(std::string path) -> compiler::entry {
        if (path == "/__modules__")
            return compiler::entry::directory;
        if (const auto it = modules.find(path); it != modules.end()) {
            buffer = *it->second;
            return compiler::entry::file;
        }
        constexpr std::string_view root = "/__fughetta__/";
        if (path == "/__fughetta__" || path == root)
            return compiler::entry::directory;
        if (path.starts_with(root)) {
            path.erase(0, root.size());
            if (path.ends_with('/'))
                path.pop_back();
            if (!prefix.empty() && path == of.path) {
                buffer = prefix;
                return entry::file;
            }
            auto projected = world.complete(path);
            if (projected) {
                if (path != of.path)
                    reads.push_back({engine::read_kind::environment, engine::input::exists{path}, content::hash{"file"}});
            } else
                reads.push_back({engine::read_kind::environment, engine::input::exists{path}, {}});
            if (projected) {
                buffer = projected->document->text();
                return compiler::entry::file;
            }
            const engine::world_input key = engine::input::directory{path};
            const auto directory = world.look(key);
            reads.push_back({engine::read_kind::environment, engine::node_id{key}, directory});
            return directory.empty() ? compiler::entry::absent : compiler::entry::directory;
        }
        const auto inside = [&](std::string_view dir) { return path.starts_with(dir) && (path.size() == dir.size() || path[dir.size()] == '/'); };
        const auto allowed = [&](std::string_view flag) { return flag.starts_with("-I/") && inside(flag.substr(2)); };
        if (!std::ranges::any_of(toolchain::headers, inside) && !std::ranges::any_of(of.command, allowed))
            return compiler::entry::absent;
        auto hosted = world.host<true>(path);
        const auto& seen = reads.emplace_back(engine::read_kind::environment, engine::input::host{path}, std::move(hosted.digest));
        if (!hosted.bytes)
            return seen.digest.empty() ? entry::absent : entry::directory;
        buffer = *hosted.bytes;
        return entry::file;
    }

    deferred definition{};
    void lookup(std::string_view bytes, const std::string& name) {
        compiler::lookup(*this, bytes, name);
        if (failure)
            std::rethrow_exception(failure);
    }
    void constrain(std::string_view bytes, const std::string& name, std::string_view arguments) {
        compiler::constrain(*this, bytes, name, arguments, definition);
        if (failure)
            std::rethrow_exception(failure);
    }
    void instantiate() {
        facts.symbols.clear();
        compiler::instantiate(std::move(definition));
        if (failure)
            std::rethrow_exception(failure);
    }

    void run() {
        if (of.snapshot)
            facts.options = of.command;
        auto& command = of.command;
        command.push_back("-nostdinc");
        for (const auto part : toolchain::headers)
            command.push_back("-isystem" + std::string{part});
        for (const auto& [name, digest] : facts.interfaces)
            command.push_back("-fmodule-file=" + name + "=/__modules__/" + digest.str() + ".pcm");
        const bool ok = compiler::compile(*this, {.arguments = command,
                                                  .path = of.path,
                                                  .interface_unit = !provides.empty(),
                                                  .emit = of.emit,
                                                  .snapshot = of.snapshot,
                                                  .index_symbols = of.index_symbols,
                                                  .building_preamble = !prefix.empty(),
                                                  .preamble_bytes = preamble_bytes});
        if (failure)
            std::rethrow_exception(failure);
        if (ok && (!of.snapshot || snapshot) && (!of.emit || ir) && (provides.empty() || bmi)) {
            facts.inputs = reads.size();
            result.value = std::move(facts);
        } else if (result.diagnostics.empty())
            result.diagnostics.push_back({.path = of.path, .severity = semantics::level::error, .message = "clang did not produce the requested result"});
    }
};
}

namespace compiler {
void opened(session& sink, std::string_view path) {
    if (path != sink.of.path)
        workspaces::observe_source(sink.world, sink.reads, std::string{path});
}
auto load(session& sink, std::string_view path) -> input {
    try {
        const auto kind = sink.fetch(std::string{path});
        return {.kind = kind, .bytes = sink.buffer};
    } catch (...) {
        sink.failure = std::current_exception();
        return {};
    }
}
void diagnose(session& sink, location at, std::uint32_t begin, std::uint32_t end, semantics::level severity, std::string_view message) {
    sink.result.diagnostics.push_back({at.path.empty() ? sink.of.path : std::string{at.path}, at.line, at.column, begin, end, severity, std::string{message}});
}
void reference(session& sink, std::string_view path, std::uint32_t offset) { sink.references[std::string{path}].push_back(offset); }
void define(session& sink, std::string_view linkage, location at) { sink.facts.definitions.push_back({std::string{linkage}, std::string{at.path}, at.offset}); }
void occurrence(session& sink, location at, std::string_view usr, std::string_view name, std::string_view type, std::string_view role) {
    sink.facts.symbols.push_back(
        {std::string{at.path}, at.line, at.column, std::string{usr}, std::string{name}, std::string{type}, std::string{role}, at.offset});
}
auto output_fragments(session& sink) -> fragments& { return sink.ir.emplace(); }
void write(session& sink, product kind, std::string_view bytes) {
    auto& destination = kind == product::snapshot ? sink.snapshot : sink.bmi;
    destination = std::make_shared<const std::string>(bytes);
}

void fragment(fragments& result, std::string_view linkage, std::string_view ir, std::shared_ptr<const encoder> encode) {
    result.parts.push_back({std::string{linkage}, content::hash_of(ir), std::move(encode)});
}
void defines(fragments& result, std::string_view name) { result.parts.back().defines.emplace_back(name); }
void reject(fragments& result, std::string_view message) { result.error = message; }
export auto split(std::string_view bitcode) -> fragments {
    fragments result;
    partition(bitcode, result);
    return result;
}
struct emission {
    cas::blob bytes{};
    std::vector<std::string> externals{};
    std::string error{};
};
void external(emission& result, std::string_view name) { result.externals.emplace_back(name); }
void write(emission& result, product kind, std::string_view data) {
    if (kind == product::object)
        result.bytes = std::make_shared<const std::string>(data);
    else
        result.error = data;
}
export auto start(const workspaces::world& world, translation::unit source) -> session { return session{world, std::move(source)}; }
export auto object(std::string_view bitcode) -> emission {
    emission result;
    generate(bitcode, result);
    return result;
}
export auto write_archive(const std::filesystem::path& path, std::span<const cas::blob> objects) -> std::string {
    const auto members = objects | std::views::transform([](const auto& object) { return std::string_view{*object}; }) | std::ranges::to<std::vector>();
    emission result;
    archive(path.string(), members, result);
    return std::move(result.error);
}
}
