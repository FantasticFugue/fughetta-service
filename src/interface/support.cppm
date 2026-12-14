export module tools:support;
import utility;
import number;
import std;
import json;
import coroutine;
import async;
import meta;
import mcp;
import principal;
import re2;
import configuration;
import syntax;
import pipeline;
import difference;
import kernel;
import durability;
export import :toolbox;
export import :locations;

export namespace tools::surface {
enum class callers : std::uint8_t { any, main_agent };

using source_path = json::described<"Source location: dir/, src/*.cppm, a.cpp, a.cpp:120-180 or a.cpp#parse", std::string>;
using optional_path = json::described<"Source location: dir/, src/*.cppm, a.cpp, a.cpp:120-180 or a.cpp#parse", std::optional<std::string>>;
using writes = json::described<"Writes by the revision that made them: @12, or a range @8..@12", std::string>;

using worldline_name = json::described<"Worldline to work on", std::string>;

struct read_input {
    worldline_name worldline{};
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    source_path path{};
};
struct diagnostic_input {
    worldline_name worldline{};
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    source_path path{};
    json::described<"Generate a native object for the complete source projection", std::optional<bool>> object{};
    json::described<"Link this C++ file with these additional sources and its module imports. Pass [] for this file alone",
                    std::optional<std::vector<std::string>>>
        link{};
};
struct grep_input {
    worldline_name worldline{};
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    json::described<"Regular expression", std::string> pattern{};
    json::described<"Directory, file or glob to search; omit for the whole project", std::optional<std::string>> path{};
};
struct edit_input {
    worldline_name worldline{};
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    source_path path{};
    json::described<"Text to replace; it must occur exactly once in the range path selects unless replace_all is set", std::string> old_string{};
    json::described<"Replacement text", std::string> new_string{};
    json::described<"Replace every occurrence", std::optional<bool>> replace_all{};
    json::described<"Revision returned by read. Independent scopes rebase automatically. On stale_scope read the current scope and reconcile before retrying.",
                    std::int64_t>
        base_revision{};
};
struct write_input {
    worldline_name worldline{};
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    source_path path{};
    json::described<"Complete file content", std::string> content{};
    json::described<"Required when replacing an existing file: the revision used to prepare the complete content.", std::optional<std::int64_t>>
        base_revision{};
};
struct move_input {
    worldline_name worldline{};
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    source_path path{};
    json::described<"Destination path", std::string> to{};
};
struct remove_input {
    worldline_name worldline{};
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    source_path path{};
};

struct query_input {
    worldline_name worldline{};
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    json::described<"Scope whose lock to read", std::optional<std::string>> path{};
};

struct worldlines_input {
    json::described<"Worldline to continue; omit to start from the imported project files", std::optional<std::string>> worldline{};
    injected<supplied::project> project{};
    json::described<"How many worldlines to create, 1 to 16; defaults to 1", std::optional<std::uint32_t>> count{};
};
struct activation_input {
    worldline_name worldline{};
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    writes select{};
};

namespace files {
inline auto absent(std::string_view path) -> tool_error { return {error_code::not_found, std::format("expected {} to exist", path)}; }

inline auto historical() -> tool_error { return {error_code::invalid_argument, "expected the newest revision: historical revisions are read-only"}; }

inline auto join(const std::vector<std::string>& parts, std::string_view separator = ", ") -> std::string {
    return parts | std::views::join_with(separator) | std::ranges::to<std::string>();
}

inline auto is_binary(std::string_view bytes) -> bool {
    return bytes.substr(0, std::min<std::size_t>(bytes.size(), 8192)).find('\0') != std::string_view::npos;
}

inline auto line_bytes(std::string_view text, const locations::location& where) -> std::pair<std::size_t, std::size_t> {
    std::size_t begin = 0;
    for (auto line = std::uint64_t{1}; line < where.first; ++line) {
        const auto next = syntax::next_line(text, begin);
        if (!next)
            locations::refuse(where.spelled(), std::format("start within the {} lines of the file", line));
        begin = *next;
    }
    auto end = begin;
    for (auto line = where.first; line <= where.last && end < text.size(); ++line)
        end = syntax::next_line(text, end).value_or(text.size());
    return {begin, end};
}

inline auto scalar_to_byte(std::string_view text, std::uint64_t target) -> std::size_t {
    std::uint64_t scalars = 0;
    std::size_t i = 0;
    while (i < text.size() && scalars < target) {
        ++i;
        while (i < text.size() && (static_cast<unsigned char>(text[i]) & 0xc0) == 0x80)
            ++i;
        ++scalars;
    }
    return i;
}

inline auto locate_symbol_bytes(std::string_view path, std::string_view text, std::string_view name, const workspaces::document& document)
    -> std::pair<std::size_t, std::size_t> {
    if (!syntax::supports(path))
        throw tool_error(error_code::not_found, std::format("expected {} to have syntax scopes", path));
    const auto parsed = document.outline();
    std::vector<syntax::scope> matches;
    for (const auto& d : parsed.scopes)
        if (d.name == name || d.id == name)
            matches.push_back(d);
    if (matches.empty())
        throw absent(std::format("{}#{}", path, name));
    if (matches.size() > 1)
        throw tool_error(error_code::ambiguous_symbol, std::format("expected {}#{} to match one declaration, not {}", path, name, matches.size()));
    return {scalar_to_byte(text, matches.front().begin), scalar_to_byte(text, matches.front().end)};
}

using inspection::diagnostic;
using inspection::report;

inline auto incomplete_diagnostics(std::string_view path, std::span<const workspaces::incomplete_write> writes) -> std::vector<files::diagnostic> {
    std::vector<files::diagnostic> out;
    for (const auto& write : writes)
        for (const auto& [begin, end] : write.errors)
            out.push_back({.path = std::string{path},
                           .begin = begin,
                           .end = end,
                           .code = "incomplete_write",
                           .severity = semantics::level::warning,
                           .message = std::format("write {} is syntactically incomplete here; verification reads the file without it until it is completed",
                                                  write.revision)});
    return out;
}

template <class fn> auto execute(services& s, std::string_view action, fn work) -> coroutine::task<std::invoke_result_t<fn&>> {
    auto& graph = (co_await s.evaluations()).get();
    using result_type = std::invoke_result_t<fn&>;
    if constexpr (std::is_void_v<result_type>) {
        co_await graph.perform(s.io, action, {}, [&] { work(); });
    } else {
        std::optional<result_type> result;
        co_await graph.perform(s.io, action, {}, [&] { result.emplace(work()); });
        co_return std::move(*result);
    }
}

inline auto session_world(services& s, const mcp::call_context& ctx, std::string project) -> coroutine::task<workspaces::world> {
    auto world =
        co_await execute(s, "edit.snapshot", [&] { return workspaces::world{s.workspace(project, ctx.worldline), s.disk_pool, ctx.revision, ctx.agent}; });
    world.compilation.compiler = s.registry.compiler_runs;
#ifdef FUGHETTA_LIMITS
    world.compilation.limit = s.config.current()->limits.max_compiler_runs_per_minute;
#endif
    s.registry.agents.track(project, ctx.agent, world.observer());
    co_return world;
}

inline auto analyze(services& s, mcp::call_context context, const diagnostic_input& in, std::vector<pipeline::task> tasks = {}) -> coroutine::task<report> {
    const auto& path = in.path.value();
    const auto& link = in.link.value();
    auto where = locations::parse(path);
    if (where.kind == locations::form::directory || where.kind == locations::form::glob)
        throw tool_error(error_code::invalid_argument, "expected one source file for diagnostics");
    auto world = co_await session_world(s, context, context.project);
    if (context.revision)
        world = world.unobserved();
    auto& graph = (co_await s.evaluations()).get();
    const auto projection = co_await graph.template demand<workspaces::edit::complete>(s.io, world, where.path);
    if (!projection->value)
        throw absent(where.path);
    report out{.revision = world.revision()};
    out.diagnostics =
        co_await execute(s, "edit.incomplete", [&] { return incomplete_diagnostics(where.path, world.incomplete(**projection->value, context.agent)); });
    inspection::request query{.language = syntax::language_of(where.path), .path = std::move(where.path), .object = in.object.value().value_or(false)};
    query.tasks = std::move(tasks);
    if (where.kind == locations::form::symbol)
        query.selection = std::move(where.symbol);
    else if (where.kind == locations::form::lines)
        query.selection = inspection::lines{where.first, where.last};
    if (!evaluator::available(query)) {
        if (query.object || link || query.selecting() || !query.tasks.empty())
            out.diagnostics.push_back(
                {.path = query.path, .code = "unavailable", .severity = semantics::level::error, .message = "no semantic frontend for this source"});
        co_return out;
    }
    if (link) {
        auto& paths = query.link.emplace();
        paths.reserve(link->size() + 1);
        paths.push_back(query.path);
        for (const auto& name : *link) {
            auto source = locations::parse(name);
            if (source.kind != locations::form::file || syntax::language_of(source.path) != query.language)
                throw tool_error(error_code::invalid_argument, "link inputs must belong to the same language");
            paths.push_back(std::move(source.path));
        }
    }
    if (!world.observer().empty()) {
        auto job = graph.subscribe(world);
        const auto cancel = [&]() noexcept { job.stop->request_stop(); };
        execution::stop_callback_for_t<coroutine::stop_token, decltype(cancel)> link{co_await coroutine::current_token, cancel};
        if (!co_await coroutine::under(job.stop->get_token(), graph.inspect(s.io, world, std::move(query), out)))
            co_await coroutine::stop;
    } else
        co_await graph.inspect(s.io, world, std::move(query), out);
    if (!out.diagnostics.empty())
        co_await execute(s, "edit.blame", [&] {
            for (auto& d : out.diagnostics)
                if (d.code != "incomplete_write" && d.end > d.begin && !std::filesystem::path{d.path}.is_absolute() && world.complete(d.path))
                    for (const auto& write : world.blame(d.path, d.begin, d.end))
                        d.writes.push_back({write.revision, write.handle});
        });
    co_return out;
}

inline auto diagnostic_text(const files::report& report) -> std::string {
    std::string text = std::format("@{}\n", report.revision);
    for (const auto& d : report.diagnostics) {
        text += std::format("{} [{}..{}] {} {}: {}", d.path, d.begin, d.end, json::enum_spelling(d.severity), d.code, d.message);
        for (const auto& write : d.writes) {
            text += std::format(" @{}", write.revision);
            if (!write.author.empty())
                text += " by " + write.author;
        }
        text += '\n';
    }
    for (const auto& item : report.symbols)
        text += std::format("{}:{}:{} {} {} {}\n", item.path, item.line, item.column, item.role, item.name, item.type);
    if (report.executable)
        text += "Executable linked and stored.\n";
    else if (report.object)
        text += "Native object stored.\n";
    text +=
        report.scope == "incomplete_writes" ? "Checked incomplete writes by this agent.\n" : "Checked incomplete writes and the complete source projection.\n";
    return text;
}

struct change_output {
    std::string revision = "local";
    std::string path{};
    std::vector<std::string> changed_lines{};
    std::string reach = "local";
    std::vector<std::uint64_t> syntax_errors{};
    std::vector<workspaces::incomplete_write> incomplete{};
    std::vector<std::string> scope_overlaps{};
    std::vector<pipeline::broken_reader> contract_conflicts{};
    std::optional<std::string> analysis_error{};
    bool replayed{};
};

inline auto present_overlaps(std::span<const std::string> overlaps) -> std::string {
    std::string text;
    for (const auto& overlap : overlaps)
        text += "scope overlap: " + overlap;
    return text;
}

inline auto present_conflicts(std::span<const pipeline::broken_reader> conflicts) -> std::string {
    std::string text;
    for (const auto& broken : conflicts) {
        text += std::format("contract conflict: {} changed {} after {} read it\n", broken.contract.module, broken.contract.name, broken.observer);
        if (!broken.current.empty())
            text += broken.current + "\n";
    }
    return text;
}

inline auto present_change(const change_output& out) -> std::string {
    auto text = std::format("{} {}\n", out.revision, out.path);
    for (const auto& line : out.changed_lines)
        text += line + '\n';
    if (!out.syntax_errors.empty()) {
        text += "syntax errors on lines:";
        for (auto ln : out.syntax_errors)
            text += std::format(" {}", ln);
        text += '\n';
    }
    for (const auto& write : out.incomplete)
        for (const auto& [begin, end] : write.errors)
            text += std::format("write {} is incomplete at bytes [{}..{}]; verification reads the file without it until it is completed\n", write.revision,
                                begin, end);
    if (out.analysis_error)
        text += "Committed. Analysis unavailable. " + *out.analysis_error + "\n";
    return text + present_overlaps(out.scope_overlaps) + present_conflicts(out.contract_conflicts);
}

template <class output_type>
auto begin_change(workspaces::workspace& view, workspaces::workspace::access& lock, const mcp::call_context& ctx) -> std::optional<output_type> {
    auto prior = lock.begin(ctx.agent, ctx.operation, ctx.request);
    if (!prior)
        return {};
    lock.unlock();
    output_type out;
    if (auto result = view.response(*prior))
        out = json::read<output_type>(result->response).value();
    else {
        out.revision = std::to_string(prior->after);
        out.analysis_error = "The operation committed but its response is not available";
    }
    out.replayed = true;
    return out;
}

template <class output_type>
auto analyze_change(services& s, mcp::call_context ctx, output_type out, std::vector<std::string> paths = {}, bool subtree = false)
    -> coroutine::task<output_type> {
    if (out.replayed)
        co_return out;
    if constexpr (std::same_as<output_type, change_output>)
        paths.push_back(out.path);
    if ((!ctx.agent.empty() || std::same_as<output_type, change_output>) && !paths.empty())
        try {
            ctx.revision = util::parse_number<std::int64_t>(out.revision).value();
            const auto world = co_await session_world(s, ctx, ctx.project);
            auto& graph = (co_await s.evaluations()).get();
            if constexpr (std::same_as<output_type, change_output>) {
                if (!subtree && syntax::supports(out.path)) {
                    const auto parsed = co_await graph.template demand<workspaces::edit::parse>(s.io, world, out.path);
                    if (!parsed->value)
                        throw std::runtime_error(std::format("expected {} to parse: {}", out.path, parsed->diagnostics.front()));
                    if (!parsed->value->errors.empty()) {
                        out.syntax_errors = co_await execute(s, "edit.error_lines", [&] { return parsed->value->visible->errors(); });
                        const auto projected = co_await graph.template demand<workspaces::edit::complete>(s.io, world, out.path);
                        out.incomplete = world.incomplete(**projected->value, ctx.agent);
                    }
                }
            }
            if (!ctx.agent.empty()) {
                auto conflicts = co_await coroutine::stop_point(graph.conflicts(s.io, world, paths, subtree));
                if (conflicts)
                    out.contract_conflicts = std::move(*conflicts);
                else
                    out.analysis_error = "Conflict analysis cancelled";
            }
        } catch (const std::exception& e) {
            out.analysis_error = e.what();
        }
    if (!ctx.operation.empty()) {
        try {
            co_await execute(s, "edit.response", [&] { s.workspace(ctx.project, ctx.worldline)->respond(ctx.agent, ctx.operation, json::write(out)); });
        } catch (const std::exception& e) {
            out.analysis_error = std::format("{}Failed to save operation response: {}", out.analysis_error.value_or(""), e.what());
        }
    }
    co_return out;
}

inline auto describe_diff(std::string_view path, const workspaces::document& before, std::int64_t revision, std::span<const syntax::replacement> edits)
    -> change_output {
    change_output out{.revision = std::to_string(revision), .path = std::string{path}};
    auto udiff = before.diff(edits, path);
    std::string_view view = udiff;
    while (!view.empty() && out.changed_lines.size() < 200) {
        const auto next = syntax::next_line(view, 0);
        auto row = view.substr(0, next.value_or(view.size()));
        while (row.ends_with('\n') || row.ends_with('\r'))
            row.remove_suffix(1);
        out.changed_lines.emplace_back(row);
        if (!next)
            break;
        view.remove_prefix(*next);
    }
    return out;
}

inline auto committed_change(const std::string& path, const workspaces::document& before, std::int64_t revision, std::span<const syntax::replacement> edits)
    -> change_output {
    try {
        return describe_diff(path, before, revision, edits);
    } catch (const std::exception& e) {
        return {.revision = std::to_string(revision), .path = path, .analysis_error = e.what()};
    }
}

inline auto ago(std::int64_t then) -> std::string {
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const auto seconds = std::max<std::int64_t>(0, now - then);
    if (seconds < 120)
        return std::format("{} seconds ago", seconds);
    if (seconds < 7200)
        return std::format("{} minutes ago", seconds / 60);
    if (seconds < 172800)
        return std::format("{} hours ago", seconds / 3600);
    return std::format("{} days ago", seconds / 86400);
}

inline auto scope_label(const workspaces::entity& at, const workspaces::document& document) -> std::string {
    const std::string_view path = at.module;
    const auto text = document.text();
    const auto placed = document.fragments(at.name);
    if (at.name == workspaces::entity::root || placed.empty())
        return std::string{path};
    const auto [first, second] = placed.front();
    if (syntax::supports(path)) {
        const auto parsed = document.outline();
        std::optional<std::string> best;
        auto best_size = text.size() + 1;
        for (const auto& d : parsed.scopes) {
            if (d.name.empty())
                continue;
            const auto begin = scalar_to_byte(text, d.begin), end = scalar_to_byte(text, d.end);
            if (begin <= first && second <= end && end - begin < best_size) {
                best = d.name;
                best_size = end - begin;
            }
        }
        if (best) {
            std::size_t named = 0;
            for (const auto& d : parsed.scopes)
                named += d.name == *best ? 1 : 0;
            if (named == 1)
                return std::format("{}#{}", path, *best);
        }
    }
    return std::format("{}:{}-{}", path, syntax::line_of(text, first), syntax::line_of(text, second > first ? second - 1 : first));
}

inline auto numbered(std::string_view text, std::size_t first, std::size_t second, std::uint64_t most = 80) -> std::string {
    std::string out;
    auto line = syntax::line_of(text, first);
    auto at = text.rfind('\n', first == 0 ? 0 : first - 1);
    at = first == 0 || at == text.npos ? 0 : at + 1;
    for (std::uint64_t shown = 0; at < text.size() && at < std::max(second, first + 1); ++line, ++shown) {
        if (shown == most) {
            out += "...\n";
            break;
        }
        const auto next = syntax::next_line(text, at).value_or(text.size());
        auto row = text.substr(at, next - at);
        while (row.ends_with('\n') || row.ends_with('\r'))
            row.remove_suffix(1);
        out += std::format("{}\t{}\n", line, row);
        at = next;
    }
    return out;
}

inline auto writer_report(services& s, std::string_view project, workspaces::workspace& view, const workspaces::held_scope& held) -> std::string {
    const auto document = view.parsed(view.snapshot(), held.scope.module);
    const auto wrote = std::chrono::sys_seconds{std::chrono::seconds{held.at}};
    auto text = std::format("{} was last written by {} at @{}, {} ({:%Y-%m-%d %H:%M} UTC).\n", scope_label(held.scope, *document), held.handle, held.revision,
                            ago(held.at), wrote);
    if (const auto seen = s.registry.agents.of(project, held.handle)) {
        text += std::format("Writer: last call {}; ", ago(seen->last_call));
        text += seen->open.empty() ? std::string{"no open call"} : "open calls: " + join(seen->open);
    } else
        text += "Writer: no call since the service started";
    text += ".\n";
    if (!held.prompt.empty()) {
        auto prompt = std::string_view{held.prompt}.substr(0, scalar_to_byte(held.prompt, 400));
        text += std::format("Prompt behind that write: {}{}\n", prompt, prompt.size() < held.prompt.size() ? "..." : "");
    }
    return text;
}

inline auto overlapped(services& s, std::string_view project, workspaces::workspace& view, std::string_view handle, std::vector<workspaces::held_scope> held)
    -> std::vector<std::string> {
    std::erase_if(held, [&](const auto& h) { return h.handle == handle || s.registry.agents.gone(project, h.handle, s.idle_timeout()); });
    std::vector<std::string> out;
    for (const auto& h : held | std::views::take(4))
        out.push_back(writer_report(s, project, view, h));
    if (held.size() > 4)
        out.push_back(std::format("... and {} more scopes last written by other handles.\n", held.size() - 4));
    return out;
}

inline auto blocked(services& s, std::string_view project, workspaces::workspace& view, std::string_view handle, std::string_view spelled, std::int64_t base,
                    std::int64_t by) -> tool_error {
    if (by == workspaces::workspace::busy)
        return tool_error(error_code::conflict, std::format("expected no other call writing {}: retry", spelled));
    auto text = std::format("expected {} unchanged since revision {}: revision {} changed it (current revision {}); read it again before writing\n", spelled,
                            base, by, view.revision());
    const auto& change = view.change_at(by);
    if (change.kind == workspaces::change_kind::write) {
        auto theirs = view.held_in(change.path);
        std::erase_if(theirs, [&](const workspaces::held_scope& h) { return h.revision < by || h.handle == handle; });
        for (const auto& h : theirs | std::views::take(4)) {
            text += writer_report(s, project, view, h);
            text += "Current content:\n";
            const auto document = view.parsed(view.snapshot(), h.scope.module);
            for (const auto& [first, second] : document->fragments(h.scope.name))
                text += numbered(document->text(), first, second);
        }
    }
    return tool_error(error_code::stale_scope, std::move(text));
}

inline auto author_of(services& s, std::string_view project, std::string_view handle) -> workspaces::author {
    return {std::string{handle}, s.registry.agents.prompt(project, handle)};
}
}
}
