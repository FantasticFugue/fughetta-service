export module tools:reading;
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
import difference;
import kernel;
import evaluation;
import pipeline;
import sources;
import durability;
import native;
import content;
import :support;

export namespace tools::surface {
struct read : tool<"read",
                   "Read a file as numbered lines, list a directory, read lines a.cpp:120-180 or the definition a.cpp#name. "
                   "Long files are cut at the response budget with the path of the next part.",
                   read_only_annotations> {
    using input = read_input;
    struct output {
        std::string revision, path;
        std::optional<std::string> text{};
        std::optional<std::uint64_t> total_lines{};
        std::optional<std::string> next{};
        std::optional<std::vector<std::string>> entries{};
        std::optional<std::uint64_t> more{}, binary_bytes{};
        std::optional<std::string> unchanged_since{};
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
            text += std::format("... next: {}\n", *out.next);
        return text;
    }

    static auto run(services& s, mcp::call_context ctx, input in, mcp::notifier&, const principals::actor&) -> coroutine::task<output> {
        const auto read_project = project_of(in);
        const auto read_at = locations::parse(in.path.value());
        const bool observing = !ctx.revision && !ctx.agent.empty() && evaluation::evaluator::observes(read_at.path);
        std::optional<syntax::byte_range> visible;
        std::optional<syntax::byte_range> declaration;
        auto at = ctx.revision;
        std::shared_ptr<const workspaces::document> document;
        const auto render = [&s, &visible, &declaration, &at, &document, observing, &where = read_at, &project = read_project,
                             worldline = ctx.worldline]() -> output {
            auto view = s.workspace(project, worldline);
            auto lock = view->hold();
            const auto tree = view->snapshot(at);
            const auto limits = config::resolve_limits(*s.config.current());
            auto selection = where;
            if (selection.kind != locations::form::directory && selection.kind != locations::form::glob) {
                const auto n = view->find(tree, where.path);
                if (!n)
                    throw files::absent(where.path);
                if (n->directory)
                    selection.kind = locations::form::directory;
            }
            if (selection.kind == locations::form::directory || selection.kind == locations::form::glob) {
                output out{.revision = std::to_string(at.value_or(view->revision())), .path = selection.spelled(), .entries = std::vector<std::string>{}};
                lock.unlock();
                for (auto& name : view->list(tree, selection.kind == locations::form::directory ? std::string_view{selection.path} : std::string_view{})) {
                    if (selection.kind == locations::form::glob && !selection.covers(name))
                        continue;
                    if (out.entries->size() >= limits.list_max_entries) {
                        out.more = out.more.value_or(0) + 1;
                        continue;
                    }
                    out.entries->push_back(std::move(name));
                }
                return out;
            }
            const auto revision = std::to_string(at.value_or(view->revision()));
            lock.unlock();
            const auto bytes = document->text();
            if (files::is_binary(bytes))
                return output{.revision = revision, .path = where.spelled(), .binary_bytes = bytes.size()};

            std::uint64_t line = 1;
            auto remaining = bytes;
            if (where.kind == locations::form::lines) {
                for (; line < where.first; ++line) {
                    const auto next = syntax::next_line(remaining, 0);
                    if (!next || *next >= remaining.size())
                        locations::refuse(where.spelled(), std::format("start within the {} lines of the file", remaining.empty() ? 0 : line));
                    remaining.remove_prefix(*next);
                }
            } else if (where.kind == locations::form::symbol) {
                const auto [begin, end] = declaration ? *declaration : files::locate_symbol_bytes(where.path, bytes, where.symbol, *document);
                line = syntax::line_of(bytes, begin);
                remaining = bytes.substr(begin, end - begin);
            }
            const auto start = remaining.data();
            const auto first = line;
            const auto last = where.kind == locations::form::lines ? where.last : std::numeric_limits<std::uint64_t>::max();
            std::string rendered;
            std::optional<std::uint64_t> cut_line, total;
            std::optional<std::string> next_range;
            for (; line <= last && !remaining.empty(); ++line) {
                const auto available = static_cast<std::size_t>(limits.read_max_bytes) - rendered.size();
                const auto prefix = std::format("{}\t", line);
                const auto window = remaining.substr(0, available + 2);
                const auto newline = window.find_first_of("\r\n");
                const auto length = newline == window.npos ? remaining.size() : newline;
                if (line - first >= limits.read_max_lines || prefix.size() + length + 1 > available) {
                    if (rendered.empty() && line - first < limits.read_max_lines) {
                        rendered = prefix.substr(0, available);
                        const auto count = std::min(length, available - rendered.size());
                        rendered += remaining.substr(0, count);
                        remaining.remove_prefix(count);
                        cut_line = line;
                    } else
                        next_range = std::format("{}:{}-{}", where.path, line, std::min(last, line + limits.read_max_lines - 1));
                    break;
                }
                rendered += prefix;
                rendered += remaining.substr(0, length);
                rendered += '\n';
                remaining.remove_prefix(newline == window.npos
                                            ? length
                                            : newline + 1 + (remaining[newline] == '\r' && newline + 1 < remaining.size() && remaining[newline + 1] == '\n'));
            }
            visible.reset();
            if (!syntax::supports(where.path) || !observing || document->clean())
                visible.emplace(start - bytes.data(), remaining.data() - bytes.data());
            if (!cut_line && remaining.empty() && where.kind != locations::form::symbol)
                total = line - 1;
            return output{
                .revision = revision,
                .path = where.spelled(),
                .text = std::move(rendered),
                .total_lines = total,
                .next = std::move(next_range),
                .cut_line = cut_line,
            };
        };
        for (;;) {
            if (read_at.kind != locations::form::directory && read_at.kind != locations::form::glob) {
                auto world = co_await files::session_world(s, ctx, read_project);
                at = world.revision();
                auto& graph = (co_await s.evaluations()).get();
                if (observing && syntax::supports(read_at.path)) {
                    const auto parsed = co_await graph.demand<workspaces::edit::parse>(s.io, world, read_at.path);
                    document = parsed->value ? parsed->value->visible : nullptr;
                } else {
                    const auto file = co_await graph.demand<workspaces::edit::visible>(s.io, world, read_at.path);
                    document = file->value.value_or(nullptr);
                }
                if (read_at.kind == locations::form::symbol) {
                    const auto located = co_await graph.locate_declaration(s.io, world, read_at.path, read_at.symbol);
                    if (located.handled) {
                        if (!located.error.empty())
                            throw tool_error(error_code::not_found, located.error);
                        if (!located.range)
                            throw files::absent(read_at.spelled());
                        declaration = *located.range;
                    }
                }
            }
            auto read = co_await files::execute(s, "edit.read", std::cref(render));
            if (!read.text || !observing)
                co_return read;
            auto observed = ctx;
            observed.revision = util::parse_number<std::int64_t>(read.revision).value();
            auto world = co_await files::session_world(s, observed, read_project);
            auto& graph = (co_await s.evaluations()).get();
            co_await graph.contracts(s.io, world, read_at.path, visible);
            if (co_await files::execute(s, "edit.observe", [&] {
                    auto view = s.workspace(read_project, ctx.worldline);
                    auto lock = view->hold();
                    if (view->revision() == *observed.revision)
                        return true;
                    const auto before = view->find(view->snapshot(observed.revision), read_at.path);
                    const auto now = view->find(view->snapshot(), read_at.path);
                    return now && now->revision == before->revision && now->backing == before->backing;
                }))
                co_return read;
        }
    }
};

struct grep : tool<"grep",
                   "Search file contents with a regular expression and return path:line:text. "
                   "Over the response budget it returns match counts per file; narrow path to see the lines.",
                   read_only_annotations> {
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

    static auto run(services& s, mcp::call_context ctx, input in, mcp::notifier&, const principals::actor&) -> coroutine::task<output> {
        co_return co_await files::execute(s, "edit.grep", [&s, worldline = std::move(ctx.worldline), at = ctx.revision, in = std::move(in)]() -> output {
            const auto project = project_of(in);
            auto view = s.workspace(project, worldline);
            auto lock = view->hold();
            const auto tree = view->snapshot(at);
            const auto limits = config::resolve_limits(*s.config.current());

            RE2::Options opts;
            opts.set_log_errors(false);
            RE2 regex{in.pattern.value(), opts};
            if (!regex.ok())
                throw tool_error(error_code::invalid_argument, std::format("expected a valid regular expression: {}", regex.error()));

            const auto revision = at.value_or(view->revision());
            output out{.revision = std::to_string(revision)};
            lock.unlock();
            const auto where = locations::parse(in.path.value().value_or(""));
            const bool glob = where.kind == locations::form::glob;
            const std::filesystem::path prefix = glob ? std::string{} : where.path;
            const auto selected = view->find(tree, prefix.generic_string());
            workspaces::world world{view, s.disk_pool, revision};
            std::vector<std::string> targets;
            if (selected && selected->directory) {
                targets = view->list(tree, prefix.generic_string());
                if (glob)
                    std::erase_if(targets, [&](const auto& name) { return !where.covers(name); });
            } else if (selected)
                targets.push_back(where.path);
            std::vector<std::string> matched_lines;
            std::vector<file_count> per_file;
            std::size_t bytes_used = 0;
            bool overflow = false;

            for (const auto& rel : targets) {
                const auto source = world.visible(rel, world.runs(rel));
                const auto content = source->text();
                if (files::is_binary(content))
                    continue;
                std::uint64_t file_matches = 0;
                std::string_view cur = content;
                for (std::uint64_t ln = 1; !cur.empty(); ++ln) {
                    const auto next = syntax::next_line(cur, 0);
                    auto row = cur.substr(0, next.value_or(cur.size()));
                    while (row.ends_with('\n') || row.ends_with('\r'))
                        row.remove_suffix(1);
                    if (RE2::PartialMatch(row, regex)) {
                        ++file_matches;
                        ++out.matches;
                        if (!overflow) {
                            auto line = std::format("{}:{}:{}", rel, ln, row);
                            bytes_used += line.size() + 1;
                            if (matched_lines.size() >= limits.search_max_matches || bytes_used > limits.read_max_bytes)
                                overflow = true;
                            else
                                matched_lines.push_back(std::move(line));
                        }
                    }
                    if (!next)
                        break;
                    cur.remove_prefix(*next);
                }
                if (file_matches > 0) {
                    ++out.files;
                    per_file.push_back({.path = rel, .matches = file_matches});
                }
            }

            if (overflow) {
                if (per_file.size() > 200) {
                    out.unlisted_files = per_file.size() - 200;
                    per_file.resize(200);
                }
                out.counts = std::move(per_file);
            } else {
                out.lines = std::move(matched_lines);
            }
            return out;
        });
    }
};

struct diagnostics : tool<"diagnostics",
                          "Check incomplete writes and compiler diagnostics at UTF-8 byte offsets. Use a.cpp#name or a.cpp:line for declarations and "
                          "references. Use a.cpp#::name and lib.rs#::name for qualified lookup, a.cpp#name<int> and lib.rs#name::<i32> for instantiation. "
                          "Use build to declare a target with dependencies and compiler settings.",
                          read_only_annotations> {
    using input = diagnostic_input;
    using output = files::report;
    static auto present(const output& result) -> std::string { return files::diagnostic_text(result); }
    static auto run(services& s, mcp::call_context ctx, input in, mcp::notifier&, const principals::actor&) -> coroutine::task<output> {
        co_return co_await files::analyze(s, std::move(ctx), in);
    }
};

struct build : tool<"build",
                    "Build the named target from explicit source tasks. List direct task IDs in depends_on. Only reachable tasks are used. "
                    "Use defines and includes for C++, features and crate names as IDs for Rust. Imports and compiler references are discovered automatically.",
                    read_only_annotations> {
    struct input {
        worldline_name worldline{};
        injected<supplied::project> project{};
        injected<supplied::handle> handle{};
        json::described<"ID of the requested root task", std::string> target;
        json::described<"check, object or executable", pipeline::build_mode> mode;
        json::described<"Tasks with unique id, source path and optional depends_on IDs, defines, includes or features", std::vector<pipeline::task>> tasks;
    };
    using output = files::report;
    static auto present(const output& result) -> std::string { return files::diagnostic_text(result); }
    static auto run(services& s, mcp::call_context ctx, input in, mcp::notifier&, const principals::actor&) -> coroutine::task<output> {
        const auto mode = in.mode.value();
        std::map<std::string, std::reference_wrapper<const pipeline::task>> index;
        for (const auto& task : in.tasks.value())
            if (task.id.empty() || !index.emplace(task.id, std::cref(task)).second)
                throw tool_error(error_code::invalid_argument, "expected a unique task ID for " + task.path);
        std::vector<pipeline::task> ordered;
        std::set<std::string> visiting, done;
        const auto visit = [&](this auto&& self, const std::string& name) -> void {
            if (done.contains(name))
                return;
            auto pos = index.find(name);
            if (pos == index.end())
                throw tool_error(error_code::invalid_argument, std::format("expected a task with ID {}", name));
            if (!visiting.insert(name).second)
                throw tool_error(error_code::invalid_argument, std::format("expected acyclic build dependencies at {}", name));
            const auto& task = pos->second.get();
            if (task.depends_on)
                for (const auto& child : *task.depends_on)
                    self(child);
            visiting.erase(name);
            done.insert(name);
            ordered.push_back(task);
        };
        visit(in.target.value());
        diagnostic_input request{};
        request.path = ordered.back().path;
        request.object = mode == pipeline::build_mode::object;
        const auto language = syntax::language_of(request.path.value());
        std::set<std::string> paths;
        std::vector<std::string> dependencies;
        for (const auto& task : ordered) {
            const auto source = locations::parse(task.path);
            if (source.kind != locations::form::file || source.path != task.path || syntax::language_of(task.path) != language ||
                !paths.insert(task.path).second)
                throw tool_error(error_code::invalid_argument, "expected distinct source paths in the target language at " + task.id);
            if (task.includes)
                for (const auto& path : *task.includes)
                    if (path != ".")
                        content::checked_path(path);
            if (auto error = evaluation::evaluator::validate_task(language, task))
                throw tool_error(error_code::invalid_argument, std::move(*error));
            if (task.path != request.path.value())
                dependencies.push_back(task.path);
        }
        if (mode == pipeline::build_mode::executable)
            request.link = std::move(dependencies);
        co_return co_await files::analyze(s, std::move(ctx), request, std::move(ordered));
    }
};

struct scope_writers {
    std::string revision{}, path{}, writers{};
};

inline auto read_writers(services& s, const mcp::call_context& context, std::string project, std::string spelled, std::string handle)
    -> coroutine::task<scope_writers> {
    co_return co_await files::execute(s, "edit.writers", [&]() -> scope_writers {
        auto view = s.workspace(project, context.worldline);
        auto lock = view->hold();
        const auto where = locations::parse(spelled);
        scope_writers out{.revision = std::to_string(view->revision()), .path = where.spelled()};
        std::vector<workspaces::held_scope> held;
        if (where.kind == locations::form::directory || where.kind == locations::form::glob) {
            held = view->held_under(where.kind == locations::form::directory ? std::string_view{where.path} : std::string_view{});
            std::erase_if(held, [&](const workspaces::held_scope& h) { return !where.covers(h.scope.module); });
        } else {
            if (!view->find(view->snapshot(), where.path))
                throw files::absent(where.path);
            const auto document = view->parsed(view->snapshot(), where.path);
            const auto text = document->text();
            std::size_t begin = 0, end = text.size();
            if (where.kind == locations::form::lines)
                std::tie(begin, end) = files::line_bytes(text, where);
            else if (where.kind == locations::form::symbol)
                std::tie(begin, end) = files::locate_symbol_bytes(where.path, text, where.symbol, *document);
            const std::array scopes{where.kind == locations::form::file ? std::string{workspaces::entity::root} : document->placed(begin, end)};
            held = view->held_in(where.path, scopes);
        }
        std::erase_if(held, [&](const workspaces::held_scope& h) { return h.handle == handle || s.registry.agents.gone(project, h.handle, s.idle_timeout()); });
        for (const auto& h : held | std::views::take(8))
            out.writers += files::writer_report(s, project, *view, h);
        return out;
    });
}

struct query
    : tool<"query", "Show which other handles last wrote the scopes on a path, or list the scopes the calling handle last wrote.", read_only_annotations> {
    using input = query_input;
    struct output {
        std::string revision = "local";
        std::optional<std::string> path{};
        std::optional<std::string> writers{};
        std::vector<std::string> written{};
    };

    static auto present(const output& out) -> std::string {
        if (out.writers)
            return std::format("{} {}\n{}", out.revision, out.path.value_or(""), out.writers->empty() ? "No other handle last wrote here.\n" : *out.writers);
        auto text = std::format("{} {} scopes last written by this handle\n", out.revision, out.written.size());
        for (const auto& h : out.written)
            text += "  " + h + '\n';
        return text;
    }

    static auto run(services& s, mcp::call_context context, input in, mcp::notifier&, const principals::actor&) -> coroutine::task<output> {
        const auto project = project_of(in);
        if (in.path.value() && !in.path.value()->empty()) {
            auto found = co_await read_writers(s, context, project, *in.path.value(), in.handle.value());
            co_return output{.revision = std::move(found.revision), .path = std::move(found.path), .writers = std::move(found.writers)};
        }
        output out{.revision = "local"};
        out.written = co_await files::execute(s, "edit.holdings", [&] {
            auto view = s.workspace(project, context.worldline);
            auto lock = view->hold();
            out.revision = std::to_string(view->revision());
            std::vector<std::string> held;
            for (const auto& h : view->held_by(in.handle.value()))
                held.push_back(std::format("{} since @{}", files::scope_label(h.scope, *view->parsed(view->snapshot(), h.scope.module)), h.revision));
            return held;
        });
        co_return out;
    }
};
}
