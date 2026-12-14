export module tools:editing;
import utility;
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
import dependencies;
import kernel;
import durability;
import native;
import content;
import :support;

export namespace tools::surface {
struct edit : tool<"edit",
                   "Replace old_string with new_string in one file. a.cpp:120-180 or a.cpp#name limits the match to that range. "
                   "Pass the revision you read as base_revision. A write into a syntax scope that another handle last wrote takes effect and "
                   "reports that handle and when it wrote there.",
                   write_annotations> {
    using input = edit_input;
    using output = files::change_output;
    static auto present(const output& out) -> std::string { return files::present_change(out); }

    static auto run(services& s, mcp::call_context ctx, input in, mcp::notifier&, const principals::actor&) -> coroutine::task<output> {
        std::shared_ptr<const workspaces::document> committed;
        auto changed =
            co_await files::execute(s, "edit.replace", [&s, &committed, &ctx, worldline = ctx.worldline, at = ctx.revision, in = std::move(in)]() -> output {
                const auto project = project_of(in);
                if (at)
                    throw files::historical();
                auto view = s.workspace(project, worldline);
                auto lock = view->hold();
                if (auto prior = files::begin_change<output>(*view, lock, ctx))
                    return std::move(*prior);
                const auto where = locations::parse(in.path.value());
                if (where.kind == locations::form::directory || where.kind == locations::form::glob)
                    throw tool_error(error_code::invalid_argument, "expected a single file path for edit");
                if (in.old_string.value().empty())
                    throw tool_error(error_code::invalid_argument, "old_string must not be empty");

                const auto base = in.base_revision.value();
                auto previous = view->parsed(view->snapshot(base), where.path);
                lock.unlock();
                const auto& before = previous->text();
                std::size_t begin = 0, end = before.size();
                if (where.kind == locations::form::lines)
                    std::tie(begin, end) = files::line_bytes(before, where);
                else if (where.kind == locations::form::symbol)
                    std::tie(begin, end) = files::locate_symbol_bytes(where.path, before, where.symbol, *previous);

                std::string_view slice = std::string_view{before}.substr(begin, end - begin);
                const std::string_view needle = in.old_string.value();
                const std::string_view replacement = in.new_string.value();
                const bool all = in.replace_all.value().value_or(false);

                const auto hits = engine::evaluate("edit.match", where.path, [&] {
                    std::vector<std::size_t> offsets;
                    for (std::size_t pos = 0; (pos = slice.find(needle, pos)) != std::string_view::npos; pos += needle.size())
                        offsets.push_back(pos);
                    return offsets;
                });
                if (hits.empty())
                    throw tool_error(error_code::not_found, std::format("expected old_string in {}", where.spelled()));
                if (!all && hits.size() > 1)
                    throw tool_error(error_code::ambiguous_match,
                                     std::format("expected old_string once in {}, not {} times: narrow path or set replace_all", where.spelled(), hits.size()));

                auto claim = std::make_shared<workspaces::scope_claim>(where.path, base, std::vector<workspaces::scope_edit>{});
                for (auto hit : hits | std::views::reverse) {
                    const auto first = begin + hit, last = first + needle.size();
                    claim->edits.push_back({first, last, replacement.size(), previous->placed(first, last)});
                }
                lock.lock();
                const auto by = files::author_of(s, project, in.handle.value());
                if (const auto stale = view->acquire_scope(claim))
                    throw files::blocked(s, project, *view, by.handle, where.spelled(), base, stale);
                for (;;) {
                    auto head = view->parsed(view->snapshot(), where.path);
                    std::vector<syntax::replacement> edits;
                    std::vector<std::string> scopes;
                    for (const auto& e : claim->edits) {
                        if (head->placed(e.begin, e.end) != e.scope || head->text().substr(e.begin, e.end - e.begin) != needle)
                            throw tool_error(error_code::stale_scope,
                                             std::format("expected {} unchanged since revision {} (current revision {}): read it again before writing",
                                                         where.spelled(), base, view->revision()));
                        edits.push_back({e.begin, e.end, replacement});
                        scopes.push_back(e.scope);
                    }
                    auto overlaps = files::overlapped(s, project, *view, by.handle, view->held_in(where.path, scopes));
                    committed = lock.write(where.path, edits, by);
                    if (committed) {
                        const auto revision = view->revision();
                        claim.reset();
                        lock.unlock();
                        auto out = files::committed_change(where.path, *head, revision, edits);
                        out.scope_overlaps = std::move(overlaps);
                        return out;
                    }
                    if (const auto stale = view->advance(*claim))
                        throw files::blocked(s, project, *view, by.handle, where.spelled(), base, stale);
                }
            });
        co_return co_await files::analyze_change(s, std::move(ctx), std::move(changed));
    }
};

struct write : tool<"write", "Create or replace a file with content. Returns the changed lines and syntax errors.", write_annotations> {
    using input = write_input;
    using output = files::change_output;
    static auto present(const output& out) -> std::string { return files::present_change(out); }

    static auto run(services& s, mcp::call_context ctx, input in, mcp::notifier&, const principals::actor&) -> coroutine::task<output> {
        std::shared_ptr<const workspaces::document> committed;
        auto changed =
            co_await files::execute(s, "edit.write", [&s, &committed, &ctx, worldline = ctx.worldline, at = ctx.revision, in = std::move(in)]() -> output {
                const auto project = project_of(in);
                if (at)
                    throw files::historical();
                auto view = s.workspace(project, worldline);
                auto lock = view->hold();
                if (auto prior = files::begin_change<output>(*view, lock, ctx))
                    return std::move(*prior);
                const auto where = locations::parse(in.path.value());
                if (where.kind != locations::form::file)
                    throw tool_error(error_code::invalid_argument, "expected a file path for write");
                const auto base = in.base_revision.value().value_or(view->revision());
                auto tree = view->snapshot(base);
                const auto existing = view->find(tree, where.path);
                if (existing && !in.base_revision.value())
                    throw tool_error(error_code::observation_required, "expected base_revision: read the file and pass its revision when replacing it");
                auto old = existing ? view->parsed(tree, where.path) : std::make_shared<workspaces::document>(where.path, "");
                auto length = old->text().size();
                auto claim = std::make_shared<workspaces::scope_claim>(
                    where.path, base, std::vector<workspaces::scope_edit>{{0, length, 0, std::string{workspaces::entity::root}}});
                const auto by = files::author_of(s, project, in.handle.value());
                if (const auto stale = view->acquire_scope(claim))
                    throw files::blocked(s, project, *view, by.handle, where.path, base, stale);
                const std::array whole{claim->edits.front().scope};
                lock.unlock();
                const auto& bytes = in.content.value();
                const auto edits = engine::evaluate("edit.difference", where.path, [&] { return difference::byte_edits(old->text(), bytes); });
                lock.lock();
                std::vector<std::string> overlaps;
                do {
                    if (const auto stale = view->advance(*claim))
                        throw files::blocked(s, project, *view, by.handle, where.path, base, stale);
                    overlaps = files::overlapped(s, project, *view, by.handle, view->held_in(where.path, whole));
                    committed = lock.write(where.path, edits, by);
                } while (!committed);
                claim.reset();
                const auto revision = view->revision();
                lock.unlock();
                auto out = files::committed_change(where.path, *old, revision, edits);
                out.scope_overlaps = std::move(overlaps);
                return out;
            });
        co_return co_await files::analyze_change(s, std::move(ctx), std::move(changed));
    }
};

struct move : tool<"move", "Rename a file or directory. Files keep their identity across the rename.", write_annotations> {
    using input = move_input;
    using output = files::change_output;
    static auto present(const output& out) -> std::string { return files::present_change(out); }

    static auto run(services& s, mcp::call_context ctx, input in, mcp::notifier&, const principals::actor&) -> coroutine::task<output> {
        const auto from = in.path.value();
        auto changed = co_await files::execute(s, "edit.move", [&s, &ctx, worldline = ctx.worldline, at = ctx.revision, in = std::move(in)]() -> output {
            const auto project = project_of(in);
            if (at)
                throw files::historical();
            auto view = s.workspace(project, worldline);
            auto lock = view->hold();
            if (auto prior = files::begin_change<output>(*view, lock, ctx))
                return std::move(*prior);
            const auto by = files::author_of(s, project, in.handle.value());
            auto overlaps = files::overlapped(s, project, *view, by.handle, view->held_under(locations::parse(in.path.value()).path));
            lock.move(in.path.value(), in.to.value(), by);
            files::change_output out{.revision = std::to_string(view->revision()), .path = in.to.value(), .scope_overlaps = std::move(overlaps)};
            lock.unlock();
            return out;
        });
        co_return co_await files::analyze_change(s, std::move(ctx), std::move(changed), {from}, true);
    }
};

struct remove : tool<"remove", "Remove a file or directory from the current worldline.", write_annotations> {
    using input = remove_input;
    using output = files::change_output;
    static auto present(const output& out) -> std::string { return files::present_change(out); }

    static auto run(services& s, mcp::call_context ctx, input in, mcp::notifier&, const principals::actor&) -> coroutine::task<output> {
        auto changed = co_await files::execute(s, "edit.remove", [&s, &ctx, worldline = ctx.worldline, at = ctx.revision, in = std::move(in)]() -> output {
            const auto project = project_of(in);
            if (at)
                throw files::historical();
            auto view = s.workspace(project, worldline);
            auto lock = view->hold();
            if (auto prior = files::begin_change<output>(*view, lock, ctx))
                return std::move(*prior);
            const auto by = files::author_of(s, project, in.handle.value());
            auto overlaps = files::overlapped(s, project, *view, by.handle, view->held_under(locations::parse(in.path.value()).path));
            lock.remove(in.path.value(), by);
            files::change_output out{.revision = std::to_string(view->revision()), .path = in.path.value(), .scope_overlaps = std::move(overlaps)};
            lock.unlock();
            return out;
        });
        co_return co_await files::analyze_change(s, std::move(ctx), std::move(changed), {}, true);
    }
};

struct worldlines_output {
    std::vector<std::string> worldlines{};
};

struct worldlines : tool<"worldlines",
                         "Create independent worldlines for the next sub-agents. "
                         "Each continues the current worldline from its present revision and shares everything written before it.",
                         write_annotations> {
    static constexpr bool main_agent_only = true;
    static constexpr bool structured_result = true;
    using input = worldlines_input;
    using output = worldlines_output;
    static auto present(const output& out) -> std::string { return std::format("Created {} worldline(s).", out.worldlines.size()); }
    static auto run(services& s, mcp::call_context ctx, input in, mcp::notifier&, const principals::actor&) -> coroutine::task<output> {
        co_return co_await files::execute(s, "edit.branch", [&s, from = std::move(ctx.worldline), in = std::move(in)]() -> output {
            const auto count = in.count.value().value_or(1);
            if (count < 1 || count > 16)
                throw tool_error(error_code::invalid_argument, "expected count from 1 to 16");
            return output{.worldlines = s.create_worldlines(project_of(in), from, count)};
        });
    }
};

struct activation_output {
    std::string revision = "local";
    std::vector<std::string> writes{};
    std::vector<std::string> paths{};
    std::vector<std::string> scope_overlaps{};
    std::vector<pipeline::broken_reader> contract_conflicts{};
    std::optional<std::string> analysis_error{};
    bool replayed{};
};

namespace activation {
inline auto present(std::string_view verb, const activation_output& out) -> std::string {
    auto text = std::format("{}\n{}", out.revision, verb);
    for (const auto& write : out.writes)
        text += " " + write;
    text += "\n";
    for (const auto& path : out.paths)
        text += path + "\n";
    if (out.analysis_error)
        text += "Committed. Analysis unavailable. " + *out.analysis_error + "\n";
    return text + files::present_overlaps(out.scope_overlaps) + files::present_conflicts(out.contract_conflicts);
}

inline auto selected(std::string_view select) -> std::pair<std::int64_t, std::int64_t> {
    const auto number = [&](std::string_view part) {
        std::int64_t value{};
        if (!part.starts_with('@') || std::from_chars(part.data() + 1, part.data() + part.size(), value).ptr != part.data() + part.size() || part.size() < 2)
            throw tool_error(error_code::invalid_argument, std::format("expected select '{}' as @N or @A..@B", select));
        return value;
    };
    const auto dots = select.find("..");
    if (dots == select.npos)
        return {number(select), number(select)};
    const std::pair range{number(select.substr(0, dots)), number(select.substr(dots + 2))};
    if (range.first > range.second)
        throw tool_error(error_code::invalid_argument, "expected select @A..@B with A at most B");
    return range;
}

inline auto run(services& s, mcp::call_context ctx, activation_input in, bool activate) -> coroutine::task<activation_output> {
    auto changed = co_await files::execute(
        s, activate ? "edit.redo" : "edit.undo", [&s, &ctx, worldline = ctx.worldline, at = ctx.revision, in = std::move(in), activate]() -> activation_output {
            const auto project = project_of(in);
            if (at)
                throw files::historical();
            const auto [first, last] = selected(in.select.value());
            auto view = s.workspace(project, worldline);
            auto lock = view->hold();
            if (auto prior = files::begin_change<activation_output>(*view, lock, ctx))
                return std::move(*prior);
            const auto by = files::author_of(s, project, in.handle.value());
            if (last > view->revision())
                throw tool_error(error_code::invalid_argument, std::format("expected select within the newest revision @{}", view->revision()));
            auto chosen = std::views::iota(first, last + 1) |
                          std::views::filter([&](std::int64_t r) { return first == last || (view->written(r) && view->active(r) != activate); }) |
                          std::ranges::to<std::vector<std::int64_t>>();
            if (!activate)
                std::ranges::reverse(chosen);
            std::vector<workspaces::held_scope> held;
            for (const auto r : chosen)
                if (const auto path = view->written(r))
                    held.append_range(view->held_under(*path));
            activation_output out{.scope_overlaps = files::overlapped(s, project, *view, by.handle, std::move(held))};
            try {
                const auto paths = lock.toggle_range(chosen, activate, by);
                for (const auto& [r, path] : std::views::zip(chosen, paths)) {
                    out.writes.push_back(std::format("@{}", r));
                    if (!std::ranges::contains(out.paths, path))
                        out.paths.push_back(path);
                }
            } catch (const workspaces::dependency_conflict& e) {
                throw tool_error(error_code::dependency_conflict, e.what());
            }
            out.revision = std::to_string(view->revision());
            lock.unlock();
            return out;
        });
    auto paths = changed.paths;
    co_return co_await files::analyze_change(s, std::move(ctx), std::move(changed), std::move(paths));
}
}

struct undo : tool<"undo",
                   "Undo writes: @12, or every write in a range @8..@12. Other writes keep their effect, including ones next to the "
                   "undone text. Refused with dependency_conflict while active writes build on one of them; select those as well.",
                   write_annotations> {
    static constexpr bool main_agent_only = true;
    using input = activation_input;
    using output = activation_output;
    static auto present(const output& out) -> std::string { return activation::present("undone", out); }
    static auto run(services& s, mcp::call_context ctx, input in, mcp::notifier&, const principals::actor&) -> coroutine::task<output> {
        return activation::run(s, std::move(ctx), std::move(in), false);
    }
};

struct redo : tool<"redo",
                   "Redo undone writes: @12, or every undone write in a range @8..@12. Refused with dependency_conflict while a write "
                   "it builds on is undone; select that one as well.",
                   write_annotations> {
    static constexpr bool main_agent_only = true;
    using input = activation_input;
    using output = activation_output;
    static auto present(const output& out) -> std::string { return activation::present("redone", out); }
    static auto run(services& s, mcp::call_context ctx, input in, mcp::notifier&, const principals::actor&) -> coroutine::task<output> {
        return activation::run(s, std::move(ctx), std::move(in), true);
    }
};
}
