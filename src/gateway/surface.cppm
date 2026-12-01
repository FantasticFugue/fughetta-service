export module tools:surface;
import utility;
import std;
import json;
import coroutine;
import meta;
import mcp;
import world;

export import :analysis;
export import :locations;
import nodes;
import configuration;
import syntax;
import difference;
import mnemonic;

// The tool surface every agent sees: twenty tools with flat, strict arguments. A tool that the service does not answer yet stays out
// of the tool list, and a call to it refuses with not_implemented and names the tool that answers in the meantime; each one is
// connected, and its interim tool removed, by the stage that replaces it.
export namespace tools::surface {
inline constexpr mcp::tool_annotations execution_annotations{
    .readOnlyHint = false, .destructiveHint = true, .idempotentHint = false, .openWorldHint = true, .title = "Run project code"};

// Who may call a tool. A child agent's handle names its parent; the plugin hides main-agent tools from children, and the service
// refuses them too.
enum class callers : std::uint8_t { any, main_agent };

template <meta::fixed_string Name, meta::fixed_string Description, class Input, meta::fixed_string Interim, const mcp::tool_annotations* Annotations,
          callers Callers = callers::any>
struct pending : tool<Name, Description, Annotations> {
    using input = Input;
    struct output {};
    static constexpr bool main_agent_only = Callers == callers::main_agent;
    static constexpr bool listed = false;
    static auto run(services&, mcp::call_context, input, mcp::notifier&, const worlds::actor&) -> coroutine::task<output> {
        throw tool_error("not_implemented", std::format("{} is not connected yet. {}", Name.view(), Interim.view()));
        co_return {};
    }
};

using source_path = json::described<"Source location: dir/, src/*.cppm, a.cpp, a.cpp:120-180 or a.cpp#parse", std::string>;
using optional_path = json::described<"Source location: dir/, src/*.cppm, a.cpp, a.cpp:120-180 or a.cpp#parse", std::optional<std::string>>;
using contributions = json::described<"Contributions: @12, @8..@12, a direction name or a handle name", std::string>;
using optional_contributions = json::described<"Contributions: @12, @8..@12, a direction name or a handle name", std::optional<std::string>>;
using direction = json::described<"Direction name; omit for the main line", std::optional<std::string>>;
using configuration_name = json::described<"Build configuration; omit for the default", std::optional<std::string>>;
using job_name = json::described<"Job name returned by run", std::string>;
using optional_job = json::described<"Job name returned by run", std::optional<std::string>>;

struct read_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    source_path path{};
};
struct grep_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    json::described<"Regular expression", std::string> pattern{};
    json::described<"Directory, file or glob to search; omit for the whole project", std::optional<std::string>> path{};
};
struct edit_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    source_path path{};
    json::described<"Text to replace; it must occur exactly once in the range path selects unless replace_all is set", std::string> old_string{};
    json::described<"Replacement text", std::string> new_string{};
    json::described<"Replace every occurrence", std::optional<bool>> replace_all{};
};
struct write_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    source_path path{};
    json::described<"Complete file content", std::string> content{};
};
struct move_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    source_path path{};
    json::described<"Destination path", std::string> to{};
};
struct remove_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    source_path path{};
};

struct run_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    json::described<"Operation, task, task.output or run configuration", std::string> target{};
    configuration_name configuration{};
    json::described<"Build targets, if the task accepts them", std::optional<std::vector<std::string>>> targets{};
    json::described<"Test filter, if the task accepts one", std::optional<std::string>> filter{};
    json::described<"Test labels, if the task accepts them", std::optional<std::string>> labels{};
    json::described<"Arguments passed to the task", std::optional<std::vector<std::string>>> args{};
    json::described<"Environment variables for the task", std::optional<std::map<std::string, std::string, std::less<>>>> env{};
};
struct wait_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    optional_job job{};
    json::described<"Locked scope to wait for, instead of a job", std::optional<std::string>> path{};
};
struct query_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    optional_job job{};
    json::described<"Scope whose lock to read", std::optional<std::string>> path{};
    json::described<"Output of the job to fetch", std::optional<std::string>> output{};
};
struct cancel_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    job_name job{};
};
struct configurations_input {
    injected<supplied::project> project{};
    json::described<"Build configuration to describe; omit to list every configuration", std::optional<std::string>> configuration{};
    json::described<"Operation, task, builder or run configuration to describe", std::optional<std::string>> target{};
};

struct symbol_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    source_path path{};
};
struct usages_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    source_path path{};
    json::described<"Dependency kind; omit for every kind", std::optional<json::literal<"references", "calls", "overrides", "binds", "emits">>> kind{};
    json::described<"callers (the default) or callees", std::optional<json::literal<"callers", "callees">>> direction{};
    json::described<"Hops to follow; defaults to 1", std::optional<std::uint32_t>> depth{};
};
struct impact_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    json::described<"Changed location; omit for every write of this handle", std::optional<std::string>> path{};
};

struct diff_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    contributions select{};
    optional_path path{};
};
struct activation_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    contributions select{};
    direction in{};
};
struct history_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    optional_contributions select{};
    json::described<"Only contributions that touch this location", std::optional<std::string>> path{};
};
struct fork_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    json::described<"Name of the new direction", std::string> in{};
    json::described<"Contributions the direction starts with, such as another direction; omit to start empty", std::optional<std::string>> select{};
};
struct configure_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    json::described<"Build configuration; created when it does not exist", std::string> configuration{};
    json::described<"Task, operation, builder or run configuration to define", std::string> target{};
    json::described<"Definition; omit to delete the target", std::optional<json::value>> value{};
};

// Source tools. Each answers with the revision it read or wrote on its first line.
namespace files {
inline auto join(const std::vector<std::string>& parts, std::string_view separator = ", ") -> std::string {
    std::string out;
    for (const auto& part : parts) {
        if (!out.empty())
            out += separator;
        out += part;
    }
    return out;
}

// Lines of `text` numbered from `first`, one `number<TAB>line` per line.
inline auto numbered(std::string_view text, std::uint64_t first) -> std::string {
    std::string out;
    for (auto line = first; !text.empty(); ++line) {
        const auto next = syntax::next_line(text, 0);
        auto row = text.substr(0, next.value_or(text.size()));
        while (row.ends_with('\n') || row.ends_with('\r'))
            row.remove_suffix(1);
        out += std::format("{}\t{}\n", line, row);
        if (!next)
            break;
        text.remove_prefix(*next);
    }
    return out;
}

// The bytes [begin, end) of lines first to last, the last line's line break included.
inline auto line_bytes(std::string_view text, const locations::location& where) -> std::pair<std::size_t, std::size_t> {
    std::size_t begin = 0;
    for (auto line = std::uint64_t{1}; line < where.first; ++line) {
        const auto next = syntax::next_line(text, begin);
        if (!next)
            locations::refuse(where.spelled(), std::format("the file has {} lines", line));
        begin = *next;
    }
    auto end = begin;
    for (auto line = where.first; line <= where.last && end < text.size(); ++line)
        end = syntax::next_line(text, end).value_or(text.size());
    return {begin, end};
}

// Every path and directory of the project, to suggest when a path is missing.
inline auto missing(services& s, const std::string& project, std::string wanted, const worlds::actor& actor) -> coroutine::task<tool_error> {
    auto tree = co_await selected(s, project, "main", "", actor);
    std::set<std::string, std::less<>> known;
    for (const auto& file : tree.files) {
        known.insert(file.path);
        for (auto slash = file.path.find('/'); slash != std::string::npos; slash = file.path.find('/', slash + 1))
            known.insert(file.path.substr(0, slash + 1));
    }
    const auto near = locations::nearby({known.begin(), known.end()}, wanted);
    co_return tool_error("not_found", near.empty() ? wanted + " does not exist" : std::format("{} does not exist. Nearby: {}", wanted, join(near)));
}

inline auto absent(const tool_error& e) -> bool { return e.code == nodes::code::missing_objects || e.code == "not_found"; }

// The public codes of a scope that cannot be resolved.
[[noreturn]] inline void scope_failure(const tool_error& e) {
    if (e.code == "scope_ambiguous")
        throw tool_error("ambiguous_symbol", e.what());
    // A file without named scopes has no scope of that name either.
    if (e.code == "symbol_not_found" || e.code == "scope_not_found" || e.code == "no_syntax_scopes")
        throw tool_error("not_found", e.what());
    throw e;
}

// The scalar range of path#name at a revision; empty for the current one.
inline auto locate(services& s, const std::string& project, const locations::location& where, const std::string& revision, const worlds::actor& actor)
    -> coroutine::task<semantic::place> {
    const auto scope = where.scope_ref();
    std::optional<nodes::node_reply> scopes;
    try {
        scopes = co_await node_call(s, project, {.action = "scope_locate", .revision = revision, .scope_refs = {scope}}, actor, true);
    } catch (const tool_error& e) {
        scope_failure(e);
    }
    const auto found = scopes->located.find(scope);
    if (found == scopes->located.end())
        throw tool_error("not_found", scope + " does not exist");
    co_return found->second;
}

inline auto head_revision(services& s, const std::string& project, const worlds::actor& actor) -> coroutine::task<std::string> {
    co_return (co_await node_call(s, project, {.action = "head"}, actor, true)).version;
}

inline auto read_file(services& s, const std::string& project, const std::string& revision, const std::string& path, const worlds::actor& actor)
    -> coroutine::task<std::optional<nodes::file_view>> {
    auto files = co_await node_call(s, project, {.action = "read", .revision = revision, .target = path}, actor, true);
    const auto file = std::ranges::find(files.files, path, &nodes::file_view::path);
    if (file == files.files.end())
        co_return std::nullopt;
    co_return std::move(*file);
}

// What a write returns: the lines it changed, how far the change reaches and the file's syntax errors afterwards.
struct change_output {
    std::string revision, path;
    std::vector<std::string> changed{};
    std::optional<std::string> reach{};
    std::vector<std::uint64_t> syntax_errors{};
    std::optional<std::uint64_t> replacements{}, files{};
    std::optional<std::vector<std::string>> conflicts{};
    std::optional<bool> replayed{}, no_changes{};
};

inline auto present_change(const change_output& out) -> std::string {
    auto text = std::format("{} {}", out.revision, out.path);
    if (out.no_changes.value_or(false))
        text += " unchanged";
    if (out.replacements)
        text += std::format(", {} replacements", *out.replacements);
    if (out.files)
        text += std::format(", {} files", *out.files);
    if (out.replayed.value_or(false))
        text += " (retry; first outcome)";
    text += '\n';
    if (!out.changed.empty())
        text += "changed: " + join(out.changed) + '\n';
    if (out.reach)
        text += "reach: " + *out.reach + '\n';
    if (!out.syntax_errors.empty()) {
        std::vector<std::string> lines;
        for (const auto line : out.syntax_errors)
            lines.push_back(std::format("{}:{}", out.path, line));
        text += "syntax errors: " + join(lines) + '\n';
    }
    if (out.conflicts && !out.conflicts->empty())
        text += "conflicts: " + join(*out.conflicts) + '\n';
    return text;
}

// Describe a batch receipt for `path`.
inline auto describe(services& s, const std::string& project, source_operations::output receipt, std::string path, const worlds::actor& actor)
    -> coroutine::task<change_output> {
    change_output out{.revision = receipt.version.value_or(""),
                      .path = std::move(path),
                      .reach = std::move(receipt.reach),
                      .conflicts = std::move(receipt.conflicts),
                      .replayed = receipt.replayed,
                      .no_changes = receipt.no_changes};
    if (!receipt.base_version || !receipt.version)
        co_return out;
    const auto before = co_await read_file(s, project, *receipt.base_version, out.path, actor);
    const auto after = co_await read_file(s, project, *receipt.version, out.path, actor);
    if (!after || after->kind != content::kind::text)
        co_return out;
    for (const auto& range : difference::changed_lines(before && before->kind == content::kind::text ? std::string_view{before->text} : "", after->text))
        out.changed.push_back(range.end == range.first       ? std::format("lines removed before {}", range.first)
                              : range.end == range.first + 1 ? std::format("{}:{}", out.path, range.first)
                                                             : std::format("{}:{}-{}", out.path, range.first, range.end - 1));
    out.syntax_errors = syntax::error_lines(out.path, after->text);
    co_return out;
}

// The digest a file tool call records with its batch: the tool and the arguments the model gave, without the supplied fields.
template <class Input> auto call_digest(std::string_view tool, const Input& in) -> std::string {
    return content::hash_of(std::string{tool} + '\n' + json::write(in)).str();
}

// A retried file tool call answers from the receipt of its first run: deriving the batch again on the current revision would find
// other text, or none.
template <class Input>
auto replayed(services& s, mcp::call_context context, std::string_view tool, const Input& in, std::string path, mcp::notifier& note, const worlds::actor& actor)
    -> coroutine::task<std::optional<change_output>> {
    std::optional<source_operations::output> receipt;
    try {
        receipt = co_await source_operations::run(
            s, context, {.project = in.project.value(), .action = "receipt", .operation_id = in.operation_id.value(), .input_digest = call_digest(tool, in)},
            note, actor);
    } catch (const tool_error& e) {
        if (e.code != nodes::code::outcome_unknown)
            throw;
    }
    if (!receipt)
        co_return std::nullopt;
    co_return co_await describe(s, in.project.value(), std::move(*receipt), std::move(path), actor);
}

// Apply `changes` from `observed` and describe the result for `path`.
template <class Input>
auto apply(services& s, mcp::call_context context, std::string_view tool, const Input& in, std::string observed, std::vector<change> changes,
           mcp::notifier& note, const worlds::actor& actor, std::string path) -> coroutine::task<change_output> {
    const auto& project = in.project.value();
    const auto& handle = in.handle.value();
    std::optional<source_operations::output> written;
    std::optional<tool_error> overlap;
    try {
        written = co_await source_operations::run(s, context,
                                                  {.project = project,
                                                   .action = "apply",
                                                   .session = handle,
                                                   .observed = std::move(observed),
                                                   .operation_id = in.operation_id.value(),
                                                   .changes = std::move(changes),
                                                   .tool = std::string{tool},
                                                   .input_digest = call_digest(tool, in)},
                                                  note, actor);
    } catch (const tool_error& e) {
        // Concurrent characters name their kind of overlap: text_overlap or delete_change.
        if (e.code != "source_conflict" || !e.conflict_source || e.conflict_source->ranges.empty() || !e.conflict_source->ranges.front().type)
            throw;
        overlap = e;
    }
    if (overlap) {
        const auto& first = overlap->conflict_source->ranges.front();
        std::vector<std::string> places;
        for (const auto& range : overlap->conflict_source->ranges)
            places.push_back(range.start_line ? std::format("{}:{}", range.range.path, range.start_line) : range.range.path);
        throw tool_error(*first.type, std::format("concurrent changes overlap this write at {}; read it again and retry", join(places)),
                         std::move(overlap->conflict_source));
    }
    co_return co_await describe(s, project, std::move(*written), std::move(path), actor);
}

// The closest text to `wanted` in a window: the line most like its first line, with as many lines as it has.
inline auto closest(std::string_view window, std::string_view wanted) -> std::string {
    const auto first = wanted.substr(0, wanted.find_first_of("\r\n"));
    const auto trimmed = [](std::string_view line) {
        const auto begin = line.find_first_not_of(" \t");
        return begin == std::string_view::npos ? std::string_view{} : line.substr(begin, line.find_last_not_of(" \t\r") + 1 - begin);
    };
    const auto key = trimmed(first);
    std::size_t best = std::string_view::npos, best_score = std::numeric_limits<std::size_t>::max();
    for (std::size_t at = 0; at < window.size();) {
        const auto next = syntax::next_line(window, at);
        const auto line = trimmed(window.substr(at, window.find_first_of("\r\n", at) - at));
        if (!line.empty()) {
            const auto score = mnemonic::distance(line.substr(0, 200), key.substr(0, 200));
            if (score < best_score) {
                best_score = score;
                best = at;
            }
        }
        if (!next)
            break;
        at = *next;
    }
    if (best == std::string_view::npos)
        return {};
    auto end = best;
    auto count = std::uint64_t{1};
    for (auto next = syntax::next_line(wanted, 0); next && *next < wanted.size(); next = syntax::next_line(wanted, *next))
        ++count;
    while (count-- > 0 && end < window.size())
        end = syntax::next_line(window, end).value_or(window.size());
    return std::string{window.substr(best, end - best)};
}
} // namespace files

struct read : tool<"read",
                   "Read a file as numbered lines, list a directory, read lines a.cpp:120-180 or the definition a.cpp#name. "
                   "Long files are cut at the response budget with the path of the next part.",
                   &read_only_annotations> {
    using input = read_input;
    struct output {
        std::string revision, path;
        std::optional<std::string> text{};
        std::optional<std::uint64_t> total_lines{};
        std::optional<std::string> next{};
        std::optional<std::vector<std::string>> entries{};
        std::optional<std::uint64_t> more{}, binary_bytes{};
        std::optional<std::string> unchanged_since{};
        // A line longer than the whole budget, of which only the start is shown.
        std::optional<std::uint64_t> cut_line{};
    };

    static auto present(const output& out) -> std::string {
        auto text = std::format("{} {}", out.revision, out.path);
        if (out.unchanged_since)
            return text + " unchanged since " + *out.unchanged_since + '\n';
        if (out.binary_bytes)
            return text + std::format(": binary, {} bytes\n", *out.binary_bytes);
        text += '\n';
        if (out.entries)
            for (const auto& entry : *out.entries)
                text += entry + '\n';
        if (out.more)
            text += std::format("... {} more; narrow path\n", *out.more);
        if (out.text)
            text += *out.text;
        if (out.cut_line)
            text += std::format("\n... line {} is longer than the read budget and shows only its start; grep it for the rest\n", *out.cut_line);
        if (out.next)
            text += std::format("... {} lines in all; next: {}\n", out.total_lines.value_or(0), *out.next);
        return text;
    }

    static auto listing(services& s, const std::string& project, const locations::location& where, const worlds::actor& actor) -> coroutine::task<output> {
        const auto limit = config::resolve(*s.snapshot(), project).limits.list_max_entries;
        auto tree = co_await selected(s, project, "main", "", actor);
        std::set<std::string, std::less<>> entries;
        const auto prefix = where.path.empty() ? std::string{} : where.path + '/';
        for (const auto& file : tree.files) {
            if (!where.covers(file.path))
                continue;
            if (const auto slash = file.path.find('/', prefix.size()); where.kind == locations::form::directory && slash != std::string::npos)
                entries.insert(file.path.substr(prefix.size(), slash + 1 - prefix.size()));
            else
                entries.insert(where.kind == locations::form::directory ? file.path.substr(prefix.size()) : file.path);
        }
        if (entries.empty() && !(where.kind == locations::form::directory && where.path.empty())) {
            if (where.kind == locations::form::glob)
                throw tool_error("not_found", "no file matches " + where.path);
            throw co_await files::missing(s, project, where.spelled(), actor);
        }
        output out{.revision = revision_name(tree.labels.get().revision_name, tree.version), .path = where.spelled()};
        out.entries.emplace();
        for (const auto& entry : entries | std::views::take(limit))
            out.entries->push_back(entry);
        if (entries.size() > limit)
            out.more = entries.size() - limit;
        co_return out;
    }

    static auto run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
        const auto where = locations::parse(in.path.value());
        const auto& project = in.project.value();
        const auto& handle = in.handle.value();
        if (where.kind == locations::form::directory || where.kind == locations::form::glob)
            co_return co_await listing(s, project, where, actor);
        std::uint64_t first = where.first, last = where.last;
        // A symbol's range, its lines and its text all come from one revision.
        std::optional<std::string> pinned;
        if (where.kind == locations::form::symbol) {
            pinned = co_await files::head_revision(s, project, actor);
            const auto place = co_await files::locate(s, project, where, *pinned, actor);
            const auto file = co_await files::read_file(s, project, *pinned, place.path, actor);
            if (!file || file->kind != content::kind::text)
                throw tool_error("not_found", where.spelled() + " has no text definition");
            const std::string_view text = file->text;
            const auto begin = byte_of(text, place.begin), end = byte_of(text, place.end);
            first = syntax::line_of(text, begin);
            last = syntax::line_of(text, end > begin ? end - 1 : begin);
        }
        // A whole file this handle read before and that has not changed since answers in one line.
        std::optional<std::string> known_digest, since;
        if (where.kind == locations::form::file && !handle.empty()) {
            auto stored = co_await node_call(s, project, {.action = "session_observations", .session = handle, .symbols = {where.path}}, actor);
            if (const auto file = std::ranges::find(stored.files, where.path, &nodes::file_view::path); file != stored.files.end())
                for (const auto& observation : stored.coordination.get().observations)
                    if (observation.file == file->id && observation.current) {
                        known_digest = file->digest;
                        since = (co_await node_call(s, project, {.action = "head", .revision = observation.version}, actor, true)).labels.get().revision_name;
                        break;
                    }
        }
        std::optional<source_operations::output> r;
        bool gone = false;
        try {
            r = co_await source_operations::run(s, context,
                                                {.project = project,
                                                 .action = "source_read",
                                                 .session = handle,
                                                 .version = pinned,
                                                 .known_digest = known_digest,
                                                 .path = where.path,
                                                 .start_line = first ? std::optional{first} : std::nullopt,
                                                 .end_line = last ? std::optional{last} : std::nullopt},
                                                note, actor);
        } catch (const tool_error& e) {
            if (!files::absent(e))
                throw;
            gone = true;
        }
        if (gone || r->directory)
            throw co_await files::missing(s, project, where.path, actor);
        output out{.revision = r->version.value_or(""), .path = where.spelled()};
        if (r->unchanged.value_or(false)) {
            out.unchanged_since = since;
            co_return out;
        }
        if (r->kind != content::kind::text) {
            out.binary_bytes = r->size.value_or(0);
            co_return out;
        }
        const auto body = r->text.value_or("");
        // The source ends a cut read at a line break, so a cut without one is a single line longer than the budget.
        if (r->truncated.value_or(false) && !body.empty() && !body.ends_with('\n') && !body.ends_with('\r'))
            out.cut_line = r->end_line;
        out.text = files::numbered(body, r->start_line.value_or(1));
        out.total_lines = r->total_lines;
        if (r->truncated.value_or(false) && r->end_line && r->total_lines) {
            const auto from = *r->end_line + 1, to = last ? std::min(last, *r->total_lines) : *r->total_lines;
            if (from <= to)
                out.next = from == to ? std::format("{}:{}", where.path, from) : std::format("{}:{}-{}", where.path, from, to);
        }
        co_return out;
    }
};

struct grep : tool<"grep",
                   "Search file contents with a regular expression and return path:line:text. "
                   "Over the response budget it returns match counts per file; narrow path to see the lines.",
                   &read_only_annotations> {
    using input = grep_input;
    struct file_count {
        std::string path;
        std::uint64_t matches;
    };
    struct output {
        std::string revision;
        std::uint64_t matches = 0, files = 0;
        std::optional<std::vector<std::string>> lines{};
        std::optional<std::vector<file_count>> counts{};
        std::optional<std::uint64_t> unlisted_files{};
    };

    static auto present(const output& out) -> std::string {
        auto text = std::format("{} {} matches in {} files\n", out.revision, out.matches, out.files);
        if (out.lines)
            for (const auto& line : *out.lines)
                text += line + '\n';
        if (out.counts) {
            for (const auto& count : *out.counts)
                text += std::format("{}: {}\n", count.path, count.matches);
            if (out.unlisted_files)
                text += std::format("... {} more files\n", *out.unlisted_files);
            text += "Narrow path to see the lines.\n";
        }
        return text;
    }

    // The lines a handle was shown join what it read, each at the revision searched.
    static auto remember(services& s, const std::string& project, const std::string& handle, const std::string& revision,
                         const std::vector<nodes::search_match>& items, const worlds::actor& actor) -> coroutine::task<> {
        if (handle.empty() || items.empty())
            co_return;
        nodes::node_request seen{.action = "session_observe", .revision = revision, .session = handle};
        std::map<std::string, std::vector<std::uint64_t>, std::less<>> shown;
        for (const auto& item : items)
            shown[item.path].push_back(item.line);
        for (const auto& [path, rows] : shown) {
            const auto file = co_await files::read_file(s, project, revision, path, actor);
            if (!file || file->kind != content::kind::text)
                continue;
            const std::string_view text = file->text;
            for (const auto line : rows) {
                const auto [begin, end] = files::line_bytes(text, {.kind = locations::form::lines, .path = path, .first = line, .last = line});
                seen.observations.push_back({.range = {path, lines::scalars(text.substr(0, begin)), lines::scalars(text.substr(0, end))}});
            }
        }
        if (!seen.observations.empty())
            co_await node_call(s, project, std::move(seen), actor);
    }

    static auto run(services& s, mcp::call_context, input in, mcp::notifier&, const worlds::actor& actor) -> coroutine::task<output> {
        const auto& project = in.project.value();
        const auto where = locations::parse(in.path.value().value_or(""));
        std::string pinned;
        nodes::search_scope scope;
        switch (where.kind) {
        case locations::form::directory:
            if (!where.path.empty())
                scope.path_prefix = where.path + '/';
            break;
        case locations::form::glob:
            scope.glob = where.path;
            break;
        case locations::form::lines:
            scope.start_line = where.first;
            scope.end_line = where.last;
            [[fallthrough]];
        case locations::form::file:
            scope.first_path = scope.last_path = where.path;
            break;
        case locations::form::symbol: {
            pinned = co_await files::head_revision(s, project, actor);
            const auto place = co_await files::locate(s, project, where, pinned, actor);
            const auto file = co_await files::read_file(s, project, pinned, place.path, actor);
            if (!file || file->kind != content::kind::text)
                throw tool_error("not_found", where.spelled() + " has no text definition");
            const std::string_view text = file->text;
            const auto begin = byte_of(text, place.begin), end = byte_of(text, place.end);
            scope.first_path = scope.last_path = place.path;
            scope.start_line = syntax::line_of(text, begin);
            scope.end_line = syntax::line_of(text, end > begin ? end - 1 : begin);
            break;
        }
        }
        const auto limits = config::resolve(*s.snapshot(), project).limits;
        nodes::node_request request{.action = "search",
                                    .revision = pinned,
                                    .max_bytes = limits.read_max_bytes,
                                    .limit = limits.search_max_matches,
                                    .search =
                                        nodes::search_command{.selection = nodes::search_request{.query = in.pattern.value(), .regex = true, .scope = scope}}};
        auto reply = co_await node_call(s, project, request, actor, true);
        auto report = std::move(reply.search.value());
        output out{.revision = revision_name(reply.labels.get().revision_name, reply.version), .matches = report.matches, .files = report.matching_files};
        if (!report.overview) {
            std::vector<std::string> lines;
            for (const auto& item : report.items)
                lines.push_back(std::format("{}:{}:{}", item.path, item.line, item.text));
            out.lines = std::move(lines);
            // The lines appear in both the text and the structured result, and the budget bounds the whole response.
            if (json::write(mcp::tool_result{.content = {{.text = present(out)}}, .structuredContent = json::to_value(out)}).size() <= limits.read_max_bytes) {
                co_await remember(s, project, in.handle.value(), reply.version, report.items, actor);
                co_return out;
            }
            out.lines.reset();
            request.revision = reply.version;
            request.limit = 0;
            report = std::move((co_await node_call(s, project, request, actor, true)).search.value());
            out.files = report.matching_files;
        }
        // One count per file. The node splits a single matching file into line ranges and may leave one out, so that file counts every match.
        std::vector<std::pair<std::string, std::uint64_t>> per_file;
        for (const auto& group : report.groups) {
            auto path = group.select.first_path.value_or(group.select.path_prefix.value_or(""));
            if (per_file.empty() || per_file.back().first != path)
                per_file.emplace_back(std::move(path), report.matching_files == 1 ? report.matches : group.matches);
        }
        out.counts.emplace();
        std::size_t bytes = 0;
        for (auto& [path, matches] : per_file) {
            bytes += path.size() + 24;
            if (bytes > limits.read_max_bytes)
                break;
            out.counts->push_back({std::move(path), matches});
        }
        if (report.matching_files > out.counts->size())
            out.unlisted_files = report.matching_files - out.counts->size();
        co_return out;
    }
};

struct edit : tool<"edit",
                   "Replace old_string with new_string in one file. a.cpp:120-180 or a.cpp#name limits the match to that range. "
                   "Returns the changed lines, the reach of the change and the file's syntax errors.",
                   &write_annotations> {
    using input = edit_input;
    using output = files::change_output;
    static auto present(const output& out) -> std::string { return files::present_change(out); }

    static auto run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
        const auto where = locations::parse(in.path.value());
        if (where.kind == locations::form::directory || where.kind == locations::form::glob)
            locations::refuse(where.spelled(), "edit takes a file, a.cpp:120-180 or a.cpp#name");
        const auto& project = in.project.value();
        const auto& old_text = in.old_string.value();
        const auto& new_text = in.new_string.value();
        const bool every = in.replace_all.value().value_or(false);
        if (auto done = co_await files::replayed(s, context, "edit/1", in, where.path, note, actor))
            co_return std::move(*done);
        if (old_text.empty())
            throw tool_error("invalid_argument", "old_string is empty; write replaces a whole file");
        if (old_text == new_text)
            throw tool_error("invalid_argument", "old_string and new_string are the same");
        // The edit matches at the current revision; the service checks it against what this handle read.
        const auto observed = co_await files::head_revision(s, project, actor);
        auto file = co_await files::read_file(s, project, observed, where.path, actor);
        if (!file)
            throw co_await files::missing(s, project, where.path, actor);
        if (file->kind != content::kind::text)
            throw tool_error("invalid_argument", where.path + " is binary; write replaces it");
        const std::string_view text = file->text;
        std::size_t begin = 0, end = text.size();
        if (where.kind == locations::form::lines)
            std::tie(begin, end) = files::line_bytes(text, where);
        else if (where.kind == locations::form::symbol) {
            const auto place = co_await files::locate(s, project, where, observed, actor);
            begin = byte_of(text, place.begin);
            end = std::max(begin, byte_of(text, place.end));
        }
        std::vector<replacement_match> matches;
        if (every) {
            const auto window = text.substr(begin, end - begin);
            for (auto at = window.find(old_text); at != std::string_view::npos; at = window.find(old_text, at + old_text.size()))
                matches.push_back({begin + at, begin + at + old_text.size()});
        }
        if (matches.empty()) {
            matches = find_replacements(text, begin, end, old_text, every ? std::numeric_limits<std::size_t>::max() : shown_matches);
            // Shifted matches may overlap; replace_all takes each place once, like the exact search.
            if (every) {
                std::vector<replacement_match> apart;
                for (auto& match : matches)
                    if (apart.empty() || match.begin >= apart.back().end)
                        apart.push_back(std::move(match));
                matches = std::move(apart);
            }
        }
        if (matches.empty()) {
            const auto near = files::closest(text.substr(begin, end - begin), old_text);
            throw tool_error("no_match", near.empty() ? std::format("old_string does not occur in {}", where.spelled())
                                                      : std::format("old_string does not occur in {}. Closest text:\n{}", where.spelled(), near));
        }
        if (matches.size() > 1 && !every) {
            std::vector<std::string> lines;
            for (const auto& match : matches)
                lines.push_back(std::format("{}:{}", where.path, syntax::line_of(text, match.begin)));
            throw tool_error("multiple_matches", std::format("old_string occurs {} times in {}: {}. Add surrounding text, narrow path to a line range or "
                                                             "set replace_all",
                                                             matches.size(), where.spelled(), files::join(lines)));
        }
        std::vector<change> changes;
        for (const auto& match : matches)
            changes.push_back({.kind = change_kind::make<"replace">(),
                               .path = where.path,
                               .offset = lines::scalars(text.substr(0, match.begin)),
                               .count = lines::scalars(text.substr(match.begin, match.end - match.begin)),
                               .old_text = old_text,
                               .new_text = new_text});
        auto out = co_await files::apply(s, context, "edit/1", in, observed, std::move(changes), note, actor, where.path);
        if (every)
            out.replacements = matches.size();
        co_return out;
    }
};

struct write
    : tool<"write", "Write a whole file, creating it when absent. The service stores the smallest difference. Returns what edit returns.", &write_annotations> {
    using input = write_input;
    using output = files::change_output;
    static auto present(const output& out) -> std::string { return files::present_change(out); }

    static auto run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
        const auto where = locations::parse(in.path.value());
        if (where.kind != locations::form::file)
            locations::refuse(where.spelled(), "write takes a file path");
        const auto& project = in.project.value();
        if (auto done = co_await files::replayed(s, context, "write/1", in, where.path, note, actor))
            co_return std::move(*done);
        const auto observed = co_await files::head_revision(s, project, actor);
        const bool exists = (co_await files::read_file(s, project, observed, where.path, actor)).has_value();
        std::vector<change> changes{
            {.kind = exists ? change_kind::make<"write">() : change_kind::make<"create">(), .path = where.path, .text = in.content.value()}};
        co_return co_await files::apply(s, context, "write/1", in, observed, std::move(changes), note, actor, where.path);
    }
};

// The files a directory or file path names at the current revision.
inline auto named_files(services& s, const std::string& project, const locations::location& where, const worlds::actor& actor)
    -> coroutine::task<std::pair<std::string, std::vector<std::string>>> {
    if (where.kind != locations::form::file && where.kind != locations::form::directory)
        locations::refuse(where.spelled(), "name a file or a directory/");
    if (where.kind == locations::form::directory && where.path.empty())
        locations::refuse(where.spelled(), "name a directory inside the project");
    auto tree = co_await selected(s, project, "main", "", actor);
    std::vector<std::string> paths;
    for (const auto& file : tree.files)
        if (where.covers(file.path))
            paths.push_back(file.path);
    // A path without a trailing slash may still name a directory.
    if (paths.empty() && where.kind == locations::form::file)
        for (const auto& file : tree.files)
            if (file.path.starts_with(where.path + '/'))
                paths.push_back(file.path);
    if (paths.empty())
        throw co_await files::missing(s, project, where.spelled(), actor);
    co_return std::pair{tree.version, std::move(paths)};
}

struct move : tool<"move", "Rename a file or directory. Files keep their identity across the rename.", &write_annotations> {
    using input = move_input;
    using output = files::change_output;
    static auto present(const output& out) -> std::string { return files::present_change(out); }

    static auto run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
        const auto where = locations::parse(in.path.value());
        auto to = locations::parse(in.to.value());
        if (to.kind != locations::form::file && to.kind != locations::form::directory)
            locations::refuse(to.spelled(), "to names a file or a directory");
        const auto& project = in.project.value();
        if (auto done = co_await files::replayed(s, context, "move/1", in, to.spelled(), note, actor))
            co_return std::move(*done);
        auto [version, paths] = co_await named_files(s, project, where, actor);
        const auto from = paths.size() == 1 && paths.front() == where.path ? where.path : where.path + '/';
        // The project root parses to an empty directory.
        const auto under = [&](std::string_view rest) { return to.path.empty() ? std::string{rest} : std::format("{}/{}", to.path, rest); };
        std::vector<change> changes;
        for (const auto& path : paths) {
            auto destination =
                from == path ? (to.kind == locations::form::directory ? under(path.substr(path.rfind('/') + 1)) : to.path) : under(path.substr(from.size()));
            changes.push_back({.kind = change_kind::make<"move">(), .path = path, .destination = std::move(destination)});
        }
        const auto count = changes.size();
        auto out = co_await files::apply(s, context, "move/1", in, version, std::move(changes), note, actor, to.spelled());
        out.files = count;
        co_return out;
    }
};

struct remove : tool<"remove", "Remove a file or directory. undo restores it.", &write_annotations> {
    using input = remove_input;
    using output = files::change_output;
    static auto present(const output& out) -> std::string { return files::present_change(out); }

    static auto run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
        const auto where = locations::parse(in.path.value());
        const auto& project = in.project.value();
        if (auto done = co_await files::replayed(s, context, "remove/1", in, where.spelled(), note, actor))
            co_return std::move(*done);
        auto [version, paths] = co_await named_files(s, project, where, actor);
        std::vector<change> changes;
        for (auto& path : paths)
            changes.push_back({.kind = change_kind::make<"remove">(), .path = std::move(path)});
        const auto count = changes.size();
        auto out = co_await files::apply(s, context, "remove/1", in, version, std::move(changes), note, actor, where.spelled());
        out.files = count;
        co_return out;
    }
};

using run = pending<"run",
                    "Run an operation, task, task output or run configuration on the current source. Returns the conclusion, "
                    "diagnostics, failed tests, the log tail and outputs when it finishes within a short budget; otherwise the "
                    "job name to pass to wait_for.",
                    run_input, "Use execute meanwhile.", &execution_annotations>;

// Locks on a scope. Waiting never takes the lock: once the holder lets go, the waiter rereads and writes like anyone else.
namespace locks {
struct holder {
    std::string scope, handle;
    std::optional<std::string> intent{}, since{};
    std::uint64_t idle_seconds = 0;
};

inline auto holders(std::vector<nodes::scope_lock> held) -> std::vector<holder> {
    std::vector<holder> out;
    for (auto& lock : held)
        out.push_back({.scope = std::move(lock.scope),
                       .handle = std::move(lock.session),
                       .intent = lock.note.empty() ? std::nullopt : std::optional{std::move(lock.note)},
                       .since = std::move(lock.since),
                       .idle_seconds = lock.idle_seconds});
    return out;
}

inline auto describe(const std::vector<holder>& held) -> std::string {
    std::string text;
    for (const auto& lock : held) {
        text += std::format("{} held by {}", lock.scope, lock.handle);
        if (lock.intent)
            text += " for " + *lock.intent;
        if (lock.since)
            text += " since " + *lock.since;
        text += std::format(", last write {}s ago\n", lock.idle_seconds);
    }
    return text;
}

// Whose locks a lookup reports: a waiter never waits on itself, a query lists every holder.
enum class whose : std::uint8_t { others, everyone };

// The current revision and the locks held on a file, its lines or a named scope.
// `seen` keeps the place a scope last resolved to, so a scope its holder removes or renames is still watched there.
template <whose Holders>
inline auto on(services& s, const std::string& project, const std::string& handle, const locations::location& where, const worlds::actor& actor,
               std::optional<semantic::place>& seen) -> coroutine::task<std::pair<std::string, std::vector<holder>>> {
    nodes::observation range{.range = {where.path, 0, 0}, .whole = true};
    // Offsets name characters of one revision, so the locks are looked up in the revision they were resolved in.
    const auto pinned = co_await files::head_revision(s, project, actor);
    switch (where.kind) {
    case locations::form::directory:
    case locations::form::glob:
        locations::refuse(where.spelled(), "name a file, its lines as in a.cpp:3-9, or a scope as in a.cpp#parse");
    case locations::form::symbol: {
        try {
            seen = co_await files::locate(s, project, where, pinned, actor);
            range = {.range = *seen};
        } catch (const tool_error& e) {
            // The holder may have removed the scope, its last sibling or the whole file. The old offsets no longer
            // name its text, so any lock still held on the file keeps the waiter waiting.
            if (!files::absent(e) || !seen)
                throw;
            range = {.range = {seen->path, 0, 0}, .whole = true};
        }
        break;
    }
    case locations::form::lines:
    case locations::form::file: {
        const auto file = co_await files::read_file(s, project, pinned, where.path, actor);
        if (!file) {
            // An absent path can still be held: by the handle that moved or removed the file there, or that is creating it.
            auto reply = co_await node_call(s, project, {.action = "scope_list", .session = handle}, actor, true);
            auto& held = reply.coordination.get().locks;
            std::erase_if(held, [&](const nodes::scope_lock& lock) {
                using enum semantic::lock_extent;
                const bool entry = lock.kind == pending_path || lock.kind == prefix;
                const bool covers = lock.path == where.path || (lock.kind == prefix && where.path.starts_with(lock.path + "/"));
                return !entry || !covers || (Holders == whose::others && lock.session == handle);
            });
            if (held.empty() && Holders == whose::everyone)
                throw co_await files::missing(s, project, where.path, actor);
            co_return std::pair{revision_name(reply.labels.get().revision_name, reply.version), holders(std::move(held))};
        }
        if (where.kind == locations::form::lines && file->kind == content::kind::text) {
            const std::string_view text = file->text;
            const auto [begin, end] = files::line_bytes(text, where);
            range = {.range = {where.path, lines::scalars(text.substr(0, begin)), lines::scalars(text.substr(0, end))}};
        }
        break;
    }
    }
    auto reply =
        co_await node_call(s, project, {.action = "scope_observe", .revision = pinned, .session = handle, .observations = {std::move(range)}}, actor, true);
    auto& held = reply.coordination.get().locks;
    if constexpr (Holders == whose::others)
        std::erase_if(held, [&](const nodes::scope_lock& lock) { return lock.session == handle; });
    co_return std::pair{revision_name(reply.labels.get().revision_name, reply.version), holders(std::move(held))};
}

[[noreturn]] inline void jobs_pending() { throw tool_error("not_implemented", "Jobs are not connected yet. Use execute with job meanwhile."); }
} // namespace locks

struct wait_for : tool<"wait_for",
                       "Wait until a job finishes or a locked scope is released. Returns the finished job's result, or the "
                       "scope's current content. Returns waiting when the service timeout passes first.",
                       &read_only_annotations> {
    using input = wait_input;
    struct output {
        enum class state_kind : std::uint8_t { not_locked, released, waiting };
        // The revision the state was seen at.
        std::string revision;
        state_kind state = state_kind::not_locked;
        std::vector<locks::holder> locks{};
        std::optional<read::output> content{};
    };

    static auto present(const output& out) -> std::string {
        if (out.state == output::state_kind::waiting)
            return std::format("{} waiting\n{}", out.revision, locks::describe(out.locks));
        return std::format("{} {}\n", out.revision, json::enum_spelling(out.state)) + (out.content ? read::present(*out.content) : std::string{});
    }

    static auto run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
        if (in.job.value() && in.path.value())
            throw tool_error("invalid_argument", "name a job or a path, not both");
        if (in.job.value())
            locks::jobs_pending();
        if (!in.path.value())
            throw tool_error("invalid_argument", "name the job or the locked path to wait for");
        const auto& project = in.project.value();
        const auto& handle = in.handle.value();
        const auto where = locations::parse(*in.path.value());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{config::resolve(*s.snapshot(), project).limits.wait_seconds};
        auto io = s.workers.io_context().get_scheduler(s.core);
        output out;
        std::optional<semantic::place> seen;
        for (;;) {
            auto [revision, held] = co_await locks::on<locks::whose::others>(s, project, handle, where, actor, seen);
            out.revision = std::move(revision);
            if (held.empty())
                break;
            out.state = output::state_kind::released;
            if (std::chrono::steady_clock::now() >= deadline) {
                out.state = output::state_kind::waiting;
                out.locks = std::move(held);
                co_return out;
            }
            co_await execution::schedule_after(
                io, std::min<std::chrono::steady_clock::duration>(std::chrono::milliseconds{200}, deadline - std::chrono::steady_clock::now()));
        }
        // A released path entry may still have no file behind it; then the release is the whole answer.
        std::optional<tool_error> absent;
        try {
            out.content = co_await read::run(s, context, {.project = project, .handle = handle, .path = *in.path.value()}, note, actor);
            out.revision = out.content->revision;
        } catch (const tool_error& e) {
            absent = e;
        }
        if (absent && (absent->code != "not_found" || out.state != output::state_kind::released))
            throw *absent;
        co_return out;
    }
};

struct query : tool<"query",
                    "Read without waiting: a job's state, result and outputs; one output's content; the lock on a scope; "
                    "or, with no arguments, this handle's jobs and locks.",
                    &read_only_annotations> {
    using input = query_input;
    struct output {
        std::string revision;
        std::optional<std::string> path{};
        std::vector<locks::holder> locks{};
    };

    static auto present(const output& out) -> std::string {
        auto text = std::format("{} {}\n", out.revision, out.path.value_or("this handle"));
        if (out.locks.empty())
            return text + (out.path ? "not locked\n" : "holds no locks\n");
        return text + locks::describe(out.locks);
    }

    static auto run(services& s, mcp::call_context, input in, mcp::notifier&, const worlds::actor& actor) -> coroutine::task<output> {
        if (in.job.value() && in.path.value())
            throw tool_error("invalid_argument", "name a job or a path, not both");
        if (in.output.value() && !in.job.value())
            throw tool_error("invalid_argument", "output names an output of a job; name the job too");
        if (in.job.value())
            locks::jobs_pending();
        const auto& project = in.project.value();
        const auto& handle = in.handle.value();
        if (in.path.value()) {
            std::optional<semantic::place> seen;
            auto [revision, held] = co_await locks::on<locks::whose::everyone>(s, project, handle, locations::parse(*in.path.value()), actor, seen);
            co_return output{.revision = std::move(revision), .path = *in.path.value(), .locks = std::move(held)};
        }
        auto reply = co_await node_call(s, project, {.action = "scope_list", .session = handle}, actor, true);
        auto& held = reply.coordination.get().locks;
        std::erase_if(held, [&](const nodes::scope_lock& lock) { return lock.session != handle; });
        co_return output{.revision = revision_name(reply.labels.get().revision_name, reply.version), .locks = locks::holders(std::move(held))};
    }
};
using cancel = pending<"cancel", "Cancel a job.", cancel_input, "Use execute with cancel meanwhile.", &write_annotations>;
using configurations = pending<"configurations",
                               "List build configurations and their operations and run configurations; with configuration, its operations, tasks "
                               "and outputs; with target, its definition, inputs, outputs, requirements and the fields its builder accepts.",
                               configurations_input, "Use project_info meanwhile.", &read_only_annotations>;

using symbol = pending<"symbol",
                       "What a symbol is and how to use it: resolved signature, type behind aliases, how to build its parameters "
                       "and use its result, producers and consumers, inferred local types and its definition.",
                       symbol_input, "Use symbol_inspect meanwhile.", &read_only_annotations>;
using usages = pending<"usages",
                       "Who depends on a symbol: path:line grouped by kind, with the role and the enclosing symbol. "
                       "direction callees follows what it uses instead.",
                       usages_input, "Use symbol_relations meanwhile.", &read_only_annotations>;
using impact = pending<"impact",
                       "What a change breaks: invalidated units, affected call sites, and the targets and test filters to rerun. "
                       "Omit path for every write of this handle.",
                       impact_input, "Use symbol_check with action impact meanwhile.", &read_only_annotations>;

using diff = pending<"diff", "Unified diff of the selected contributions.", diff_input, "Use source_diff meanwhile.", &read_only_annotations>;
using redo = pending<"redo", "Activate contributions on the main line or on direction in. Adopting a direction is redo with its name.", activation_input,
                     "Use contributions with action redo meanwhile.", &write_annotations>;
using undo = pending<"undo", "Deactivate contributions on the main line or on direction in.", activation_input,
                     "Use contributions with action reverse meanwhile.", &write_annotations>;

using history = pending<"history",
                        "Contributions with revision, intent, handle, direction, whether active and exported, the prompt behind them, "
                        "their dependencies and run results. path keeps those touching that location.",
                        history_input, "Use contributions meanwhile.", &read_only_annotations, callers::main_agent>;
using fork = pending<"fork", "Open a direction: a set of contributions kept off the main line. Returns how to name it in a sub-agent's prompt.", fork_input,
                     "Directions are not available yet.", &write_annotations, callers::main_agent>;
using configure = pending<"configure",
                          "Define a task, operation, builder or run configuration in a build configuration, creating the configuration "
                          "when needed. Omit value to delete the target.",
                          configure_input, "Use project_configure on the configuration endpoint meanwhile.", &write_annotations, callers::main_agent>;
} // namespace tools::surface
