import std;
import boost.ut;
import coroutine;
import native;
import protocol;
import configuration;
import registry;
import usage;
import server;
import fleet;
import tools;
import language;
import commands;
import executor;
import host;
import toolchain;
import mcp;
import support;
import fixture;
import templates;
import content;
import package;
import json;
import knowledge;
import launch;
import overview;
namespace {
using namespace boost::ut;
using namespace std::chrono_literals;
using ctx = native::scheduler;
template <class Run> auto refusal(Run run) -> coroutine::task<std::pair<std::string, std::string>> {
    try {
        co_await run();
    } catch (const tools::tool_error& e) {
        co_return std::pair{e.code, std::string{e.what()}};
    }
    co_return std::pair{std::string{}, std::string{}};
}
// read, grep, edit, write, move and remove on one handle.
auto surface_test(tools::services& services, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<> {
    namespace surface = tools::surface;
    const std::string project = "surface";
    const auto handle =
        (co_await tools::node_call(services, project, {.action = "session_bind", .agent = std::string{"surface-agent"}}, actor)).coordination.get().session;
    auto write = [&](std::string path, std::string text, std::string id) {
        return surface::write::run(services, {},
                                   {.project = project, .handle = handle, .operation_id = std::move(id), .path = std::move(path), .content = std::move(text)},
                                   note, actor);
    };
    auto read = [&](std::string path) {
        return surface::read::run(services, {}, {.project = project, .handle = handle, .path = std::move(path)}, note, actor);
    };
    auto edit = [&](std::string path, std::string from, std::string to, std::string id, std::optional<bool> every = std::nullopt) {
        return surface::edit::run(services, {},
                                  {.project = project,
                                   .handle = handle,
                                   .operation_id = std::move(id),
                                   .path = std::move(path),
                                   .old_string = std::move(from),
                                   .new_string = std::move(to),
                                   .replace_all = every},
                                  note, actor);
    };
    auto grep = [&](std::string pattern, std::optional<std::string> path) {
        return surface::grep::run(services, {}, {.project = project, .handle = handle, .pattern = std::move(pattern), .path = std::move(path)}, note, actor);
    };

    const auto created = co_await write("src/a.cpp", "int add(int a, int b) {\n    return a + b;\n}\nint twice(int a) {\n    return add(a, a);\n}\n", "w1");
    expect(created.revision.starts_with('@')) << created.revision;
    expect(created.changed == std::vector<std::string>{"src/a.cpp:1-6"}) << surface::write::present(created);
    expect(created.syntax_errors.empty());

    // The writer has seen the whole file it wrote.
    const auto known = co_await read("src/a.cpp");
    expect(known.unchanged_since == std::optional<std::string>{created.revision}) << surface::read::present(known);
    const auto whole = co_await read("src/a.cpp:1-6");
    expect(whole.text ==
           std::optional<std::string>{"1\tint add(int a, int b) {\n2\t    return a + b;\n3\t}\n4\tint twice(int a) {\n5\t    return add(a, a);\n6\t}\n"})
        << surface::read::present(whole);
    const auto part = co_await read("src/a.cpp:4-5");
    expect(part.text == std::optional<std::string>{"4\tint twice(int a) {\n5\t    return add(a, a);\n"}) << surface::read::present(part);
    const auto symbol = co_await read("src/a.cpp#twice");
    expect(symbol.text.value_or("").starts_with("4\tint twice")) << surface::read::present(symbol);
    const auto listing = co_await read("src/");
    expect(listing.entries == std::optional<std::vector<std::string>>{{"a.cpp"}}) << surface::read::present(listing);
    const auto root = co_await read("");
    expect(root.entries == std::optional<std::vector<std::string>>{{"src/"}}) << surface::read::present(root);
    const auto globbed = co_await read("src/*.cpp");
    expect(globbed.entries == std::optional<std::vector<std::string>>{{"src/a.cpp"}}) << surface::read::present(globbed);
    const auto [missing_code, missing_text] = co_await refusal([&] { return read("src/b.cpp"); });
    expect(missing_code == "not_found" && missing_text.contains("src/a.cpp")) << missing_code << missing_text;
    const auto [symbol_code, symbol_text] = co_await refusal([&] { return read("src/a.cpp#thrice"); });
    expect(symbol_code == "not_found") << symbol_code << symbol_text;
    co_await write("over.cpp", "int f(int a) {\n    return a;\n}\ndouble f(double a) {\n    return a;\n}\n", "w0");
    const auto [ambiguous, ambiguous_text] = co_await refusal([&] { return read("over.cpp#f"); });
    expect(ambiguous == "ambiguous_symbol" && ambiguous_text.contains("over.cpp:1") && ambiguous_text.contains("over.cpp:4") &&
           ambiguous_text.contains("int f(int a) {") && ambiguous_text.contains("double f(double a) {"))
        << ambiguous << ambiguous_text;

    const auto found = co_await grep("add\\(", std::nullopt);
    expect(found.lines == std::optional<std::vector<std::string>>{{"src/a.cpp:1:int add(int a, int b) {", "src/a.cpp:5:    return add(a, a);"}})
        << surface::grep::present(found);
    const auto ranged = co_await grep("add", "src/a.cpp:4-6");
    expect(ranged.matches == 1u) << surface::grep::present(ranged);
    const auto nothing = co_await grep("add", "lib/");
    expect(nothing.matches == 0u) << surface::grep::present(nothing);
    // Over the match limit, one file's lines are counted once for the file.
    std::string many;
    for (int line = 0; line < 201; ++line)
        many += "hit\n";
    co_await write("many.txt", many, "w-many");
    const auto counted = co_await grep("hit", "many.txt");
    expect(!counted.lines && counted.files == 1u && counted.counts && counted.counts->size() == 1u && counted.counts->front().path == "many.txt" &&
           counted.counts->front().matches == 201u && !counted.unlisted_files)
        << surface::grep::present(counted);
    // One matching line longer than the response budget is still counted for its file.
    co_await write("long.txt", "needle " + std::string(300u << 10, 'a'), "w-long");
    const auto long_line = co_await grep("needle", "long.txt");
    expect(!long_line.lines && long_line.files == 1u && long_line.counts && long_line.counts->size() == 1u && long_line.counts->front().path == "long.txt" &&
           long_line.counts->front().matches == 1u)
        << surface::grep::present(long_line);
    // A read whose budget ends inside a line leaves that line to the next read, unless the line alone fills the budget.
    const auto whole_cut = co_await read("long.txt");
    expect(whole_cut.cut_line == std::optional<std::uint64_t>{1} && !whole_cut.next)
        << whole_cut.text.value_or("").size() << " next " << whole_cut.next.value_or("-") << " total " << whole_cut.total_lines.value_or(0);
    co_await write("cut.txt", "short\n" + std::string(300u << 10, 'b') + "\ntail", "w-cut");
    const auto first_part = co_await read("cut.txt");
    expect(first_part.text == std::optional<std::string>{"1\tshort\n"} && first_part.next == std::optional<std::string>{"cut.txt:2-3"} && !first_part.cut_line)
        << first_part.text.value_or("").size() << " next " << first_part.next.value_or("-") << " total " << first_part.total_lines.value_or(0);

    const auto changed = co_await edit("src/a.cpp", "return a + b;", "return b + a;", "e1");
    expect(changed.changed == std::vector<std::string>{"src/a.cpp:2"}) << surface::edit::present(changed);
    expect(changed.reach.has_value());
    const auto [no_match, no_match_text] = co_await refusal([&] { return edit("src/a.cpp", "return a - b;", "x", "e2"); });
    expect(no_match == "no_match" && no_match_text.contains("return b + a;")) << no_match << no_match_text;
    const auto [several, several_text] = co_await refusal([&] { return edit("src/a.cpp", "int a", "long a", "e3"); });
    expect(several == "multiple_matches" && several_text.contains("src/a.cpp:1") && several_text.contains("src/a.cpp:4")) << several << several_text;
    const auto scoped = co_await edit("src/a.cpp#twice", "int a", "long a", "e4");
    expect(scoped.changed == std::vector<std::string>{"src/a.cpp:4"}) << surface::edit::present(scoped);
    const auto every = co_await edit("src/a.cpp", "a", "x", "e5", true);
    expect(every.replacements.value_or(0) > 2u) << surface::edit::present(every);
    const auto [same, same_text] = co_await refusal([&] { return edit("src/a.cpp", "x", "x", "e6"); });
    expect(same == "invalid_argument") << same << same_text;
    const auto broken = co_await write("src/a.cpp", "int f( {\n", "w2");
    expect(broken.syntax_errors == std::vector<std::uint64_t>{1}) << surface::write::present(broken);
    // Syntax errors count lines as read does, a lone \r ending one.
    const auto cr_broken = co_await write("src/a.cpp", "int ok;\rint x = ;\r", "w3");
    expect(cr_broken.syntax_errors == std::vector<std::uint64_t>{2}) << surface::write::present(cr_broken);
    co_await write("src/a.cpp", "int f(int x) { return x; }\rdouble f(double x) { return x; }\r", "w4");
    const auto [cr_ambiguous, cr_candidates] = co_await refusal([&] { return edit("src/a.cpp#f", "x", "y", "e7"); });
    expect(cr_ambiguous == "ambiguous_symbol" && cr_candidates.contains("src/a.cpp:2 double f")) << cr_candidates;
    const auto [cr_twice, cr_lines] = co_await refusal([&] { return edit("src/a.cpp", "return x;", "return 0;", "e8"); });
    expect(cr_twice == "multiple_matches" && cr_lines.contains("2")) << cr_lines;

    // A second agent: its write locks the scope, and once it ends the first agent's older read is stale.
    const auto seeder =
        (co_await tools::node_call(services, project, {.action = "session_bind", .agent = std::string{"seed-agent"}}, actor)).coordination.get().session;
    for (const auto& [path, text] : {std::pair{"src/b.cpp", "int one() {\n    return 1;\n}\nint two() {\n    return 2;\n}\n"}, std::pair{"notes.txt", "ab\n"}})
        co_await surface::write::run(
            services, {},
            {.project = project, .handle = seeder, .operation_id = std::string{"seed "} + path, .path = std::string{path}, .content = std::string{text}}, note,
            actor);
    co_await tools::node_call(services, project, {.action = "session_close", .session = seeder}, actor);
    co_await read("src/b.cpp");
    const auto read_at = (co_await read("notes.txt")).revision;
    const auto other =
        (co_await tools::node_call(services, project, {.action = "session_bind", .agent = std::string{"other-agent"}}, actor)).coordination.get().session;
    auto other_edit = [&](std::string path, std::string from, std::string to, std::string id) {
        return surface::edit::run(services, {},
                                  {.project = project,
                                   .handle = other,
                                   .operation_id = std::move(id),
                                   .path = std::move(path),
                                   .old_string = std::move(from),
                                   .new_string = std::move(to)},
                                  note, actor);
    };
    co_await other_edit("src/b.cpp", "return 1;", "return 10;", "o1");
    auto insert = [&](std::string at, std::string text, std::string id, std::string by) -> coroutine::task<surface::files::change_output> {
        surface::edit_input call{.path = std::string{"notes.txt"}};
        call.project = project;
        call.handle = std::move(by);
        call.operation_id = std::move(id);
        co_return co_await surface::files::apply(
            services, {}, "edit/1", call, at,
            {{.kind = tools::change_kind::make<"edit">(), .path = "notes.txt", .offset = std::uint64_t{1}, .count = std::uint64_t{0}, .text = std::move(text)}},
            note, actor, "notes.txt");
    };
    co_await insert(read_at, "X", "o2", other);
    const auto [held, held_text] = co_await refusal([&] { return edit("src/b.cpp", "return 10;", "return 11;", "e7"); });
    expect(held == "scope_conflict" && held_text.contains("src/b.cpp#one")) << held << held_text;
    // A refusal shows the conflicting region and the current revision, not the whole file.
    try {
        co_await edit("src/b.cpp", "return 10;", "return 12;", "e7b");
    } catch (const tools::tool_error& e) {
        expect(e.conflict_source && !e.conflict_source->version.empty());
        for (const auto& range : e.conflict_source ? e.conflict_source->ranges : std::vector<nodes::source_excerpt>{})
            expect(!range.text.value_or("").contains("int two()")) << range.text.value_or("");
    }
    const auto untouched = co_await edit("src/b.cpp", "return 2;", "return 20;", "e8");
    expect(untouched.changed == std::vector<std::string>{"src/b.cpp:5"}) << surface::edit::present(untouched);
    co_await tools::node_call(services, project, {.action = "session_close", .session = other}, actor);
    const auto [stale, stale_text] = co_await refusal([&] { return edit("src/b.cpp", "return 10;", "return 11;", "e9"); });
    expect(stale == "stale_scope") << stale << stale_text;
    expect(stale_text.contains("src/b.cpp")) << stale_text;
    // A handle's read of the whole file is stale now. Without a handle, a write goes stale outside a syntax scope only when a character it
    // replaces is gone, and two insertions at one place overlap.
    const auto [overlap, overlap_text] = co_await refusal([&] { return insert(read_at, "Y", "e10", ""); });
    expect(overlap == "text_overlap") << overlap << overlap_text;

    const auto moved = co_await surface::move::run(
        services, {}, {.project = project, .handle = handle, .operation_id = std::string{"m1"}, .path = std::string{"src/"}, .to = std::string{"lib"}}, note,
        actor);
    expect(moved.files == std::optional<std::uint64_t>{2}) << surface::move::present(moved);
    // The handle read src/b.cpp before the move; its read follows the file to lib/b.cpp, so an edit there starts from it.
    const auto followed = co_await edit("lib/b.cpp#two", "return 20;", "return 22;", "e11");
    expect(followed.changed == std::vector<std::string>{"lib/b.cpp:5"}) << surface::edit::present(followed);
    const auto removed = co_await surface::remove::run(
        services, {}, {.project = project, .handle = handle, .operation_id = std::string{"r1"}, .path = std::string{"lib/"}}, note, actor);
    expect(removed.files == std::optional<std::uint64_t>{2}) << surface::remove::present(removed);
    // The project root is a destination directory too.
    co_await write("deep/root.txt", "top\n", "w-root");
    const auto rooted = co_await surface::move::run(
        services, {}, {.project = project, .handle = handle, .operation_id = std::string{"m2"}, .path = std::string{"deep/root.txt"}, .to = std::string{"./"}},
        note, actor);
    expect(rooted.files == std::optional<std::uint64_t>{1}) << surface::move::present(rooted);
    // The handle wrote the file, and a move keeps its content, so a read finds nothing new.
    const auto root_read = co_await read("root.txt");
    expect(root_read.unchanged_since.has_value()) << surface::read::present(root_read);
    const auto [gone, gone_text] = co_await refusal([&] { return read("lib/a.cpp"); });
    expect(gone == "not_found") << gone << gone_text;
    const auto [absent, absent_text] = co_await refusal([&] {
        return surface::remove::run(services, {}, {.project = project, .handle = handle, .operation_id = std::string{"r2"}, .path = std::string{"lib/a.cpp"}},
                                    note, actor);
    });
    expect(absent == "not_found") << absent << absent_text;
    // Undoing the removal brings the files back with their content.
    auto history = [&](std::string action, std::optional<std::string> target, std::optional<std::string> id) {
        return tools::source_operations::run(
            services, {}, {.project = project, .action = std::move(action), .session = handle, .operation_id = std::move(id), .target = std::move(target)},
            note, actor);
    };
    const auto receipt = (co_await history("receipt", std::nullopt, std::string{"r1"})).receipt.value();
    const auto head = (co_await tools::node_call(services, project, {.action = "head"}, actor, true)).version;
    co_await tools::source_operations::run(
        services, {}, {.project = project, .action = "reverse", .session = handle, .observed = head, .operation_id = std::string{"u1"}, .target = receipt},
        note, actor);
    const auto restored = co_await read("lib/b.cpp:5");
    expect(restored.text == std::optional<std::string>{"5\t    return 22;\n"}) << surface::read::present(restored);

    // A partial edit of plain text with a handle writes.
    co_await read("notes.txt");
    const auto plain = co_await edit("notes.txt", "b", "bc", "e12");
    expect(plain.changed == std::vector<std::string>{"notes.txt:1"}) << surface::edit::present(plain);
    // Undoing a write releases the scope it held: no lock is left behind for others. The handle holds both paths of the files it moved,
    // so this runs on a file a closed handle wrote.
    const auto author =
        (co_await tools::node_call(services, project, {.action = "session_bind", .agent = std::string{"author-agent"}}, actor)).coordination.get().session;
    co_await surface::write::run(services, {},
                                 {.project = project,
                                  .handle = author,
                                  .operation_id = std::string{"s1"},
                                  .path = std::string{"lib/d.cpp"},
                                  .content = std::string{"int one() {\n    return 10;\n}\nint two() {\n    return 20;\n}\n"}},
                                 note, actor);
    co_await tools::node_call(services, project, {.action = "session_close", .session = author}, actor);
    const auto undoer =
        (co_await tools::node_call(services, project, {.action = "session_bind", .agent = std::string{"undo-agent"}}, actor)).coordination.get().session;
    co_await surface::read::run(services, {}, {.project = project, .handle = undoer, .path = std::string{"lib/d.cpp"}}, note, actor);
    co_await surface::edit::run(services, {},
                                {.project = project,
                                 .handle = undoer,
                                 .operation_id = std::string{"x1"},
                                 .path = std::string{"lib/d.cpp"},
                                 .old_string = std::string{"return 10;"},
                                 .new_string = std::string{"return 30;"}},
                                note, actor);
    const auto [locked, locked_text] = co_await refusal([&] { return edit("lib/d.cpp", "return 30;", "return 31;", "e13"); });
    expect(locked == "scope_conflict") << locked << locked_text;
    const auto written = (co_await tools::source_operations::run(
                              services, {}, {.project = project, .action = "receipt", .session = undoer, .operation_id = std::string{"x1"}}, note, actor))
                             .receipt.value();
    const auto now = (co_await tools::node_call(services, project, {.action = "head"}, actor, true)).version;
    co_await tools::source_operations::run(
        services, {}, {.project = project, .action = "reverse", .session = undoer, .observed = now, .operation_id = std::string{"x2"}, .target = written}, note,
        actor);
    co_await read("lib/d.cpp");
    const auto freed = co_await edit("lib/d.cpp", "return 10;", "return 11;", "e14");
    expect(freed.changed == std::vector<std::string>{"lib/d.cpp:2"}) << surface::edit::present(freed);
    // Undoing its own edit is the handle's own change: the text it brings back does not make its next edit stale.
    const auto creator =
        (co_await tools::node_call(services, project, {.action = "session_bind", .agent = std::string{"creator-agent"}}, actor)).coordination.get().session;
    co_await surface::write::run(services, {},
                                 {.project = project,
                                  .handle = creator,
                                  .operation_id = std::string{"c1"},
                                  .path = std::string{"lib/e.cpp"},
                                  .content = std::string{"int e() {\n    int x = 1;\n    return 1;\n}\n"}},
                                 note, actor);
    co_await tools::node_call(services, project, {.action = "session_close", .session = creator}, actor);
    const auto reverter =
        (co_await tools::node_call(services, project, {.action = "session_bind", .agent = std::string{"revert-agent"}}, actor)).coordination.get().session;
    auto revert_edit = [&](std::string from, std::string to, std::string id) {
        return surface::edit::run(services, {},
                                  {.project = project,
                                   .handle = reverter,
                                   .operation_id = std::move(id),
                                   .path = std::string{"lib/e.cpp"},
                                   .old_string = std::move(from),
                                   .new_string = std::move(to)},
                                  note, actor);
    };
    co_await surface::read::run(services, {}, {.project = project, .handle = reverter, .path = std::string{"lib/e.cpp"}}, note, actor);
    co_await revert_edit("return 1;", "return 2;", "v1");
    co_await surface::read::run(services, {}, {.project = project, .handle = reverter, .path = std::string{"lib/e.cpp"}}, note, actor);
    const auto reverted = (co_await tools::source_operations::run(
                               services, {}, {.project = project, .action = "receipt", .session = reverter, .operation_id = std::string{"v1"}}, note, actor))
                              .receipt.value();
    const auto before_undo = (co_await tools::node_call(services, project, {.action = "head"}, actor, true)).version;
    co_await tools::source_operations::run(
        services, {},
        {.project = project, .action = "reverse", .session = reverter, .observed = before_undo, .operation_id = std::string{"v2"}, .target = reverted}, note,
        actor);
    const auto after_undo = co_await revert_edit("int x = 1;", "int x = 3;", "v3");
    expect(after_undo.changed == std::vector<std::string>{"lib/e.cpp:2"}) << surface::edit::present(after_undo);

    // A refusal names the scope, its holder and the intent, and how to wait for it.
    co_await surface::read::run(services, {}, {.project = project, .handle = undoer, .path = std::string{"lib/d.cpp"}}, note, actor);
    const auto [busy, busy_text] = co_await refusal([&] {
        return surface::edit::run(services, {},
                                  {.project = project,
                                   .handle = undoer,
                                   .operation_id = std::string{"x3"},
                                   .path = std::string{"lib/d.cpp"},
                                   .old_string = std::string{"return 11;"},
                                   .new_string = std::string{"return 12;"}},
                                  note, actor);
    });
    expect(busy == "scope_conflict" && busy_text.contains("lib/d.cpp#one") && busy_text.contains(handle) && busy_text.contains("wait_for lib/d.cpp#one"))
        << busy << busy_text;
    // query reads locks without waiting: this handle's own, and those on a scope.
    auto query = [&](std::string by, std::optional<std::string> path) {
        return surface::query::run(services, {}, {.project = project, .handle = std::move(by), .path = std::move(path)}, note, actor);
    };
    const auto own = co_await query(handle, std::nullopt);
    expect(std::ranges::contains(own.locks, std::string{"lib/d.cpp#one"}, &surface::locks::holder::scope)) << surface::query::present(own);
    // A query on a path lists every holder, the asking handle too.
    const auto held_here = co_await query(handle, std::string{"lib/d.cpp#one"});
    expect(held_here.locks.size() == 1u && held_here.locks.front().handle == handle) << surface::query::present(held_here);
    const auto seen = co_await query(undoer, std::string{"lib/d.cpp#one"});
    expect(seen.locks.size() == 1u && seen.locks.front().handle == handle && seen.locks.front().since.has_value()) << surface::query::present(seen);
    const auto lines_seen = co_await query(undoer, std::string{"lib/d.cpp:2"});
    expect(lines_seen.locks.size() == 1u) << surface::query::present(lines_seen);
    const auto [no_jobs, no_jobs_text] =
        co_await refusal([&] { return surface::query::run(services, {}, {.project = project, .handle = undoer, .job = std::string{"7"}}, note, actor); });
    expect(no_jobs == "not_implemented") << no_jobs << no_jobs_text;
    auto wait = [&](std::string by, std::string path) {
        return surface::wait_for::run(services, {}, {.project = project, .handle = std::move(by), .path = std::move(path)}, note, actor);
    };
    // Waiting on a scope nobody else holds answers at once with its content.
    const auto mine = co_await wait(handle, "lib/d.cpp#one");
    expect(mine.state == surface::wait_for::output::state_kind::not_locked && mine.content && mine.content->text.value_or("").contains("return 11;"))
        << surface::wait_for::present(mine);
    expect(surface::wait_for::present(mine).starts_with("@")) << surface::wait_for::present(mine);
    // Two handles waiting on each other's scope both answer waiting at the service timeout, naming the holder.
    co_await surface::write::run(services, {},
                                 {.project = project,
                                  .handle = undoer,
                                  .operation_id = std::string{"x4"},
                                  .path = std::string{"lib/c.cpp"},
                                  .content = std::string{"int three() {\n    return 3;\n}\n"}},
                                 note, actor);
    coroutine::scope mutual;
    std::optional<surface::wait_for::output> first_wait;
    auto waiter = [&]() -> coroutine::task<> { first_wait = co_await wait(undoer, "lib/d.cpp#one"); };
    mutual.spawn(waiter());
    const auto second_wait = co_await wait(handle, "lib/c.cpp");
    co_await mutual.join();
    expect(first_wait && first_wait->state == surface::wait_for::output::state_kind::waiting && first_wait->locks.size() == 1u &&
           first_wait->locks.front().handle == handle)
        << (first_wait ? surface::wait_for::present(*first_wait) : std::string{});
    expect(second_wait.state == surface::wait_for::output::state_kind::waiting && second_wait.locks.front().handle == undoer)
        << surface::wait_for::present(second_wait);
    // When the holder ends while another handle waits, the wait returns the released scope's current content.
    coroutine::scope waiting;
    std::optional<surface::wait_for::output> released;
    auto wait_release = [&]() -> coroutine::task<> { released = co_await wait(handle, "lib/c.cpp"); };
    waiting.spawn(wait_release());
    // Let the wait see the lock before its holder ends.
    co_await execution::schedule_after(services.workers.io_context().get_scheduler(services.core), std::chrono::milliseconds{500});
    co_await tools::node_call(services, project, {.action = "session_close", .session = undoer}, actor);
    co_await waiting.join();
    expect(released && released->state == surface::wait_for::output::state_kind::released && released->content &&
           released->content->text.value_or("").contains("return 3;"))
        << (released ? surface::wait_for::present(*released) : std::string{});

    // Another handle changes a file this one read: the next call, on any file, ends with a notice, given once.
    tools::standard::bound box{services};
    auto as = [&](std::string agent, std::string tool, json::object args) {
        return box.call(tool, json::value{std::move(args)}, note, actor, {.project = project, .agent = std::move(agent)});
    };
    co_await as("notice-writer", "write", {{"path", "shared.txt"}, {"content", "one\n"}});
    const auto first_read = co_await as("notice-reader", "read", {{"path", "shared.txt"}});
    expect(!first_read.error && !first_read.text.contains("notice:")) << first_read.text;
    const auto changed_by_other = co_await as("notice-writer", "edit", {{"path", "shared.txt"}, {"old_string", "one"}, {"new_string", "two"}});
    expect(!changed_by_other.error) << changed_by_other.text;
    const auto told = co_await as("notice-reader", "read", {{"path", "over.cpp"}});
    expect(!told.error && told.text.contains("notice: shared.txt changed by")) << told.text;
    const auto told_once = co_await as("notice-reader", "read", {{"path", "over.cpp:1"}});
    expect(!told_once.text.contains("notice:")) << told_once.text;
    // A writer that closes its handle still owes the notice for what it changed.
    const auto reread = co_await as("notice-reader", "read", {{"path", "shared.txt"}});
    expect(!reread.error) << reread.text;
    const auto changed_again = co_await as("notice-writer", "edit", {{"path", "shared.txt"}, {"old_string", "two"}, {"new_string", "three"}});
    expect(!changed_again.error) << changed_again.text;
    const auto writer = (co_await tools::node_call(services, project, {.action = "session_bind", .agent = tools::agent_key(actor, "notice-writer")}, actor))
                            .coordination.get()
                            .session;
    co_await tools::node_call(services, project, {.action = "session_close", .session = writer}, actor);
    const auto told_after_close = co_await as("notice-reader", "read", {{"path", "over.cpp"}});
    expect(told_after_close.text.contains("notice: shared.txt changed by " + writer)) << told_after_close.text;
    // Removing a file another handle read tells that handle, and the removed path stays held, open to query.
    co_await as("notice-remover", "write", {{"path", "gone.txt"}, {"content", "bye\n"}});
    co_await as("notice-reader", "read", {{"path", "gone.txt"}});
    const auto removal = co_await as("notice-remover", "remove", {{"path", "gone.txt"}});
    expect(!removal.error) << removal.text;
    const auto told_removed = co_await as("notice-reader", "read", {{"path", "over.cpp"}});
    expect(told_removed.text.contains("notice: gone.txt")) << told_removed.text;
    const auto held_gone = co_await as("notice-reader", "query", {{"path", "gone.txt"}});
    expect(!held_gone.error && held_gone.text.contains("held by")) << held_gone.text;
    // A read of one scope does not stand in for another: after another handle changes f, a read of g alone leaves an edit
    // inside f checked against the revision f was read at.
    co_await as("range-writer", "write",
                {{"path", "ranges.cpp"}, {"content", "int f() {\n    int a = 1;\n    int b = 2;\n    return a + b;\n}\nint g() {\n    return 0;\n}\n"}});
    co_await as("range-reader", "read", {{"path", "ranges.cpp#f"}});
    const auto changed_f = co_await as("range-writer", "edit", {{"path", "ranges.cpp"}, {"old_string", "int b = 2;"}, {"new_string", "int b = 3;"}});
    expect(!changed_f.error) << changed_f.text;
    const auto range_writer =
        (co_await tools::node_call(services, project, {.action = "session_bind", .agent = tools::agent_key(actor, "range-writer")}, actor))
            .coordination.get()
            .session;
    co_await tools::node_call(services, project, {.action = "session_close", .session = range_writer}, actor);
    co_await as("range-reader", "read", {{"path", "ranges.cpp#g"}});
    // The edit inside g, the part read at the current revision, starts from it, and shows the handle g again, not f.
    const auto current = co_await as("range-reader", "edit", {{"path", "ranges.cpp"}, {"old_string", "return 0;"}, {"new_string", "return 5;"}});
    expect(!current.error) << current.text;
    const auto behind = co_await as("range-reader", "edit", {{"path", "ranges.cpp"}, {"old_string", "int a = 1;"}, {"new_string", "int a = 4;"}});
    expect(behind.error && behind.text.contains("stale_scope")) << behind.text;
    // replace_all over parts read at different revisions does not start from the newer one.
    co_await as("spread-writer", "write", {{"path", "spread.cpp"}, {"content", "int f() {\n    int b = 2;\n    return 0;\n}\nint g() {\n    return 0;\n}\n"}});
    co_await as("spread-reader", "read", {{"path", "spread.cpp#f"}});
    const auto changed_spread = co_await as("spread-writer", "edit", {{"path", "spread.cpp"}, {"old_string", "int b = 2;"}, {"new_string", "int b = 3;"}});
    expect(!changed_spread.error) << changed_spread.text;
    const auto spread_writer =
        (co_await tools::node_call(services, project, {.action = "session_bind", .agent = tools::agent_key(actor, "spread-writer")}, actor))
            .coordination.get()
            .session;
    co_await tools::node_call(services, project, {.action = "session_close", .session = spread_writer}, actor);
    co_await as("spread-reader", "read", {{"path", "spread.cpp#g"}});
    const auto spread =
        co_await as("spread-reader", "edit", {{"path", "spread.cpp"}, {"old_string", "return 0;"}, {"new_string", "return 7;"}, {"replace_all", true}});
    expect(spread.error && spread.text.contains("stale_scope")) << spread.text;
    // Reading parts of a file does not stand for reading all of it: a whole write over a part another handle changed after the
    // first read is stale, however recent the last read.
    co_await as("part-writer", "write", {{"path", "parts.txt"}, {"content", "abc\ndef\n"}});
    co_await as("part-reader", "read", {{"path", "parts.txt:1"}});
    const auto changed_part = co_await as("part-writer", "edit", {{"path", "parts.txt"}, {"old_string", "abc"}, {"new_string", "XYZ"}});
    expect(!changed_part.error) << changed_part.text;
    const auto part_writer = (co_await tools::node_call(services, project, {.action = "session_bind", .agent = tools::agent_key(actor, "part-writer")}, actor))
                                 .coordination.get()
                                 .session;
    co_await tools::node_call(services, project, {.action = "session_close", .session = part_writer}, actor);
    co_await as("part-reader", "read", {{"path", "parts.txt:2"}});
    const auto overwrite = co_await as("part-reader", "write", {{"path", "parts.txt"}, {"content", ""}});
    expect(overwrite.error && overwrite.text.contains("stale_scope")) << overwrite.text;
    // Lines grep shows a handle count as read.
    co_await as("grep-writer", "write", {{"path", "grepped.cpp"}, {"content", "int f() {\n    int a = 1;\n    int b = 2;\n    return a + b;\n}\n"}});
    const auto grep_shown = co_await as("grep-reader", "grep", {{"pattern", "int a"}, {"path", "grepped.cpp"}});
    expect(!grep_shown.error && grep_shown.text.contains("grepped.cpp:2:")) << grep_shown.text;
    const auto changed_grepped = co_await as("grep-writer", "edit", {{"path", "grepped.cpp"}, {"old_string", "int b = 2;"}, {"new_string", "int b = 3;"}});
    expect(!changed_grepped.error) << changed_grepped.text;
    const auto grep_writer = (co_await tools::node_call(services, project, {.action = "session_bind", .agent = tools::agent_key(actor, "grep-writer")}, actor))
                                 .coordination.get()
                                 .session;
    co_await tools::node_call(services, project, {.action = "session_close", .session = grep_writer}, actor);
    const auto grepped = co_await as("grep-reader", "edit", {{"path", "grepped.cpp"}, {"old_string", "int a = 1;"}, {"new_string", "int a = 4;"}});
    expect(grepped.error && grepped.text.contains("stale_scope")) << grepped.text;
    // An edit reaching past the part read is still checked against that read.
    co_await as("wide-writer", "write", {{"path", "wide.cpp"}, {"content", "int f() {\n    int x = 1;\n    return x;\n}\n"}});
    co_await as("wide-reader", "read", {{"path", "wide.cpp:3"}});
    const auto changed_wide = co_await as("wide-writer", "edit", {{"path", "wide.cpp"}, {"old_string", "int x = 1;"}, {"new_string", "int x = 2;"}});
    expect(!changed_wide.error) << changed_wide.text;
    const auto wide_writer = (co_await tools::node_call(services, project, {.action = "session_bind", .agent = tools::agent_key(actor, "wide-writer")}, actor))
                                 .coordination.get()
                                 .session;
    co_await tools::node_call(services, project, {.action = "session_close", .session = wide_writer}, actor);
    const auto widened = co_await as("wide-reader", "edit", {{"path", "wide.cpp"}, {"old_string", "return x;\n}"}, {"new_string", "return x + 1;\n}"}});
    expect(widened.error && widened.text.contains("stale_scope")) << widened.text;
    // replace_all with shifted indentation replaces every place, however many.
    std::string indented;
    for (int i = 0; i < 9; ++i)
        indented += "    foo();\n";
    co_await as("indent-writer", "write", {{"path", "indented.txt"}, {"content", indented}});
    const auto shifted = co_await as("indent-writer", "edit",
                                     {{"path", "indented.txt"}, {"old_string", "        foo();"}, {"new_string", "        bar();"}, {"replace_all", true}});
    expect(!shifted.error) << shifted.text;
    const auto many_read = co_await as("indent-writer", "read", {{"path", "indented.txt"}});
    expect(!many_read.text.contains("foo")) << many_read.text;
    co_await as("indent-writer", "write", {{"path", "pairs.txt"}, {"content", "  foo();\n  foo();\n  foo();\n"}});
    const auto paired = co_await as("indent-writer", "edit",
                                    {{"path", "pairs.txt"}, {"old_string", "    foo();\n    foo();\n"}, {"new_string", "    bar();\n"}, {"replace_all", true}});
    expect(!paired.error) << paired.text;
    const auto pairs_read = co_await as("pairs-reader", "read", {{"path", "pairs.txt"}});
    const auto first_foo = pairs_read.text.find("foo();");
    expect(pairs_read.text.contains("bar();") && first_foo != std::string::npos && pairs_read.text.find("foo();", first_foo + 1) == std::string::npos)
        << pairs_read.text;
    // A later read of part of a scope does not stand for the rest of it: what another handle changed elsewhere stays unseen.
    co_await as("reread-writer", "write", {{"path", "reread.cpp"}, {"content", "int f() {\n    int a = 1;\n    int b = 2;\n    return a + b;\n}\n"}});
    co_await as("reread-reader", "read", {{"path", "reread.cpp"}});
    const auto changed_reread = co_await as("reread-writer", "edit", {{"path", "reread.cpp"}, {"old_string", "int b = 2;"}, {"new_string", "int b = 3;"}});
    expect(!changed_reread.error) << changed_reread.text;
    const auto reread_writer =
        (co_await tools::node_call(services, project, {.action = "session_bind", .agent = tools::agent_key(actor, "reread-writer")}, actor))
            .coordination.get()
            .session;
    co_await tools::node_call(services, project, {.action = "session_close", .session = reread_writer}, actor);
    co_await as("reread-reader", "read", {{"path", "reread.cpp:2"}});
    const auto partly = co_await as("reread-reader", "edit", {{"path", "reread.cpp"}, {"old_string", "int a = 1;"}, {"new_string", "int a = 4;"}});
    expect(partly.error && partly.text.contains("stale_scope")) << partly.text;
    // Reading the changed line too shows the handle everything it lacked.
    co_await as("reread-reader", "read", {{"path", "reread.cpp:3"}});
    const auto caught_up = co_await as("reread-reader", "edit", {{"path", "reread.cpp"}, {"old_string", "int a = 1;"}, {"new_string", "int a = 4;"}});
    expect(!caught_up.error) << caught_up.text;
    // A read still holds text another handle replaced entirely.
    co_await as("swap-writer", "write", {{"path", "swap.txt"}, {"content", "abc\ndef\n"}});
    co_await as("swap-reader", "read", {{"path", "swap.txt:2"}});
    const auto swapped = co_await as("swap-writer", "edit", {{"path", "swap.txt"}, {"old_string", "def"}, {"new_string", "XYZ"}});
    expect(!swapped.error) << swapped.text;
    const auto swap_writer = (co_await tools::node_call(services, project, {.action = "session_bind", .agent = tools::agent_key(actor, "swap-writer")}, actor))
                                 .coordination.get()
                                 .session;
    co_await tools::node_call(services, project, {.action = "session_close", .session = swap_writer}, actor);
    const auto swap = co_await as("swap-reader", "edit", {{"path", "swap.txt"}, {"old_string", "XYZ"}, {"new_string", "123"}});
    expect(swap.error && swap.text.contains("stale_scope")) << swap.text;
    // Search and line reads end lines at a lone carriage return alike.
    co_await as("cr-writer", "write", {{"path", "cr.txt"}, {"content", "abc\rdef\r"}});
    const auto cr_found = co_await as("cr-reader", "grep", {{"pattern", "def"}, {"path", "cr.txt"}});
    expect(!cr_found.error && cr_found.text.contains("2")) << cr_found.text;
    const auto cr_line = co_await as("cr-reader", "read", {{"path", "cr.txt:2"}});
    expect(cr_line.text.contains("2\tdef") && !cr_line.text.contains("abc")) << cr_line.text;
    // A read that ends where removed text stood did not show the removal.
    co_await as("gap-writer", "write", {{"path", "gap.cpp"}, {"content", "int f(int x) {\n++x;\nreturn x;\n}\n"}});
    co_await as("gap-reader", "read", {{"path", "gap.cpp"}});
    const auto gap_removed = co_await as("gap-writer", "edit", {{"path", "gap.cpp"}, {"old_string", "++x;"}, {"new_string", "x;"}});
    expect(!gap_removed.error) << gap_removed.text;
    const auto gap_writer = (co_await tools::node_call(services, project, {.action = "session_bind", .agent = tools::agent_key(actor, "gap-writer")}, actor))
                                .coordination.get()
                                .session;
    co_await tools::node_call(services, project, {.action = "session_close", .session = gap_writer}, actor);
    co_await as("gap-reader", "read", {{"path", "gap.cpp:1"}});
    const auto gap = co_await as("gap-reader", "edit", {{"path", "gap.cpp"}, {"old_string", "return x;"}, {"new_string", "return x + 1;"}});
    expect(gap.error && gap.text.contains("stale_scope")) << gap.text;
    // A read that ends where the replaced text begins did not show it.
    co_await as("edge-writer", "write", {{"path", "edge.txt"}, {"content", "abc\ndef\n"}});
    co_await as("edge-reader", "read", {{"path", "edge.txt:1"}});
    const auto changed_edge = co_await as("edge-writer", "edit", {{"path", "edge.txt"}, {"old_string", "def"}, {"new_string", "deF"}});
    expect(!changed_edge.error) << changed_edge.text;
    const auto edge_writer = (co_await tools::node_call(services, project, {.action = "session_bind", .agent = tools::agent_key(actor, "edge-writer")}, actor))
                                 .coordination.get()
                                 .session;
    co_await tools::node_call(services, project, {.action = "session_close", .session = edge_writer}, actor);
    const auto edge = co_await as("edge-reader", "edit", {{"path", "edge.txt"}, {"old_string", "deF"}, {"new_string", "dEF"}});
    expect(!edge.error) << edge.text;
    // A wait on a scope its holder then removes keeps watching where the scope was, and ends when the holder does.
    // It removes the file's only scope, so the file has no named scope left.
    co_await as("scope-holder", "write", {{"path", "scoped.cpp"}, {"content", "int drop() {\n    return 1;\n}\n"}});
    coroutine::scope watching;
    std::optional<mcp::tool_outcome> watched;
    auto watch = [&]() -> coroutine::task<> { watched = co_await as("scope-waiter", "wait_for", {{"path", "scoped.cpp#drop"}}); };
    watching.spawn(watch());
    // The test's wait gives up after a second; the first look happens well inside it.
    co_await execution::schedule_after(services.workers.io_context().get_scheduler(services.core), std::chrono::milliseconds{250});
    const auto dropped = co_await as("scope-holder", "edit", {{"path", "scoped.cpp"}, {"old_string", "int drop() {\n    return 1;\n}\n"}, {"new_string", ""}});
    expect(!dropped.error) << dropped.text;
    // Let the wait look at least once while the scope is gone.
    co_await execution::schedule_after(services.workers.io_context().get_scheduler(services.core), std::chrono::milliseconds{250});
    const auto holder = (co_await tools::node_call(services, project, {.action = "session_bind", .agent = tools::agent_key(actor, "scope-holder")}, actor))
                            .coordination.get()
                            .session;
    co_await tools::node_call(services, project, {.action = "session_close", .session = holder}, actor);
    co_await watching.join();
    expect(watched && !watched->error && watched->text.contains("released")) << (watched ? watched->text : std::string{});
}
auto observed_test(tools::services& services, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<> {
    const std::string project = "observe";
    const auto initial = co_await tools::selected(services, project, "main", "", actor);
    const auto host = std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "providers/python/runtime.py";
    std::ifstream script{host, std::ios::binary};
    if (!script)
        throw std::runtime_error("cannot read Python runtime host fixture");
    const std::string text{std::istreambuf_iterator<char>{script}, {}};
    const auto written = co_await tools::source_operations::run(
        services, {},
        {.project = project,
         .action = "apply",
         .observed = initial.version,
         .operation_id = std::string{"seed-python"},
         .changes =
             std::vector<tools::change>{{.kind = "create", .path = "runtime.py", .text = text},
                                        {.kind = "create", .path = "sample.py", .text = std::string{"def convert(value):\n    return str(value)\n"}},
                                        {.kind = "create", .path = "suite.py", .text = std::string{"from sample import convert\nassert convert(3) == '3'\n"}}}},
        note, actor);
    const auto source = co_await tools::selected(services, project, "main", written.version.value(), actor);
    content::manifest manifest;
    for (const auto& file : source.files)
        manifest.files.push_back({file.path, file.digest, file.size, file.executable});
    const semantic::snapshot pin{project, "main", source.version, manifest.id().str()};
    const auto base = co_await services.files.with_semantic(services.core, [pin](semantic::store& store) {
        semantic::shard shard;
        shard.unit = semantic::make_unit({{pin.project, "static", "ty", "evaluate", semantic::unit_kind::file, "sample.py"}, "ty"}, "static-context");
        const semantic::ownership owner{shard.unit.id, shard.unit.context};
        shard.identities = {{semantic::native_identity{pin.project, "sample", "ty", "source", "convert"}, "convert"}};
        shard.symbols = {{.id = "convert",
                          .ownership = owner,
                          .language = "python",
                          .domain = "source",
                          .module = "sample",
                          .name = "convert",
                          .qualified_name = "sample.convert",
                          .kind = "function"}};
        shard.occurrences = {{.id = "definition",
                              .ownership = owner,
                              .symbol = "convert",
                              .location = {.source = semantic::place{"sample.py", 0, 40}},
                              .roles = {std::string{"definition"}},
                              .selection = semantic::place{"sample.py", 4, 11}}};
        auto id = store.publish_records({.snapshots = {pin}, .configuration = "static"}, {std::move(shard)}, {});
        store.make_current(id);
        return id;
    });
    auto run = [&]() -> coroutine::task<semantic::view_id> {
        const auto result = co_await tools::operation_call::run(services, {}, {.project = project, .operation = "test"}, note, actor);
        if (!result.ok || result.results.size() != 1 || result.results.front().runtime_observation_error ||
            result.results.front().runtime_observation_configurations != std::vector<std::string>{"static"})
            throw std::runtime_error("Python test observations were not published: " + config::write(result));
        co_return co_await services.files.with_semantic(services.core,
                                                        [project](semantic::store& store) { return store.current(project, "main", "static").value(); });
    };
    auto inspect = [&](const semantic::view_id& view) -> coroutine::task<tools::language_query::output> {
        const tools::language_query::input query{.action = semantic::tool_action::make<"inspect">(),
                                                 .selector = semantic::selection{.name = semantic::named{"convert"}},
                                                 .include = std::vector<std::string>{"type"}};
        co_return co_await tools::language_query::read_view(services, project, view, query, actor, {});
    };
    const auto first = co_await run();
    const auto second = co_await run();
    for (const auto& view : {first, second}) {
        const auto inspected = co_await inspect(view);
        std::map<std::string, std::string, std::less<>> observed;
        for (const auto& range : inspected.typed_ranges)
            if (range.confidence == "runtime_observed" && range.observation)
                if (const auto type = std::ranges::find(inspected.types, range.type, &semantic::records::type::id); type != inspected.types.end() && type->name)
                    observed.emplace(range.observation->slot, *type->name);
        expect(inspected.typed_ranges.size() == 2u &&
               observed == std::map<std::string, std::string, std::less<>>{{"value", "builtins.int"}, {"return", "builtins.str"}});
    }
    const auto original = co_await inspect(base);
    expect(first != second && original.typed_ranges.empty());
}
auto published_calls(tools::services& services, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<> {
    const std::string project = "app", path = "call-site.c", configuration = "Query";
    const auto settings = config::resolve(*services.snapshot(), project);
    std::map<std::string, builds::configuration, std::less<>> builds;
    for (const auto& [name, entry] : settings.configs)
        builds.emplace(name, entry.build);
    const auto& profile = settings.analysis.at(configuration);
    const auto graph = language::expand(profile, builds, {}, settings.analysis_defaults);
    const auto environment = tools::language_query::environment_of(profile, builds, graph);
    const auto publish = [&](std::string source, std::string operation, std::string visibility, bool publish_partial) -> coroutine::task<std::string> {
        const auto saved =
            co_await fixture::write_file(services, {.project = project, .path = path, .content = source, .operation_id = std::move(operation)}, note, actor);
        const auto& revision = saved.version;
        const auto selected = co_await tools::selected(services, project, "main", revision, actor);
        content::manifest manifest;
        for (const auto& file : selected.files)
            manifest.files.push_back({file.path, file.digest, file.size, file.executable});
        const auto call = source.rfind("callee()");
        semantic::view view{.snapshots = {{project, "main", selected.version, manifest.id().str()}},
                            .configuration = configuration,
                            .effective_profile = {{semantic::input_kind::project_model, "analysis/configuration", environment}}};
        view.computation = language::computation{.profile = profile, .builds = builds, .toolchains = {}, .project = project, .dependencies = {}};
        semantic::shard shard;
        shard.unit = semantic::make_unit({{project, "source", "clice", "evaluate", semantic::unit_kind::file, path}, environment}, "call-context");
        shard.unit.coverage.available = {
            {.files = {path, "analysis.c"}, .contexts = {shard.unit.context}, .facts = {"symbols", "definitions", "references", "relations"}}};
        const semantic::ownership owner{shard.unit.id, shard.unit.context};
        for (const auto* name : {"caller", "callee"}) {
            shard.identities.push_back({semantic::native_identity{project, "calls", "clice", "source", name}, name});
            shard.symbols.push_back({.id = name,
                                     .ownership = owner,
                                     .language = "cpp",
                                     .domain = "source",
                                     .name = name,
                                     .qualified_name = name,
                                     .kind = "function",
                                     .visibility = std::string_view{name} == "callee" ? visibility : "public"});
        }
        auto call_owner = owner;
        call_owner.origin = {.provider = "clice", .kind = "source", .location = semantic::locator{.source = semantic::place{path, call, call + 6}}};
        shard.relations = {{.id = "call", .kind = "calls", .ownership = call_owner, .from = "caller", .to = "callee", .resolution = "resolved"}};
        co_await services.files.with_semantic(services.core,
                                              [view = std::move(view), shard = std::move(shard), publish_partial](semantic::store& store) mutable {
                                                  store.publish_records(view, {shard}, {});
                                                  if (publish_partial) {
                                                      shard.unit.coverage.available.front().files.pop_back();
                                                      store.make_current(store.publish_records(std::move(view), {std::move(shard)}, {}));
                                                  }
                                              });
        co_return selected.labels.get().revision_name;
    };
    const auto from = co_await publish("int callee() { return 1; }\n\nint caller() { return callee(); }\n", "first-call-site", "public", false);
    const auto to = co_await publish("\n\nint callee() { return 2; }\n\nint caller() { return callee(); }\n", "shift-call-site", "private", true);
    tools::standard::bound query{services};
    const auto edges = co_await query.call(
        "symbol_relations",
        json::object{
            {"configuration", configuration}, {"action", "relations"}, {"version", to}, {"scope", json::object{{"files", json::array{path, "analysis.c"}}}}},
        note, actor, {.project = project});
    test::require(!edges.error && edges.data.has_value(), edges.text);
    const auto publication = edges.data->to_object().value();
    const auto coverage = json::from_value<semantic::coverage>(publication.get("coverage").value()).value();
    expect(edges.text.contains("caller → callee (call-site.c:5)") && coverage.missing.empty() && coverage.available.size() == 1u &&
           coverage.available.front().files == std::vector<std::string>{path, "analysis.c"})
        << edges.text << json::write(coverage);
    const auto impact = co_await query.call(
        "symbol_check", json::object{{"configuration", configuration}, {"action", "impact"}, {"from", from}, {"to", to}, {"direction", "incoming"}}, note,
        actor, {.project = project});
    expect(!impact.error && impact.text.contains("caller → callee (call-site.c:3)") && impact.text.contains("caller → callee (call-site.c:5)")) << impact.text;
    co_await fixture::remove_file(services, {.project = project, .path = path, .operation_id = "cleanup-call-site"}, note, actor);
}
auto worker_loop(ctx& io, std::uint16_t port, replica::service& worker) -> coroutine::task<> {
    auto run_operation = [&]() -> coroutine::task<> {
        auto sock = co_await io::connect(io, {net::ip::address_v4{{127, 0, 0, 1}}, port});
        transport::channel<native::socket> chan{sock};
        transport::dispatcher<native::socket> dispatch;
        const auto runtime = toolchain::inspect(host::resolve_tools(test::toolset(), toolchain::required_tools()), {});
        worker.set_runtime(runtime);
        worker.install(dispatch, 0);
        co_await chan.post(jobs::hello{.name = "source-test-worker",
                                       .platform = {.os = "linux", .arch = "x86_64"},
                                       .max_inflight = 4,
                                       .protocol = jobs::protocol_version,
                                       .tools = runtime.tools,
                                       .toolchain_id = std::string(64, 'a'),
                                       .capabilities = toolchain::capabilities(runtime)});
        auto run_handlers = [&](coroutine::scope& handlers) -> coroutine::task<> {
            static constexpr auto run_child = [](ctx& io, auto& channel) -> coroutine::task<> {
                for (;;) {
                    co_await execution::schedule_after(io, 2s);
                    co_await channel.post(jobs::heartbeat{});
                }
            };
            handlers.spawn(run_child(io, chan));
            co_await chan.pump([&](const transport::frame& frame) { handlers.spawn(dispatch.handle(chan, frame)); });
        };
        co_await coroutine::with_scope(std::move(run_handlers));
    };
    co_await worker.run(0, run_operation());
}
static constexpr auto cases = [] {
    "a bounded diagnostic overview disambiguates contexts at the same source position"_test = [] {
        json::array diagnostics;
        for (const auto context : {"ctx1", "ctx2"}) {
            diagnostics.emplace_back(json::object{
                {"code", "fixture"},
                {"message", std::string(800, '"')},
                {"ownership", json::object{{"context", context}}},
                {"location", json::object{{"source", json::object{{"path", "shared.h"}}}, {"position", json::object{{"line", 3}, {"column", 1}}}}}});
        }
        const json::value original = json::object{

            {"version", "@1"},
            {"status", "partial"},
            {"message", std::string(4000, 'x')},
            {"coverage", json::to_value(semantic::coverage{
                             .available = {{.files = {"shared.h", "unrelated.h"}, .contexts = {"ctx1", "ctx2"}, .facts = {"diagnostics"}}},
                             .missing = {{.reason = "selected files", .excluded_files = std::vector<std::string>{"shared.h", "unrelated.h"}}}})},
            {"diagnostics", std::move(diagnostics)}};
        auto wire = original;
        constexpr auto budget = 2400u;
        const json::object query{{"project", "app"}, {"version", "@1"}, {"action", "diagnostics"}};
        expect(overview::present(wire, "app", "symbol_check", "diagnostics", query, budget, true) == overview::presentation::overview);
        expect(overview::wire_bytes(wire, "symbol_check") <= budget);
        const auto summary = wire.to_object()->get("overview")->to_object().value();
        const auto groups = summary.get("groups")->to_array().value();
        test::require(summary.get("matches")->to_int64() == 2 && groups.size() == 2, json::write(wire));
        expect(summary.get("covered")->to_array()->size() == 1u) << json::write(wire);
        for (const auto& group : groups) {
            const auto select = group.to_object()->get("select")->to_object().value();
            const auto range = json::from_value<overview::bounds>(select.get("range").value()).value();
            auto focused = original;
            expect(overview::restrict_to(focused, "app", "diagnostics", range) == 1u && range.first.context && range.first.context == range.last.context);
            const auto coverage = json::from_value<semantic::coverage>(focused.to_object()->get("coverage").value()).value();
            expect(coverage.missing.empty() && focused.to_object()->get("status")->to_string() == "complete" && coverage.available.size() == 1u &&
                   coverage.available.front().files == std::vector<std::string>{"shared.h"} &&
                   coverage.available.front().contexts == std::vector<std::string>{*range.first.context})
                << json::write(coverage);
        }
    };
    "gateway source tools and builds share project revisions"_test = [] {
        test::scratch tmp{"source"};
        config::document configuration;
        configuration.limits.max_file_bytes = 16777216;
        // wait_for answers waiting after one second.
        configuration.limits.wait_seconds = 1;
        auto& project = configuration.projects["app"];
        project.ignore = {".git"};
        project.build_configurations["Dev"] = fixture::cmake("build/dev", "cc");
        project.build_configurations["print"] =
            fixture::commands({"python", "-c", "import sys; from pathlib import Path; sys.stdout.buffer.write(Path('src/message.txt').read_bytes())"});
        project.default_configurations = {"print"};
        configuration.projects["tiny"] = {};
        configuration.projects["surface"] = {};
        configuration.projects["full"] = {};
        auto observed = fixture::commands(
            {"python", "-c", "pass"}, {},
            {"python", "-I", "runtime.py", "harvest", "sample", "--function", "convert", "--test-module", "suite", "--output", "observed.json"});
        fixture::options<"command">(observed.builders.at("main")).operations.at("test").outputs["observations"] = {.type = "python-runtime",
                                                                                                                   .path = "observed.json"};
        configuration.projects["observe"].build_configurations["python"] = std::move(observed);
        configuration.projects["observe"].default_configurations = {"python"};
        config::validate(configuration);
        config::slots config{1, std::make_shared<const config::document>(std::move(configuration))};
        cores::io_context<native::context> rt{1};
        execution::thread_pool gateway_disk{2}, source_disk{2}, worker_disk{2};
        source_server::service source{rt, tmp.dir / "source", source_disk};
        routing::router router{rt};
        replica::service worker{
            rt,
            replica::options{
                .root = tmp.dir / "replica",
                .worker = "source-test-worker",
                .tools = test::toolset(),
                .runtime = {.id = std::string(64, 'a'), .platform = "test-platform", .executables = {{test::toolset().at("python"), "python-object"}}}},
            worker_disk};
        // Posted ledger work belongs to rt and can finish after the test coroutine exits.
        std::unique_ptr<storage::registry> registry_owner;
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            auto sources = native::listener{io, {net::ip::address_v4::loopback(), 0}};
            auto workers = native::listener{io, {net::ip::address_v4::loopback(), 0}};
            registry_owner = std::make_unique<storage::registry>(rt, tmp.dir / "state", config, gateway_disk,
                                                                 net::ip::tcp::endpoint{net::ip::address_v4{{127, 0, 0, 1}}, sources.local_endpoint().port()});
            auto& registry = *registry_owner;
            tools::services services{config.slot(0), router, registry, 0};
            tools::backlog queue{rt, services};
            services.queue = queue;
            mcp::notifier note;
            const worlds::actor tester{.issuer = "token", .user = "tester", .caller = "test-suite", .role = "owner"};
            auto run_children_2 = [&](coroutine::scope& children) -> coroutine::task<> {
                static constexpr auto run_child_2 = [](auto& io, auto& listener, auto& source, auto& scope) -> coroutine::task<> {
                    for (;;) {
                        auto [connection, peer] = co_await net::async_accept(listener);
                        scope.spawn(source.serve(io, std::move(connection), 0));
                    }
                };
                children.spawn(run_child_2(io, sources, source, children));
                children.spawn(worker_loop(io, workers.local_endpoint().port(), worker));
                children.spawn(queue.serve(io));
                auto [worker_connection, worker_peer] = co_await net::async_accept(workers);
                children.spawn(router.workers(0).admit(io, std::move(worker_connection)));
                while (!router.workers(0).holds({}))
                    co_await execution::schedule_after(io, 1ms);
                co_await observed_test(services, note, tester);
                co_await surface_test(services, note, tester);
                auto line = [&](tools::source_operations::input in) -> coroutine::task<tools::source_operations::output> {
                    if (in.action.value() == "restore" && !in.project.value()) {
                        auto document = *config.current(0);
                        const auto name = "package-" + in.operation_id.value().value();
                        if (!document.projects.contains(name)) {
                            document.projects.emplace(name, config::settings{});
                            config.set(0, std::make_shared<const config::document>(std::move(document)));
                        }
                        in.project = name;
                    } else if (!in.project.value())
                        in.project = "app";
                    co_return co_await tools::source_operations::run(services, {}, std::move(in), note, tester);
                };
                auto refused = [&](auto run) -> coroutine::task<std::string> {
                    try {
                        co_await run();
                    } catch (const tools::tool_error& e) {
                        co_return e.code;
                    }
                    co_return std::string{};
                };
                auto written = co_await fixture::write_file(services,
                                                            {.project = "app",
                                                             .path = "src/"
                                                                     "message.txt",
                                                             .content = "hello "
                                                                        "source\n",
                                                             .operation_id = "write-2"},
                                                            note, tester);
                auto read = co_await fixture::read_file(services,
                                                        {.project = "app",
                                                         .path = "src/"
                                                                 "message.txt"},
                                                        note, tester);
                expect(read.content == "hello source\n" && read.version == written.version);
                auto edit_input = fixture::edit_input{
                    .project = "app", .path = "src/message.txt", .old_string = "hello", .new_string = "hello again", .operation_id = "text-edit"};
                auto edited = co_await fixture::edit_text(services, edit_input, note, tester);
                auto repeated = co_await fixture::edit_text(services, edit_input, note, tester);
                expect(!edited.replayed && repeated.replayed && repeated.receipt == edited.receipt);
                co_await fixture::write_file(services, {.project = "app", .path = "src/message.txt", .content = "hello source\n", .operation_id = "write-3"},
                                             note, tester);
                auto first = co_await tools::operation_call::run(services, {}, {.project = "app", .operation = "build"}, note, tester);
                expect(first.ok && first.results.at(0).steps.at(0).output == "hello source\n") << config::write(first);
                expect(first.results.at(0).bytes_sent == 13u && first.worldline == "main");
                auto cached = co_await tools::operation_call::run(services, {}, {.project = "app", .operation = "build"}, note, tester);
                expect(cached.ok && cached.results.at(0).steps.at(0).output == "hello source\n" && cached.results.at(0).bytes_sent == 13u)
                    << "an equal build "
                       "answers from the "
                       "first one's result";
                auto fresh = co_await tools::operation_call::run(services, {}, {.project = "app", .operation = "build", .fresh = true}, note, tester);
                expect(fresh.ok && fresh.results.at(0).bytes_sent == 0u) << "a fresh build runs "
                                                                            "again, on the worker "
                                                                            "that has the files";
                auto pinned =
                    co_await tools::operation_call::run(services, {}, {.project = "app", .operation = "build", .version = first.revision}, note, tester);
                co_await fixture::edit_text(
                    services, {.project = "app", .path = "src/message.txt", .old_string = "hello", .new_string = "goodbye", .operation_id = "edit-4"}, note,
                    tester);
                auto changed = co_await tools::operation_call::run(services, {}, {.project = "app", .operation = "build"}, note, tester);
                expect(changed.ok && changed.results.at(0).steps.at(0).output == "goodbye source\n");
                expect(changed.results.at(0).bytes_sent == 15u);
                auto older = co_await tools::operation_call::run(
                    services, {}, {.project = "app", .operation = "build", .version = pinned.revision_label.value()}, note, tester);
                expect(older.ok && older.results.at(0).steps.at(0).output == "hello source\n") << "a pinned revision "
                                                                                                  "builds exactly that "
                                                                                                  "revision";
                auto hits = co_await fixture::search_files(services, {.project = "app", .query = "source"}, note, tester);
                expect(hits.matches.size() == 1u && hits.matches.at(0).path == "src/message.txt");
                auto listed = co_await fixture::list_files(services, {.project = "app"}, note, tester);
                expect(listed.files.size() == 1u);
                co_await fixture::move_file(services, {.project = "app", .from = "src/message.txt", .to = "src/moved.txt", .operation_id = "move-5"}, note,
                                            tester);
                auto moved = co_await fixture::read_file(services, {.project = "app", .path = "src/moved.txt"}, note, tester);
                expect(moved.content == "goodbye source\n");
                auto run_operation_24 = [&]() -> coroutine::task<> {
                    co_await fixture::write_file(services, {.project = "app", .path = "../escaped", .content = "x", .operation_id = "write-6"}, note, tester);
                };
                auto escaped = co_await refused(std::move(run_operation_24));
                expect(escaped == "invalid_record") << escaped;
                auto run_operation_23 = [&]() -> coroutine::task<> {
                    co_await fixture::write_file(
                        // NOLINTNEXTLINE(bugprone-string-constructor):
                        // one byte over
                        // the 16 MiB limit
                        // on purpose
                        services, {.project = "app", .path = "too-big", .content = std::string(16777217, 'x'), .operation_id = "write-7"}, note, tester);
                };
                auto oversized = co_await refused(std::move(run_operation_23));
                expect(oversized == "resource_limit") << oversized;
                co_await fixture::write_file(services, {.project = "app", .path = "big.bin", .content = std::string(9u << 20, 'z'), .operation_id = "write-8"},
                                             note, tester);
                auto multipart = co_await tools::operation_call::run(services, {}, {.project = "app", .operation = "build"}, note, tester);
                expect(!multipart.ok && multipart.results.at(0).bytes_sent == (9u << 20));
                co_await fixture::remove_file(services, {.project = "app", .path = "big.bin", .operation_id = "remove-9"}, note, tester);
                auto history = co_await registry.with_ledger(0, [](usage::ledger& ledger, const auto&) { return ledger.builds("app", 20); });
                expect(history.size() == 4u && std::filesystem::exists(tmp.dir / "state/.source-usage/"
                                                                                 "events.jsonl"))
                    << "builds equal to "
                       "earlier ones ran "
                       "once: "
                    << history.size();
                co_await fixture::move_file(services, {.project = "app", .from = "src/moved.txt", .to = "src/message.txt", .operation_id = "move-10"}, note,
                                            tester);
                auto other = tester;
                other.user = "build-reader";
                other.caller = "build-reader";
                auto shared_build =
                    co_await tools::operation_call::run(services, {}, {.project = "app", .operation = "build", .version = pinned.revision}, note, other);
                expect(shared_build.ok && shared_build.revision_label.value() == pinned.revision_label.value());
                expect(shared_build.results.at(0).snapshot == shared_build.revision);
                auto shared_calls = co_await registry.with_ledger(0, [](usage::ledger& ledger, const auto&) { return ledger.events(0, 10000); });
                expect(std::ranges::any_of(shared_calls.events,
                                           [&](const auto& event) {
                                               return event.call && event.call->actor == worlds::identity_key(other) && event.call->worldline == "main" &&
                                                      event.call->operation == "build" && event.call->reuse == "cache";
                                           }))
                    << "equal source "
                       "manifests share "
                       "builds across actors, "
                       "with independent call "
                       "records";

                // Two identical requests in
                // flight at once: one writes,
                // the other answers from its
                // receipt.
                fixture::write_input twice{.project = "app", .path = "src/twice.txt", .content = "once\n", .operation_id = "twice"};
                std::vector<tools::mutation> answers;
                std::vector<std::string> failures;
                auto run_both = [&](coroutine::scope& both) -> coroutine::task<> {
                    for (int i = 0; i < 2; ++i) {
                        static constexpr auto run_child = [](auto& services, auto in, auto& note, auto& tester, auto& answers,
                                                             auto& failures) -> coroutine::task<> {
                            try {
                                answers.push_back(co_await fixture::write_file(services, std::move(in), note, tester));
                            } catch (const tools::tool_error& e) {
                                failures.push_back(e.code + ": " + e.what());
                            } catch (const std::exception& e) {
                                failures.push_back(e.what());
                            }
                        };
                        both.spawn(run_child(services, twice, note, tester, answers, failures));
                    }
                    co_await both.join();
                };
                co_await coroutine::with_scope(std::move(run_both));
                expect(failures.empty()) << (failures.empty() ? std::string{} : failures.front());
                test::require(answers.size() == 2u, "both concurrent edits "
                                                    "must return receipts");
                expect(std::ranges::count(answers, true, &tools::mutation::replayed) == 1);
                expect(answers.front().receipt == answers.back().receipt);
                co_await fixture::remove_file(services, {.project = "app", .path = "src/twice.txt", .operation_id = "remove-13"}, note, tester);
                // Small limits for project
                // tiny; the workspace has one
                // set of limits, so they are
                // put back afterwards.
                auto roomy = config.current(0);
                auto with_limits = [&](config::limits limits) {
                    auto changed = *roomy;
                    changed.limits = limits;
                    config.set(0, std::make_shared<const config::document>(std::move(changed)));
                };
                with_limits({.max_file_bytes = 64, .max_project_bytes = 100});
                auto tiny = [&](tools::source_operations::input in) -> coroutine::task<tools::source_operations::output> {
                    in.project = std::string{"tiny"};
                    co_return co_await tools::source_operations::run(services, {}, std::move(in), note, tester);
                };
                co_await fixture::write_file(services, {.project = "tiny", .path = "full.txt", .content = std::string(64, 'x'), .operation_id = "write-14"},
                                             note, tester);
                auto full = co_await tiny({.action = "inspect"});
                auto resize = [&](std::string id, std::uint64_t count, std::string text) {
                    return tiny({.action = "apply",
                                 .observed = full.version,
                                 .operation_id = std::move(id),
                                 .changes = std::vector<tools::change>{
                                     {.kind = std::string{"edit"}, .path = "full.txt", .offset = std::uint64_t{0}, .count = count, .text = std::move(text)}}});
                };
                auto run_operation_21 = [&]() -> coroutine::task<> { co_await resize("grow", 0, "x"); };
                auto grown = co_await refused(std::move(run_operation_21));
                expect(grown == "resource_limit") << "an edit cannot grow a "
                                                     "file past the file "
                                                     "limit: "
                                                  << grown;
                co_await resize("same-size", 1, "y");
                // A package whose file is past
                // the project's file limit is
                // refused before anything is
                // created.
                auto tiny_packages = tmp.dir / "source/.packages";
                auto big = std::string(100, 'b');
                test::spit(tiny_packages / "big/blobs" / content::hash_of(big).view(), big);
                test::spit(
                    tiny_packages / "big/manifest.json",
                    std::format(
                        R"({{"format":1,"project":"tiny","version":"v","exported_at":0,"files":[{{"path":"big.txt","digest":"{}","kind":"text","size":100,"executable":false}}]}})",
                        content::hash_of(big)));
                auto run_operation_20 = [&]() -> coroutine::task<> {
                    co_await tiny({.action = "restore",
                                   .operation_id = std::string{"restore-"
                                                               "big"},
                                   .package = std::string{"big"}});
                };
                auto too_big = co_await refused(std::move(run_operation_20));
                expect(too_big == "resource_limit") << too_big;
                auto after_refusal = co_await tiny({.action = "inspect"});
                expect(after_refusal.files && after_refusal.files->size() == 1u);
                // An empty package restores as
                // the first contribution that
                // answers to the caller's
                // operation.
                test::spit(tiny_packages / "empty/manifest.json", R"({"format":1,"project":"tiny","version":"v","exported_at":0,"files":[]})");
                std::filesystem::create_directories(tiny_packages / "empty/blobs");
                tools::source_operations::input restore_empty{.action = "restore",
                                                              .operation_id = std::string{"restore-"
                                                                                          "empty"},
                                                              .package = std::string{"empty"}};
                auto blank = co_await line(restore_empty);
                auto blank_receipt = co_await line({.project = "package-restore-"
                                                               "empty",
                                                    .action = "receipt",
                                                    .operation_id = std::string{"restore-"
                                                                                "empty"}});
                expect(blank_receipt.version == blank.version);
                std::filesystem::remove_all(tiny_packages / "empty");
                auto blank_again = co_await line(restore_empty);
                expect(*blank_again.replayed && blank_again.version == blank.version) << "a replay does not "
                                                                                         "read the package "
                                                                                         "again";
                auto run_operation_19 = [&]() -> coroutine::task<> {
                    co_await line({.action = "restore",
                                   .operation_id = std::string{"restore-"
                                                               "empty"},
                                   .package = std::string{"big"}});
                };
                auto other_package = co_await refused(std::move(run_operation_19));
                expect(other_package == "identity_conflict") << "an operation ID "
                                                                "answers only for its "
                                                                "own restore: "
                                                             << other_package;
                co_await fixture::remove_file(services, {.project = "tiny", .path = "full.txt", .operation_id = "drop"}, note, tester);
                co_await fixture::write_file(services, {.project = "tiny", .path = "other.txt", .content = std::string(64, 'o'), .operation_id = "other"}, note,
                                             tester);
                auto past_tiny = co_await tiny({.action = "history"});
                test::require(past_tiny.entries.has_value(), "tiny must return "
                                                             "contribution details");
                auto drop = std::ranges::find(*past_tiny.entries, std::string{"drop"}, &tools::source_operations::history_entry::operation_id);
                test::require(drop != past_tiny.entries->end(), "tiny history must "
                                                                "include the deletion: " +
                                                                    json::write(past_tiny));
                auto now_tiny = co_await tiny({.action = "inspect"});
                auto run_operation_18 = [&]() -> coroutine::task<> {
                    co_await tiny({.action = "reverse", .observed = now_tiny.version, .operation_id = std::string{"undrop"}, .target = drop->id});
                };
                auto restored = co_await refused(std::move(run_operation_18));
                expect(restored == "resource_limit") << "a reversal cannot "
                                                        "bring a project past "
                                                        "its limit: "
                                                     << restored;
                std::filesystem::remove_all(tiny_packages / "big");
                // A workspace whose
                // repositories reach its
                // storage limit takes no more
                // history, but its locks still
                // work.
                with_limits({.max_workspace_bytes = 1});
                auto run_operation_17 = [&]() -> coroutine::task<> {
                    co_await fixture::write_file(services, {.project = "full", .path = "a.txt", .content = "a", .operation_id = "full"}, note, tester);
                };
                auto stored_full = co_await refused(std::move(run_operation_17));
                expect(stored_full == "resource_limit") << stored_full;
                // A write that reaches the
                // limit commits; its replay
                // still answers, and the next
                // new write is refused.
                with_limits({.max_workspace_bytes = jobs::stored(co_await registry.usage(0, tester)) + 1});
                fixture::write_input filling{.project = "full", .path = "a.txt", .content = "a", .operation_id = "fills"};
                auto filled = co_await fixture::write_file(services, filling, note, tester);
                auto refilled = co_await fixture::write_file(services, filling, note, tester);
                expect(!filled.replayed && refilled.replayed && refilled.receipt == filled.receipt) << "a replay at the limit "
                                                                                                       "answers its receipt";
                // Below what the workspace
                // stores, whatever its
                // repositories' write-ahead
                // logs hold at the moment.
                with_limits({.max_workspace_bytes = 1});
                auto run_operation_16 = [&]() -> coroutine::task<> {
                    co_await fixture::write_file(services, {.project = "full", .path = "b.txt", .content = "b", .operation_id = "beyond"}, note, tester);
                };
                auto beyond = co_await refused(std::move(run_operation_16));
                expect(beyond == "resource_limit") << beyond;
                auto run_operation_15 = [&]() -> coroutine::task<> {
                    co_await tools::source_operations::run(services, {}, {.project = "full", .action = "export", .package = "copy"}, note, tester);
                };
                auto exported_full = co_await refused(std::move(run_operation_15));
                expect(exported_full == "resource_limit") << "an export counts "
                                                             "toward the "
                                                             "workspace's storage: "
                                                          << exported_full;
                if (std::filesystem::exists(tmp.dir / "source/.packages"))
                    for (auto& entry : std::filesystem::directory_iterator(tmp.dir / "source/"
                                                                                     ".packages"))
                        expect(!entry.path().filename().string().starts_with(".staging"
                                                                             "-"))
                            << "a refused "
                               "export leaves "
                               "nothing: "
                            << entry.path();
                config.set(0, roomy);
                auto used = co_await registry.usage(0, tester);
                const auto tiny_used = std::ranges::find(used.projects, std::string{"tiny"}, &jobs::project_usage::project);
                expect(tiny_used != used.projects.end() && tiny_used->source_bytes == 64u && tiny_used->storage_bytes > 64u) << json::write(used);
                // A preparation a worker can
                // take runs there, in a build
                // tree beside the builds; the
                // source keeps its receipt.
                {
                    auto with_analysis = *roomy;
                    language::stage analysis{.server = fixture::clice("python", {"-c", "raise "
                                                                                       "SystemExit("
                                                                                       "1)"}),
                                             .build_configuration = "Analysis",
                                             .inputs = {{"compilation_"
                                                         "database",
                                                         {language::build_input{"Analysi"
                                                                                "s",
                                                                                "db",
                                                                                "d"
                                                                                "b"}}}}};
                    builds::configuration analysis_build;
                    builds::config<"command"> command;
                    command.operations["prepare"] = {.argv = {"python", "-c",
                                                              "import json; "
                                                              "from pathlib "
                                                              "import Path; "
                                                              "Path('commands."
                                                              "json').write_"
                                                              "text(json.dumps("
                                                              "[{'directory':"
                                                              "str(Path.cwd()),"
                                                              "'file':'main.c',"
                                                              "'arguments':['"
                                                              "cc','-c','main."
                                                              "c']}]))"},
                                                     .outputs = {{"db",
                                                                  {"compilation_"
                                                                   "database",
                                                                   "commands."
                                                                   "json"}}}};
                    analysis_build.builders["main"] = builds::with<"command">{.options = command};
                    analysis_build.tasks["db"] = {.builder = "main", .operation = "prepare"};
                    analysis_build.operations["prepare"] = {.tasks = {"db"}};
                    analysis_build.outputs["db"] = {.task = "db", .output = "db"};
                    with_analysis.projects.at("app").build_configurations["Analysis"] = analysis_build;
                    // A server that exits at
                    // once: the survey fails,
                    // the preparation does
                    // not.
                    with_analysis.projects.at("app").analysis["Db"] = fixture::profile(analysis);
                    config.set(0, std::make_shared<const config::document>(std::move(with_analysis)));
                    language::request ask{.config = analysis, .builds = {{"Analysis", analysis_build}}};
                    auto first = co_await tools::prepare(services, {}, "app", "Db", "main", "", std::vector{ask}, {"main"}, tester);
                    expect(first.status == "prepared" && first.worker == "source-test-"
                                                                         "worker")
                        << config::write(first);
                    expect(first.inputs.size() == 1u && first.artifacts.size() == 1u && first.tree.contains("replica"));
                    expect(first.analysis == "failed" && first.analysis_error.has_value()) << "the survey's "
                                                                                              "failure is "
                                                                                              "reported";
                    auto slow = analysis;
                    auto slow_build = analysis_build;
                    slow.build_configuration = "Slow";
                    std::get<language::build_input>(slow.inputs
                                                        .at("compilation_"
                                                            "database")
                                                        .front())
                        .configuration = "Slow";
                    fixture::options<"command">(slow_build.builders["main"]).operations["prepare"].argv = {"python", "-c",
                                                                                                           "import time; "
                                                                                                           "time.sleep(5)"};
                    auto with_slow = *config.current(0);
                    with_slow.projects.at("app").analysis["Slow"] = fixture::profile(slow);
                    with_slow.projects.at("app").build_configurations["Slow"] = slow_build;
                    config.set(0, std::make_shared<const config::document>(std::move(with_slow)));
                    language::request cancelling{.config = slow, .builds = {{"Slow", slow_build}}};
                    auto cancelled = co_await coroutine::deadline(
                        io, 1s, tools::prepare(services, {}, "app", "Slow", "main", "", std::vector{cancelling}, {"main"}, tester));
                    expect(!cancelled);
                    // A worker preparation
                    // cannot rewrite tracked
                    // source files.
                    auto mutating = analysis;
                    auto mutating_build = analysis_build;
                    mutating.build_configuration = "Rewrite";
                    std::get<language::build_input>(mutating.inputs
                                                        .at("compilation_"
                                                            "database")
                                                        .front())
                        .configuration = "Rewrite";
                    builds::config<"command"> rewrite;
                    rewrite.operations["prepare"] = {.argv = {"python", "-c",
                                                              "import json; "
                                                              "from pathlib "
                                                              "import Path; "
                                                              "Path('commands."
                                                              "json').write_"
                                                              "text(json.dumps("
                                                              "[{'directory':"
                                                              "str(Path.cwd()),"
                                                              "'file':'main.c',"
                                                              "'arguments':['"
                                                              "cc','-c','main."
                                                              "c']}])); "
                                                              "Path('src/"
                                                              "message.txt')."
                                                              "write_text('"
                                                              "changed')"},
                                                     .outputs = {{"db",
                                                                  {"compilation_"
                                                                   "database",
                                                                   "commands."
                                                                   "json"}}}};
                    mutating_build.builders["main"] = builds::with<"command">{.options = rewrite};
                    auto with_mutation = *config.current(0);
                    with_mutation.projects.at("app").analysis["Rewrite"] = fixture::profile(mutating);
                    with_mutation.projects.at("app").build_configurations["Rewrite"] = mutating_build;
                    config.set(0, std::make_shared<const config::document>(std::move(with_mutation)));
                    language::request rewriting{.config = mutating, .builds = {{"Rewrite", mutating_build}}};
                    auto refused = co_await tools::prepare(services, {}, "app", "Rewrite", "main", "", std::vector{rewriting}, {"main"}, tester);
                    expect(refused.status == "worker_failed" && refused.error.contains("changed tracked "
                                                                                       "file"))
                        << config::write(refused);
                    co_await fixture::write_file(services,
                                                 {.project = "app",
                                                  .path = "analysis.c",
                                                  .content = "int probe() "
                                                             "{ return 0; "
                                                             "}\n",
                                                  .operation_id = "analysis-"
                                                                  "source"},
                                                 note, tester);
                    auto query_config = analysis;
                    auto query_build = analysis_build;
                    query_config.build_configuration = "Query";
                    std::get<language::build_input>(query_config.inputs
                                                        .at("compilation_"
                                                            "database")
                                                        .front())
                        .configuration = "Query";
                    query_config.server = fixture::clice("python");
                    const std::string language_server =
                        R"python(import json, sys
from pathlib import Path
from urllib.parse import urlparse
from urllib.request import url2pathname

def publication(path):
    location = {'path': path, 'begin': 4, 'end': 9}
    symbol = 'extra' if Path(path).name == 'analysis-extra.c' else 'probe'
    return {
        'column_encoding': 'utf8', 'complete': True, 'dependencies': [path], 'absent': [], 'directories': [],
        'tools': {'executables': [], 'complete': True},
        'configurations': {'commands': {}, 'complete': False},
        'symbols': [{'id': symbol, 'name': symbol, 'qualified_name': symbol, 'kind': 'variable',
                     'modifiers': [], 'visibility': 'public', 'parameters': [], 'attributes': [], 'extensions': {}}],
        'types': [], 'scopes': [], 'relations': [], 'typed_ranges': [], 'typedRanges': [], 'identities': [symbol],
        'occurrences': [
            {'symbol': symbol, 'role': 'Definition', 'location': location, 'candidates': [], 'resolution': 'resolved', 'roles': []},
            {'symbol': symbol, 'role': 'Reference', 'location': location, 'candidates': [], 'resolution': 'resolved', 'roles': ['read']},
        ],
        'diagnostics': [{'code': 'fixture', 'severity': 'error', 'message': 'fixture diagnostic' + (' extra' * 2500 if symbol == 'extra' else ''),
                         'location': {'path': path, 'begin': 0, 'end': 3}}],
    }

if Path(sys.argv[0]).name == 'index':
    print(json.dumps({'failed': []}))
    sys.exit(0)
if Path(sys.argv[0]).name == 'query':
    paths = ['analysis.c']
    if Path('analysis-extra.c').is_file():
        paths.append('analysis-extra.c')
    if sys.argv[1] == 'project-files':
        result = {'files': [{'path': path, 'translationUnit': True, 'translationUnits': [path], 'configuration': {}} for path in paths]}
    elif sys.argv[1] == 'semantic-contributions':
        result = [{'path': path, 'contributions': [{'key': 'records', 'kind': 'records', 'file': path, 'value': 'fixture-records'}]}
                  for path in paths if '--all' in sys.argv or path in sys.argv[2:]]
    else:
        result = publication(sys.argv[2])
    print(json.dumps({'result': result, 'stale': []}))
    sys.exit(0)

def send(value):
    body = json.dumps(value).replace('"column_encoding":', '"columnEncoding":').replace('"qualified_name":', '"qualifiedName":').encode()
    sys.stdout.buffer.write(b'Content-Length: %d\r\n\r\n' % len(body) + body)
    sys.stdout.buffer.flush()

while True:
    length = 0
    while True:
        line = sys.stdin.buffer.readline()
        if not line:
            sys.exit(0)
        if not line.strip():
            break
        if line.lower().startswith(b'content-length:'):
            length = int(line.split(b':')[1])
    message = json.loads(sys.stdin.buffer.read(length))
    method = message.get('method')
    if method == 'exit':
        break
    if 'id' not in message:
        continue
    result = None
    if method == 'initialize':
        result = {'capabilities': {'documentSymbolProvider': True, 'definitionProvider': True, 'referencesProvider': True, 'diagnosticProvider': {'interFileDependencies': False, 'workspaceDiagnostics': False}}}
    elif method == 'clice/semanticExport':
        result = publication(url2pathname(urlparse(message['params']['uri']).path))
    elif method == 'textDocument/diagnostic':
        result = {'kind': 'full', 'items': [{'range': {'start': {'line': 0, 'character': 0}, 'end': {'line': 0, 'character': 3}},
                                             'severity': 1, 'code': 'fixture', 'message': 'fixture diagnostic'}]}
    send({'jsonrpc': '2.0', 'id': message['id'], 'result': result})
)python";
                    auto& argv = fixture::options<"command">(query_build.builders["main"]).operations["prepare"].argv;
                    argv.back() += "; import time; "
                                   "time.sleep(0.1); "
                                   "[Path(name).write_"
                                   "text(" +
                                   json::write(language_server) +
                                   ") for name in "
                                   "('serve', 'index', "
                                   "'query')]";
                    fixture::options<"command">(query_build.builders["main"]).operations["build"] = {.argv = {"python", "-c",
                                                                                                              "from pathlib "
                                                                                                              "import Path; "
                                                                                                              "assert "
                                                                                                              "Path('serve')."
                                                                                                              "is_file(); "
                                                                                                              "print('warm "
                                                                                                              "build tree')"}};
                    query_build.tasks["build"] = {.builder = "main", .operation = "build"};
                    query_build.operations["build"] = {.tasks = {"build"}};
                    auto with_query = *config.current(0);
                    with_query.projects.at("app").analysis["Query"] = fixture::profile(query_config);
                    with_query.projects.at("app").build_configurations["Query"] = query_build;
                    config.set(0, std::make_shared<const config::document>(std::move(with_query)));
                    const auto cold =
                        co_await tools::language_query::query(services,
                                                              {.project = "app",
                                                               .configuration = "Query",
                                                               .action = std::string{"inspec"
                                                                                     "t"},
                                                               .scope = tools::language_query::scope_filter{.files = std::vector<std::string>{"analysis.c"}}},
                                                              tester);
                    expect((cold.code == "analysis_"
                                         "pending" ||
                            cold.code == "analysis_in_"
                                         "progress") &&
                           cold.version && cold.configuration == "Query");
                    tools::language_query::output diagnostic, joined, symbols, extended;
                    auto query = [&](std::string action, tools::language_query::output& out, std::optional<std::string> path = {}) -> coroutine::task<> {
                        out = co_await tools::language_query::prepare_view(
                            services, {},
                            {.project = "app",
                             .configuration = "Query",
                             .action = std::string{action},
                             .scope = tools::language_query::scope_filter{.files = path ? std::vector<std::string>{*path} : std::vector<std::string>{}}},
                            note, tester);
                    };
                    auto run_calls = [&](coroutine::scope& calls) -> coroutine::task<> {
                        calls.spawn(query("diagnostics", diagnostic));
                        for (int n = 0; n < 200; ++n) {
                            auto pending = co_await queue.list(0);
                            if (std::ranges::any_of(pending, [](const auto& job) { return job.configuration == "Query" && job.state != "done"; }))
                                break;
                            co_await execution::schedule_after(io, 1ms);
                        }
                        calls.spawn(query("diagnostics", joined, "analysis.c"));
                        calls.spawn(query("symbols", extended));
                        co_await calls.join();
                    };
                    co_await coroutine::with_scope(std::move(run_calls));
                    expect(joined.version == diagnostic.version && joined.analyzed && !joined.diagnostics.empty() && joined.diagnostics.size() == 1u);
                    expect(extended.analyzed && extended.reused_units == 0u && extended.items.size() == 1u) << json::write(extended);
                    symbols = co_await tools::language_query::query(services,
                                                                    {.project = "app",
                                                                     .version = extended.version.value(),
                                                                     .configuration = "Query",
                                                                     .action = std::string{"symbol"
                                                                                           "s"}},
                                                                    tester);
                    expect(diagnostic.analyzed && !diagnostic.stale);
                    expect(diagnostic.timings.preparation_seconds == 0 && diagnostic.timings.execution_seconds.value_or(-1) > 0);
                    expect(!diagnostic.diagnostics.empty() && diagnostic.diagnostics.size() == 1u);
                    if (!diagnostic.diagnostics.empty() && !diagnostic.diagnostics.empty())
                        expect(diagnostic.diagnostics.front().message == "[fixture] "
                                                                         "fixture "
                                                                         "diagnostic");
                    expect(symbols.status == "complete" && symbols.items.size() == 1u && symbols.items.front().name == "probe");
                    auto jobs = co_await queue.list(0);
                    expect(std::ranges::count(jobs, std::string{"Query"}, &tools::backlog::view::configuration) == 2);
                    auto cached = co_await tools::language_query::prepare_view(services, {},
                                                                               {.project = "app",
                                                                                .configuration = "Query",
                                                                                .action = std::string{"symb"
                                                                                                      "ol"
                                                                                                      "s"}},
                                                                               note, tester);
                    expect(cached.analyzed && cached.items.size() == 1u);
                    auto pinned_source = co_await line({.action = "inspect"});
                    auto reader = tester;
                    reader.user = "cache-reader";
                    reader.caller = "cache-reader";
                    auto shared = co_await tools::language_query::prepare_view(services, {.client_sync_seconds = 0.125},
                                                                               {.project = "app",
                                                                                .version = pinned_source.version,
                                                                                .configuration = "Query",
                                                                                .action = std::string{"symbol"
                                                                                                      "s"}},
                                                                               note, reader);
                    expect(shared.analyzed && shared.version && shared.revision_labels.value().at("app") == pinned_source.version);
                    expect(shared.timings.client_sync_seconds == 0.125);
                    expect(shared.timings.preparation_seconds == 0) << json::write(shared.timings);
                    auto records = co_await registry.with_ledger(0, [](usage::ledger& ledger, const auto&) { return ledger.events(0, 10000); });
                    expect(std::ranges::any_of(records.events,
                                               [&](const auto& event) {
                                                   return event.call && event.call->actor == worlds::identity_key(reader) &&
                                                          event.call->worldline == "mai"
                                                                                   "n" &&
                                                          event.call->reuse == "cach"
                                                                               "e" &&
                                                          event.call->timings.client_sync_seconds == 0.125;
                                               }))
                        << "reusing analysis "
                           "for the same "
                           "revision records "
                           "the new caller";

                    auto warm = co_await tools::operation_call::run(
                        services, {}, {.project = "app", .operation = "build", .configurations = std::vector<std::string>{"Query"}}, note, tester);
                    expect(warm.ok && warm.results.front().steps.front().output.contains("warm build "
                                                                                         "tree"));
                    auto changed_environment = *config.current(0);
                    changed_environment.projects.at("app").build_configurations.at("Query").env["ANALYSIS_ENV"] = "changed";
                    config.set(0, std::make_shared<const config::document>(std::move(changed_environment)));
                    auto refreshed = co_await tools::language_query::prepare_view(services, {},
                                                                                  {.project = "app",
                                                                                   .configuration = "Quer"
                                                                                                    "y"},
                                                                                  note, tester);
                    expect(refreshed.analyzed && refreshed.environment != cached.environment);
                    auto activity = co_await registry.with_ledger(0, [](usage::ledger& ledger, const auto&) {
                        return ledger.builds("a"
                                             "p"
                                             "p",
                                             100);
                    });
                    const auto preparations = std::ranges::count_if(activity, [](const auto& event) {
                        return event.target == "Qu"
                                               "er"
                                               "y" &&
                               event.operation == "pr"
                                                  "ep"
                                                  "ar"
                                                  "e" &&
                               event.ok && !event.worker.empty();
                    });
                    expect(preparations == 3) << "expanded demand "
                                                 "and changed "
                                                 "inputs each start "
                                                 "a preparation: "
                                              << preparations;
                    const auto absent_symbol = co_await tools::language_query::prepare_view(
                        services, {},
                        {.project = "app",
                         .configuration = "Query",
                         .action = std::string{"definiti"
                                               "ons"},
                         .selector = semantic::selection{.name = semantic::named{.text = "absent", .path = "analysis.c"}}},
                        note, tester);
                    expect(absent_symbol.status == "complete" && absent_symbol.items.empty());
                    for (const auto& action : {"definitions", "references"}) {
                        auto locations = co_await tools::language_query::prepare_view(
                            services, {},
                            {.project = "app",
                             .configuration = "Query",
                             .action = std::string{action},
                             .selector = semantic::selection{.name = semantic::named{.text = "probe", .path = "analysis.c"}}},
                            note, tester);
                        std::vector<semantic::locator> found;
                        if (std::string_view{action} == "definitions") {
                            for (const auto& item : locations.items)
                                std::ranges::copy(item.definitions, std::back_inserter(found));
                        } else
                            for (const auto& row : locations.references)
                                found.push_back(row.location);
                        expect(locations.analyzed && found.size() == 1u);
                        if (!found.empty())
                            expect(found.front().source->path == "analysis."
                                                                 "c" &&
                                   found.front().position->line == 1u && found.front().position->column == 5u && found.front().position->end_column == 10u);
                    }
                    const auto prepared = co_await tools::operation_call::run(services, {},
                                                                              {.project = "app",
                                                                               .operation = "prepare_"
                                                                                            "analysis",
                                                                               .version = cold.version,
                                                                               .analysis = tools::language_query::preparation{.configuration = "Query"}},
                                                                              note, tester);
                    const tools::language_query::input fixed_source{.project = "app",
                                                                    .version = prepared.revision,
                                                                    .configuration = "Query",
                                                                    .action = std::string{"symbol"
                                                                                          "s"}};
                    const auto fixed = co_await tools::language_query::query(services, fixed_source, tester);
                    expect(prepared.ok && prepared.revision == cold.version && fixed.items.size() == 1u && !fixed.analyzed);
                    co_await registry.with_semantic(0, [view = *extended.view.value()](semantic::store& store) { store.make_current(view); });
                    const auto retained = co_await tools::language_query::query(services, fixed_source, tester);
                    expect(retained.view.value() && retained.environment == fixed.environment && retained.items.size() == 1u && !retained.analyzed);
                    auto diagnostic_query = fixed_source;
                    diagnostic_query.action = semantic::tool_action::make<"diagnostics">();
                    const auto before_lock = co_await tools::language_query::query(services, diagnostic_query, tester);
                    // A write by a bound handle holds the declaration it lands in; diagnostics at the pinned revision name that holder.
                    const auto handle =
                        (co_await services.files.node(services.core, "app", {.action = "session_bind", .agent = "diagnostic-writer"}, tester, false))
                            .coordination.get()
                            .session;
                    co_await tools::surface::read::run(services, {}, {.project = "app", .handle = handle, .path = "analysis.c"}, note, tester);
                    const auto held = co_await tools::surface::edit::run(services, {},
                                                                         {.project = "app",
                                                                          .handle = handle,
                                                                          .operation_id = "diagnostic-scope",
                                                                          .path = "analysis.c",
                                                                          .old_string = "int probe()",
                                                                          .new_string = "int probe(void)"},
                                                                         note, tester);
                    const auto locked = co_await tools::language_query::query(services, diagnostic_query, tester);
                    expect(locked.version == prepared.revision && !before_lock.diagnostics.empty() &&
                           locked.diagnostics.size() == before_lock.diagnostics.size() &&
                           std::ranges::equal(before_lock.diagnostics, locked.diagnostics, {}, &semantic::records::diagnostic::message,
                                              &semantic::records::diagnostic::message) &&
                           std::ranges::any_of(locked.diagnostics,
                                               [&](const auto& diagnostic) {
                                                   return diagnostic.location.lock && diagnostic.location.lock->session == handle &&
                                                          diagnostic.location.lock->path == "analysis.c";
                                               }))
                        << json::write(std::tie(held, before_lock.diagnostics, locked.diagnostics, locked.version, prepared.revision));
                    co_await services.files.node(services.core, "app", {.action = "session_close", .session = handle, .end_reason = "completed"}, tester,
                                                 false);
                    auto allowed = config.current(0);
                    auto denied = *allowed;
                    denied.limits.builds_per_hour = 0;
                    denied.projects.at("app").build_configurations.at("Query").env["ANALYSIS_ENV"] = "quota probe";
                    config.set(0, std::make_shared<const config::document>(std::move(denied)));
                    bool limited = false;
                    try {
                        co_await tools::language_query::prepare_view(services, {},
                                                                     {.project = "app",
                                                                      .configuration = "Quer"
                                                                                       "y"},
                                                                     note, tester);
                    } catch (const tools::tool_error& error) {
                        limited = error.code == "resource_limit";
                    }
                    expect(limited) << "language "
                                       "preparation "
                                       "observes the "
                                       "build quota";
                    config.set(0, allowed);
                    co_await fixture::write_file(services,
                                                 {.project = "app",
                                                  .path = "analysis-"
                                                          "extra.c",
                                                  .content = "int "
                                                             "extra;\n",
                                                  .operation_id = "analysis-"
                                                                  "extra"},
                                                 note, tester);
                    auto with_batches = *allowed;
                    with_batches.limits.search_max_matches = 1;
                    auto batched = query_config;
                    batched.execution.budget.units = 1;
                    with_batches.projects.at("app").analysis["Batched"] = fixture::profile(std::move(batched));
                    config.set(0, std::make_shared<const config::document>(std::move(with_batches)));
                    tools::operation_call::input batch{.project = "app",
                                                       .operation = "prepare_analysis",
                                                       .analysis = tools::language_query::preparation{.configuration = "Batched",
                                                                                                      .action = semantic::query_action::make<"symbo"
                                                                                                                                             "l"
                                                                                                                                             "s">()}};
                    batch.analysis.value()->budget = tools::language_query::wait_budget{0};
                    const auto waiting = co_await tools::operation_call::run(services, {.bounded_execution = true}, batch, note, tester);
                    test::require(waiting.status == "running" && waiting.retry, "analysis should "
                                                                                "return a job at the "
                                                                                "requested wait "
                                                                                "deadline");
                    auto follow = *waiting.retry;
                    auto follow_input = json::from_value<tools::operation_call::input>(follow).value();
                    follow_input.project = std::string{"app"};
                    const auto partial = co_await tools::operation_call::run(services, {.bounded_execution = true}, std::move(follow_input), note, tester);
                    expect(fatal(partial.analysis && partial.analysis->status == "partial")) << json::write(partial);
                    batch.version = partial.revision_label.value();
                    const auto complete = co_await tools::operation_call::run(services, {}, batch, note, tester);
                    const auto repeated = co_await tools::operation_call::run(services, {}, batch, note, tester);
                    const auto declarations = co_await tools::language_query::query(services,
                                                                                    {.project = "app",
                                                                                     .version = batch.version.value(),
                                                                                     .configuration = "Batched",
                                                                                     .action = std::string{"symb"
                                                                                                           "ol"
                                                                                                           "s"}},
                                                                                    tester);
                    expect(complete.analysis && complete.analysis->status == "complete" && complete.analysis->reused_units > 0 && repeated.analysis &&
                           repeated.analysis->status == "complete" && complete.revision == partial.revision && repeated.revision == complete.revision &&
                           declarations.items.size() == 2u && std::ranges::contains(declarations.items, "probe", &semantic::item::name) &&
                           std::ranges::contains(declarations.items, "extra", &semantic::item::name))
                        << json::write(std::tie(complete, repeated, declarations));
                    tools::standard::bound query_tools{services};
                    const auto before_budget = config.current(0);
                    auto bounded = *before_budget;
                    constexpr auto response_budget = 10000u;
                    bounded.limits.read_max_bytes = response_budget;
                    config.set(0, std::make_shared<const config::document>(std::move(bounded)));
                    const auto grouped = co_await query_tools.call("symbol_check",
                                                                   json::object{

                                                                       {"version", *batch.version.value()},
                                                                       {"configuratio"
                                                                        "n",
                                                                        "Batched"},
                                                                       {"action", "diagnostic"
                                                                                  "s"}},
                                                                   note, tester, {.project = "app"});
                    test::require(!grouped.error && grouped.data.has_value(), grouped.text);
                    const auto response_size = [](const mcp::tool_outcome& result) {
                        return json::write(mcp::tool_result{.content = {{.text = result.text}}, .isError = result.error, .structuredContent = result.data})
                            .size();
                    };
                    expect(response_size(grouped) <= response_budget);
                    const auto overview = grouped.data->to_object()->get("overview").value().to_object().value();
                    const auto groups = overview.get("groups").value().to_array().value();
                    test::require(overview.get("matches").value().to_int64().value() == 2 && groups.size() == 2, grouped.text);
                    const auto reference = groups.back().to_object()->get("select").value();
                    const auto narrowed = co_await query_tools.call("symbol_check", reference, note, tester, {.project = "app"});
                    test::require(!narrowed.error && narrowed.data.has_value(), narrowed.text);
                    const auto one = narrowed.data->to_object()->get("diagnostics").value().to_array().value();
                    expect(one.size() == 1u && narrowed.text.contains("analysis.c:1")) << narrowed.text;
                    config.set(0, before_budget);
                    auto delivered = co_await query_tools.call("symbol_inspect",
                                                               json::object{

                                                                   {"version", *batch.version.value()},
                                                                   {"configuratio"
                                                                    "n",
                                                                    "Batched"},
                                                                   {"action", "symbols"},
                                                                   {"export_all", true}},
                                                               note, tester, {.project = "app"});
                    test::require(!delivered.error && delivered.data.has_value(), delivered.text);
                    const auto summary = delivered.data->to_object().value();
                    const auto artifact = json::from_value<tools::query_artifact>(summary.get("artifact").value());
                    test::require(artifact && artifact->rows == 2u && summary.find("items") == summary.end(), delivered.text);
                    const auto digest = artifact->download.substr(artifact->download.find_last_of('/') + 1);
                    const auto stored = co_await registry.read_export(0, "app", {.digest = digest});
                    const auto& bytes = stored.parts.at(0).bytes;
                    const auto details = json::read<json::object>(std::string_view{reinterpret_cast<const char*>(bytes.data()), bytes.size()}).value();
                    const auto coverage = json::from_value<semantic::coverage>(details.get("coverage").value()).value();
                    expect(details.get("version").value().to_string().value() == *batch.version.value() &&
                           details.get("items").value().to_array().value().size() == 2u && bytes.size() == artifact->size && coverage.missing.empty())
                        << delivered.text;
                    co_await fixture::remove_file(services,
                                                  {.project = "app",
                                                   .path = "analysis-"
                                                           "extra.c",
                                                   .operation_id = "analysis-"
                                                                   "extra-"
                                                                   "cleanup"},
                                                  note, tester);
                    // grep reads the current state: a regular expression over the files a glob selects.
                    const auto source_matches = co_await query_tools.call("grep", json::object{{"pattern", "int[[:space:]]+"}, {"path", "analysis*.c"}}, note,
                                                                          tester, {.project = "app"});
                    expect(!source_matches.error && source_matches.text.contains("analysis.c:") && !source_matches.text.contains("analysis-extra.c"))
                        << source_matches.text;
                    const auto long_line = co_await fixture::write_file(services,
                                                                        {.project = "app",
                                                                         .path = "long."
                                                                                 "txt",
                                                                         .content = std::string(6000, 'x'),
                                                                         .operation_id = "search-"
                                                                                         "long-"
                                                                                         "line"},
                                                                        note, tester);
                    auto search_limits = *before_budget;
                    search_limits.limits.read_max_bytes = response_budget;
                    config.set(0, std::make_shared<const config::document>(std::move(search_limits)));
                    const auto long_match =
                        co_await query_tools.call("grep", json::object{{"path", "long.txt"}, {"pattern", "xx"}}, note, tester, {.project = "app"});
                    test::require(!long_match.error && long_match.data.has_value(), long_match.text);
                    // A matching line longer than the budget answers with counts per file.
                    expect(long_match.data->to_object()->get("counts").has_value() && response_size(long_match) <= response_budget) << long_match.text;
                    // A read the budget ends inside a line ending in a lone \r leaves that line to the next read.
                    co_await fixture::write_file(services,
                                                 {.project = "app",
                                                  .path = "cr-long.txt",
                                                  .content = std::string(5000, 'a') + "\r" + std::string(5000, 'b') + "\rcc",
                                                  .operation_id = "cr-long"},
                                                 note, tester);
                    const auto cr_first = co_await query_tools.call("read", json::object{{"path", "cr-long.txt"}}, note, tester, {.project = "app"});
                    expect(!cr_first.error && cr_first.text.contains("aaaa") && !cr_first.text.contains("bbbb") && cr_first.text.contains("cr-long.txt:2"))
                        << cr_first.text.substr(0, 200);
                    expect(response_size(cr_first) <= response_budget) << response_size(cr_first);
                    // A whole line ending in a lone \r that fits is shown whole.
                    co_await fixture::write_file(services,
                                                 {.project = "app",
                                                  .path = "cr-lines.txt",
                                                  .content = std::string(3000, 'a') + "\r" + std::string(3000, 'b') + "\rcc",
                                                  .operation_id = "cr-lines"},
                                                 note, tester);
                    const auto cr_whole = co_await query_tools.call("read", json::object{{"path", "cr-lines.txt"}}, note, tester, {.project = "app"});
                    expect(!cr_whole.error && !cr_whole.text.contains("bbbb") && !cr_whole.text.contains("longer than the read budget") &&
                           cr_whole.text.contains("cr-lines.txt:2-3") && response_size(cr_whole) <= response_budget)
                        << cr_whole.text.substr(cr_whole.text.size() - std::min<std::size_t>(cr_whole.text.size(), 200));
                    co_await fixture::remove_file(services, {.project = "app", .path = "cr-lines.txt", .operation_id = "cr-lines-cleanup"}, note, tester);
                    co_await fixture::remove_file(services, {.project = "app", .path = "cr-long.txt", .operation_id = "cr-long-cleanup"}, note, tester);
                    config.set(0, before_budget);
                    co_await fixture::remove_file(services,
                                                  {.project = "app",
                                                   .path = "long.txt",
                                                   .operation_id = "search-long-"
                                                                   "cleanup"},
                                                  note, tester);
                    co_await published_calls(services, note, tester);
                    for (const auto* action : {"prepare", "receipt"}) {
                        const auto request = "{\"project\":"
                                             "\"app\","
                                             "\"action\":" +
                                             json::write(std::string{action}) + "}";
                        expect(!json::read<tools::language_query::input>(request));
                    }
                    co_await fixture::remove_file(services,
                                                  {.project = "app",
                                                   .path = "analysis.c",
                                                   .operation_id = "analysis-"
                                                                   "cleanup"},
                                                  note, tester);
                    config.set(0, roomy);
                }
                tools::standard::bound box{services};
                auto malformed = co_await box.call("execute", json::read<json::value>(R"({"operation":"build","fresh":"not-a-boolean"})").value(), note, tester,
                                                   {.project = "app"});
                expect(malformed.error && malformed.text.starts_with("error "
                                                                     "invalid_argument:"))
                    << malformed.text;
                auto run_operation_14 = [&]() -> coroutine::task<> {
                    co_await tools::generate_globally(services, "app", {.template_id = "cpp-class", .name = "Anonymous"}, tester, "");
                };
                auto anonymous = co_await refused(std::move(run_operation_14));
                expect(anonymous == "invalid_record") << "a generation names "
                                                         "its operation ID";
                const auto before_greeting = co_await line({.action = "inspect"});
                auto changed_a = co_await line({.action = "apply",
                                                .observed = before_greeting.version,
                                                .operation_id = std::string{"edit-a"},
                                                .intent = std::string{"change "
                                                                      "greeting"},
                                                .changes = std::vector<tools::change>{{.kind = std::string{"write"},
                                                                                       .path = "src/"
                                                                                               "message.txt",
                                                                                       .text = std::string{"updated "
                                                                                                           "greeting"
                                                                                                           "\n"}}}});
                auto again_a = co_await line({.action = "apply",
                                              .observed = before_greeting.version,
                                              .operation_id = std::string{"edit-a"},
                                              .intent = std::string{"change "
                                                                    "greeting"},
                                              .changes = std::vector<tools::change>{{.kind = std::string{"write"},
                                                                                     .path = "src/"
                                                                                             "message.txt",
                                                                                     .text = std::string{"updated "
                                                                                                         "greeting"
                                                                                                         "\n"}}}});
                expect(*again_a.replayed && again_a.version == changed_a.version);
                auto receipt = co_await line({.action = "receipt", .operation_id = std::string{"edit-a"}});
                expect(receipt.version == changed_a.version && receipt.files->size() == 1u);
                auto content = co_await line({.action = "read", .version = before_greeting.version, .path = std::string{"src/message.txt"}});
                expect(content.text == "goodbye source\n" && !content.data_base64 && content.size == 15u) << "a pinned version "
                                                                                                             "stays readable after "
                                                                                                             "the project head "
                                                                                                             "advances";
                auto built_a =
                    co_await tools::operation_call::run(services, {}, {.project = "app", .operation = "build", .version = changed_a.version}, note, tester);
                auto built_b = co_await tools::operation_call::run(services, {}, {.project = "app", .operation = "build", .version = before_greeting.version},
                                                                   note, tester);
                expect(built_a.ok && built_a.results.at(0).steps.at(0).output == "updated greeting\n");
                expect(built_b.ok && built_b.results.at(0).steps.at(0).output == "goodbye source\n");
                auto warm_a = co_await tools::operation_call::run(services, {}, {.project = "app", .operation = "build", .fresh = true}, note, tester);
                expect(warm_a.ok && warm_a.results.at(0).bytes_sent == 0u);
                auto main_read = co_await fixture::read_file(services,
                                                             {.project = "app",
                                                              .path = "src/"
                                                                      "message."
                                                                      "txt"},
                                                             note, tester);
                expect(main_read.content == "updated greeting\n");
                try {
                    co_await tools::language_query::query(services,
                                                          {.project = "app",
                                                           .action = std::string{"diagnost"
                                                                                 "ics"}},
                                                          tester);
                    expect(false) << "analysis requires "
                                     "a configured "
                                     "provider";
                } catch (const tools::tool_error& error) {
                    expect(error.code == "analysis_"
                                         "configuration_"
                                         "required")
                        << error.what();
                }
                auto project_a = co_await line({.action = "apply",
                                                .observed = changed_a.version,
                                                .operation_id = std::string{"create-c-"
                                                                            "project"},
                                                .changes = std::vector<tools::change>{{.kind = std::string{"create"},
                                                                                       .path = "CMakeLists.txt",
                                                                                       .text = std::string{"cmake_"
                                                                                                           "minimum_"
                                                                                                           "required("
                                                                                                           "VERSION "
                                                                                                           "3.20)"
                                                                                                           "\nproject("
                                                                                                           "world "
                                                                                                           "C)\nadd_"
                                                                                                           "executable("
                                                                                                           "hello "
                                                                                                           "main.c "
                                                                                                           "helper.c)"
                                                                                                           "\n"}},
                                                                                      {.kind = std::string{"create"},
                                                                                       .path = "main.c",
                                                                                       .text = std::string{"int "
                                                                                                           "helper("
                                                                                                           "void); int "
                                                                                                           "main(void) "
                                                                                                           "{ return "
                                                                                                           "helper(); "
                                                                                                           "}\n"}},
                                                                                      {.kind = std::string{"create"},
                                                                                       .path = "helper.c",
                                                                                       .text = std::string{"int "
                                                                                                           "helper(void) { "
                                                                                                           "return 0; "
                                                                                                           "}\n"}}}});
                auto compiled = co_await tools::operation_call::run(
                    services, {}, {.project = "app", .operation = "build", .configurations = std::vector<std::string>{"Dev"}, .version = project_a.version},
                    note, tester);
                expect(compiled.ok) << config::write(compiled);
                test::require(compiled.ok, "the native build must "
                                           "succeed");
                std::filesystem::path object;
                for (auto& entry : std::filesystem::recursive_directory_iterator(tmp.dir / "replica"))
                    if ((entry.path().filename() == "main.c.o" || entry.path().filename() == "main.c.obj"))
                        object = entry.path();
                test::require(!object.empty(), "the native build must "
                                               "produce an object");
                auto stamp = std::filesystem::last_write_time(object);
                co_await line({.action = "apply",
                               .observed = project_a.version,
                               .operation_id = std::string{"change-helper"},
                               .changes = std::vector<tools::change>{{.kind = std::string{"write"},
                                                                      .path = "helper.c",
                                                                      .text = std::string{"int "
                                                                                          "helper(void) { "
                                                                                          "return 1; "
                                                                                          "}\n"}}}});
                auto incremental = co_await tools::operation_call::run(
                    services, {}, {.project = "app", .operation = "build", .configurations = std::vector<std::string>{"Dev"}}, note, tester);
                expect(incremental.ok && incremental.snapshot != compiled.snapshot);
                expect(incremental.results.at(0).bytes_sent == std::string_view{"int helper(void) { "
                                                                                "return 1; }\n"}
                                                                   .size());
                expect(std::filesystem::last_write_time(object) == stamp);
                auto past = co_await line({.action = "history"});
                expect(!past.entries->empty());
                auto greeting = std::ranges::find(*past.entries, std::string{"edit-a"}, &tools::source_operations::history_entry::operation_id);
                test::require(greeting != past.entries->end(), "the source history must "
                                                               "contain the greeting "
                                                               "edit");
                auto described = co_await line({.action = "contribution", .target = greeting->id});
                test::require(described.changes && described.changes->size() == 1u, "the greeting edit must "
                                                                                    "describe one changed "
                                                                                    "file");
                auto& greeted = described.changes->front();
                expect(greeted.type == "modified" && greeted.before && greeted.after);
                expect(greeted.before->text == std::optional<std::string>{"goodbye "
                                                                          "source\n"} &&
                       greeted.after->text == std::optional<std::string>{"updated "
                                                                         "greeting\n"});
                expect(described.entries->front().operation_id == "edit-a" && described.base_version == before_greeting.version);
                auto run_operation_12 = [&]() -> coroutine::task<> { co_await line({.action = "contribution", .target = std::string(64, 'f')}); };
                auto unknown = co_await refused(std::move(run_operation_12));
                expect(unknown == "missing_objects") << unknown;
                co_await fixture::write_file(services,
                                             {.project = "app",
                                              .path = "blob.dat",
                                              .content = std::string("\0\1"
                                                                     "\2",
                                                                     3),
                                              .operation_id = "binary"},
                                             note, tester);
                auto main_past = co_await line({.action = "history"});
                auto binary = std::ranges::find(*main_past.entries, std::string{"binary"}, &tools::source_operations::history_entry::operation_id);
                test::require(binary != main_past.entries->end(), "the source history must "
                                                                  "contain the binary edit");
                auto described_binary = co_await line({.action = "contribution", .target = binary->id});
                test::require(described_binary.changes && described_binary.changes->size() == 1u && described_binary.changes->front().after,
                              "the binary edit must "
                              "describe the resulting "
                              "file");
                expect(described_binary.changes->front().after->kind == content::kind::binary && !described_binary.changes->front().after->text)
                    << "a contribution never "
                       "holds binary content";
                co_await fixture::remove_file(services, {.project = "app", .path = "blob.dat", .operation_id = "binary-gone"}, note, tester);
                // Restore a packaged revision
                // as the first contribution in
                // an empty project.
                auto exported = co_await line({.action = "export", .version = changed_a.version, .package = std::string{"greeting"}});
                expect(exported.version == changed_a.version && exported.files && !exported.files->empty());
                auto run_operation_11 = [&]() -> coroutine::task<> { co_await line({.action = "export", .package = std::string{"greeting"}}); };
                auto again = co_await refused(std::move(run_operation_11));
                expect(again == "source_conflict") << "an export does not "
                                                      "replace a package "
                                                      "unless asked: "
                                                   << again;
                tools::source_operations::input restoring{.action = "restore",
                                                          .operation_id = std::string{"restore-"
                                                                                      "greeting"},
                                                          .package = std::string{"greeting"}};
                auto unpacked = co_await line(restoring);
                auto restored_text = co_await line({.project = "package-restore-"
                                                               "greeting",
                                                    .action = "read",
                                                    .path = std::string{"src/"
                                                                        "message.txt"}});
                expect(restored_text.text == "updated greeting\n" && !restored_text.data_base64) << "updated greeting, "
                                                                                                    "restored";
                expect(unpacked.files->size() == exported.files->size());
                expect(unpacked.configuration && unpacked.configuration->contains("print")) << "the package returns "
                                                                                               "the project "
                                                                                               "configuration it kept";
                auto replayed_restore = co_await line(restoring);
                expect(*replayed_restore.replayed && replayed_restore.version == unpacked.version);
                auto restore_receipt = co_await line({.project = "package-restore-"
                                                                 "greeting",
                                                      .action = "receipt",
                                                      .operation_id = std::string{"restore-"
                                                                                  "greeting"}});
                expect(restore_receipt.version == unpacked.version) << "a restore's receipt "
                                                                       "answers to the "
                                                                       "caller's operation ID";
                // Replacing the package
                // changes nothing a recorded
                // restore answers.
                auto replaced = co_await line({.action = "export", .version = before_greeting.version, .force = true, .package = std::string{"greeting"}});
                expect(replaced.version != exported.version);
                auto after_replace = co_await line(restoring);
                expect(*after_replace.replayed && after_replace.version == unpacked.version && after_replace.configuration == unpacked.configuration);
                auto blob = tmp.dir /
                            "source/.packages/"
                            "greeting/blobs" /
                            replaced.files->front().digest;
                test::spit(blob, "tampered");
                auto run_operation_10 = [&]() -> coroutine::task<> {
                    co_await line({.action = "restore",
                                   .operation_id = std::string{"restore-"
                                                               "damaged"},
                                   .package = std::string{"greeting"}});
                };
                auto damaged = co_await refused(std::move(run_operation_10));
                expect(damaged == "missing_objects") << "a damaged package "
                                                        "restores nothing: "
                                                     << damaged;
                auto again_restored = co_await line({.action = "restore",
                                                     .operation_id = std::string{"restore-"
                                                                                 "greeting"},
                                                     .package = std::string{"greeting"}});
                expect(*again_restored.replayed && again_restored.version == unpacked.version);
                // A replacement a crash cut
                // short between its renames:
                // the new package was not
                // whole, so the old one gets
                // its name back.
                co_await line({.action = "export", .version = changed_a.version, .package = std::string{"journaled"}});
                auto acme_packages = tmp.dir / "source/.packages";
                std::filesystem::rename(acme_packages / "journaled", acme_packages / ".retired-"
                                                                                     "00000000000000c1");
                std::filesystem::create_directories(acme_packages / ".staging-"
                                                                    "00000000000000c1/"
                                                                    "blobs");
                test::spit(acme_packages / ".journaled.replacing", R"({"retired":".retired-00000000000000c1","staging":".staging-00000000000000c1"})");
                std::filesystem::create_directories(acme_packages / ".staging-"
                                                                    "00000000000000c2");
                auto recovered = co_await line({.action = "restore",
                                                .operation_id = std::string{"restore-"
                                                                            "journaled"},
                                                .package = std::string{"journaled"}});
                expect(recovered.files && recovered.files->size() == exported.files->size()) << "the old package is "
                                                                                                "whole again";
                expect(!std::filesystem::exists(acme_packages / ".journaled."
                                                                "replacing") &&
                       !std::filesystem::exists(acme_packages / ".retired-"
                                                                "00000000000000c1") &&
                       !std::filesystem::exists(acme_packages / ".staging-"
                                                                "00000000000000c1"));
                expect(!std::filesystem::exists(acme_packages / ".staging-"
                                                                "00000000000000c2"))
                    << "what a crashed export "
                       "left is swept";
                // A package whose name looks
                // like scratch keeps its
                // replacement journal, and the
                // old package it names,
                // through a sweep.
                co_await line({.action = "export", .version = changed_a.version, .package = std::string{"staging-1"}});
                std::filesystem::rename(acme_packages / "staging-1", acme_packages / ".retired-"
                                                                                     "00000000000000c3");
                test::spit(acme_packages / ".staging-1.replacing", R"({"retired":".retired-00000000000000c3","staging":".staging-00000000000000c3"})");
                co_await line({.action = "export", .version = changed_a.version, .package = std::string{"bystander"}});
                auto scratch_named = co_await line({.action = "restore",
                                                    .operation_id = std::string{"restore-"
                                                                                "named"},
                                                    .package = std::string{"staging-"
                                                                           "1"}});
                expect(scratch_named.files && scratch_named.files->size() == exported.files->size()) << "the sweep left the "
                                                                                                        "journal of a package "
                                                                                                        "named like scratch";
                // Next to a journal that
                // cannot be trusted nothing is
                // swept, and the package it
                // names is refused, not lost.
                co_await line({.action = "export", .version = changed_a.version, .package = std::string{"corrupt"}});
                std::filesystem::rename(acme_packages / "corrupt", acme_packages / ".retired-"
                                                                                   "00000000000000c4");
                test::spit(acme_packages / ".corrupt.replacing", "{not json");
                std::filesystem::create_directories(acme_packages / ".staging-"
                                                                    "00000000000000c4");
                auto run_operation_8 = [&]() -> coroutine::task<> {
                    co_await line({.action = "restore",
                                   .operation_id = std::string{"restore-"
                                                               "corrupt"},
                                   .package = std::string{"corrupt"}});
                };
                auto untrusted = co_await refused(std::move(run_operation_8));
                expect(untrusted == "storage_failure") << untrusted;
                expect(std::filesystem::exists(acme_packages / ".retired-"
                                                               "00000000000000c4") &&
                       std::filesystem::exists(acme_packages / ".staging-"
                                                               "00000000000000c4") &&
                       std::filesystem::exists(acme_packages / ".corrupt.replacing"))
                    << "an unreadable journal "
                       "keeps everything it "
                       "might name";
                test::spit(acme_packages / ".corrupt.replacing", R"({"retired":"../../escape","staging":".staging-00000000000000c4"})");
                auto run_operation_7 = [&]() -> coroutine::task<> {
                    co_await line({.action = "restore",
                                   .operation_id = std::string{"restore-"
                                                               "escape"},
                                   .package = std::string{"corrupt"}});
                };
                auto escaping = co_await refused(std::move(run_operation_7));
                expect(escaping == "storage_failure") << "a journal naming "
                                                         "anything but its "
                                                         "scratch is not "
                                                         "followed: "
                                                      << escaping;
                test::spit(acme_packages / ".corrupt.replacing", R"({"retired":".retired-00000000000000c4","staging":".staging-00000000000000c4"})");
                auto mended = co_await line({.action = "restore", .operation_id = std::string{"restore-mended"}, .package = std::string{"corrupt"}});
                expect(mended.files && mended.files->size() == exported.files->size()) << "once the journal is "
                                                                                          "mended the old "
                                                                                          "package returns";
                // A staged package that does
                // not load whole, or is a
                // link, never takes the name
                // from the old one.
                for (auto damage : {"manifest", "link"}) {
                    co_await line({.action = "export", .version = changed_a.version, .package = std::string{"half"}});
                    std::filesystem::rename(acme_packages / "half", acme_packages / ".retired-"
                                                                                    "00000000000000c"
                                                                                    "5");
                    if (damage == std::string_view{"manifest"}) {
                        std::filesystem::create_directories(acme_packages / ".staging-"
                                                                            "0000000000000"
                                                                            "0c5/blobs");
                        test::spit(acme_packages / ".staging-"
                                                   "0000000000000"
                                                   "0c5/"
                                                   "manifest."
                                                   "json",
                                   "{truncated");
                    } else
                        std::filesystem::create_directory_symlink(acme_packages / "greeting", acme_packages / ".staging-"
                                                                                                              "000000000"
                                                                                                              "00000c5");
                    test::spit(acme_packages / ".half.replacing", R"({"retired":".retired-00000000000000c5","staging":".staging-00000000000000c5"})");
                    auto kept_old = co_await line({.action = "restore",
                                                   .operation_id = std::string{"restore-"
                                                                               "half-"} +
                                                                   damage,
                                                   .package = std::string{"half"}});
                    expect(kept_old.files && kept_old.files->size() == exported.files->size()) << damage
                                                                                               << ": the old package "
                                                                                                  "keeps its name";
                    expect(!std::filesystem::is_symlink(acme_packages / "half") && std::filesystem::exists(acme_packages / "greeting/"
                                                                                                                           "manifest."
                                                                                                                           "json"))
                        << damage
                        << ": nothing a link "
                           "leads to is moved "
                           "or removed";
                    std::filesystem::remove_all(acme_packages / "half");
                }
                // A whole staged package takes
                // the name even though the old
                // one is whole too: it is the
                // newer.
                {
                    co_await line({.action = "export", .version = changed_a.version, .package = std::string{"swap"}});
                    std::filesystem::copy(acme_packages / "swap", tmp.dir / "staged-swap", std::filesystem::copy_options::recursive);
                    co_await line({.action = "export", .version = before_greeting.version, .force = true, .package = std::string{"swap"}});
                    std::filesystem::rename(acme_packages / "swap", acme_packages / ".retired-"
                                                                                    "00000000000000c"
                                                                                    "7");
                    std::filesystem::rename(tmp.dir / "staged-swap", acme_packages / ".staging-"
                                                                                     "00000000000000c"
                                                                                     "7");
                    test::spit(acme_packages / ".swap.replacing", R"({"retired":".retired-00000000000000c7","staging":".staging-00000000000000c7"})");
                    co_await line({.action = "restore",
                                   .operation_id = std::string{"restore-"
                                                               "swapped"},
                                   .package = std::string{"swap"}});
                    auto swapped = co_await line({.project = "package-"
                                                             "restore-"
                                                             "swapped",
                                                  .action = "read",
                                                  .path = std::string{"src/"
                                                                      "message."
                                                                      "txt"}});
                    expect(swapped.text == "updated "
                                           "greeting\n" &&
                           !swapped.data_base64)
                        << "the staged "
                           "package, updated "
                           "greeting, took "
                           "the name";
                    expect(!std::filesystem::exists(acme_packages / ".retired-"
                                                                    "0000000000000"
                                                                    "0c7") &&
                           !std::filesystem::exists(acme_packages / ".swap."
                                                                    "replacing"));
                }
                // A name that holds no whole
                // package while a replacement
                // is pending keeps both copies
                // and the journal.
                {
                    co_await line({.action = "export", .version = changed_a.version, .package = std::string{"held"}});
                    std::filesystem::rename(acme_packages / "held", acme_packages / ".retired-"
                                                                                    "00000000000000c"
                                                                                    "8");
                    std::filesystem::create_directory_symlink(acme_packages / "greeting", acme_packages / "held");
                    test::spit(acme_packages / ".held.replacing", R"({"retired":".retired-00000000000000c8","staging":".staging-00000000000000c8"})");
                    auto run_operation = [&]() -> coroutine::task<> {
                        co_await line({.action = "restore",
                                       .operation_id = std::string{"restore-"
                                                                   "held"},
                                       .package = std::string{"held"}});
                    };
                    auto held = co_await refused(std::move(run_operation));
                    expect(held == "storage_failure") << held;
                    expect(std::filesystem::exists(acme_packages / ".retired-"
                                                                   "0000000000000"
                                                                   "0c8/"
                                                                   "manifest."
                                                                   "json") &&
                           std::filesystem::exists(acme_packages / ".held."
                                                                   "replacing"));
                    std::filesystem::remove(acme_packages / "held");
                    std::filesystem::rename(acme_packages / ".retired-"
                                                            "00000000000000c8",
                                            acme_packages / "held");
                    std::filesystem::remove(acme_packages / ".held.replacing");
                }
                // Scratch-named leftovers that
                // are not directories, and a
                // half-written journal, are
                // swept by their own names.
                test::spit(acme_packages / ".staging-"
                                           "00000000000000c9",
                           "x");
                test::spit(acme_packages / ".gone.replacing."
                                           "write-tmp",
                           "{");
                co_await line({.action = "restore",
                               .operation_id = std::string{"restore-after-"
                                                           "sweep"},
                               .package = std::string{"held"}});
                expect(!std::filesystem::exists(acme_packages / ".staging-"
                                                                "00000000000000c9") &&
                       !std::filesystem::exists(acme_packages / ".gone.replacing."
                                                                "write-tmp"));
                // When neither copy can take
                // the name, both remains and
                // the journal are kept.
                std::filesystem::create_directories(acme_packages / ".staging-"
                                                                    "00000000000000ca/"
                                                                    "blobs");
                test::spit(acme_packages / ".lost.replacing", R"({"retired":".retired-00000000000000ca","staging":".staging-00000000000000ca"})");
                auto run_operation_6 = [&]() -> coroutine::task<> {
                    co_await line({.action = "restore",
                                   .operation_id = std::string{"restore-"
                                                               "lost"},
                                   .package = std::string{"lost"}});
                };
                auto lost = co_await refused(std::move(run_operation_6));
                expect(lost == "storage_failure") << lost;
                expect(std::filesystem::exists(acme_packages / ".staging-"
                                                               "00000000000000ca") &&
                       std::filesystem::exists(acme_packages / ".lost.replacing"));
                std::filesystem::remove_all(acme_packages / ".staging-"
                                                            "00000000000000ca");
                std::filesystem::remove(acme_packages / ".lost.replacing");
                // Journal names are exactly
                // what scratch gives, so an
                // embedded NUL or a journal's
                // own name is refused.
                for (auto bad : {R"({"retired":".retired-00000000000000c6\u0000x","staging":".staging-00000000000000c6"})",
                                 R"({"retired":".retired-00000000000000c6","staging":".staging-1.replacing"})"}) {
                    test::spit(acme_packages / ".odd.replacing", bad);
                    auto run_operation = [&]() -> coroutine::task<> {
                        co_await line({.action = "restore",
                                       .operation_id = std::string{"restore-"
                                                                   "odd"},
                                       .package = std::string{"odd"}});
                    };
                    auto odd = co_await refused(std::move(run_operation));
                    expect(odd == "storage_failure") << bad << ": " << odd;
                }
                std::filesystem::remove(acme_packages / ".odd.replacing");
                // A journal that is not a
                // plain file is not opened, so
                // it cannot hold the
                // workspace's packages.
                if (host::os == "windows")
                    expect(std::filesystem::create_directory(acme_packages / ".fifo."
                                                                             "replacing"));
                else
                    // NOLINTNEXTLINE(bugprone-command-processor):
                    // mkfifo has no
                    // std::filesystem API
                    expect(std::system(std::format("mkfifo '{}'", (acme_packages / ".fifo."
                                                                                   "replacing")
                                                                      .string())
                                           .c_str()) == 0);
                auto run_operation_5 = [&]() -> coroutine::task<> {
                    co_await line({.action = "restore",
                                   .operation_id = std::string{"restore-"
                                                               "fifo"},
                                   .package = std::string{"fifo"}});
                };
                auto piped = co_await refused(std::move(run_operation_5));
                expect(piped == "storage_failure") << piped;
                std::filesystem::remove(acme_packages / ".fifo.replacing");
                // One digest declared with two
                // sizes would let the limits
                // undercount what is restored.
                {
                    auto manifest_path = acme_packages / "greeting/"
                                                         "manifest.json";
                    auto text = test::slurp(manifest_path);
                    auto doubled = json::read<package::manifest>(text).value();
                    auto copy = doubled.files.front();
                    copy.path = "src/copy.txt";
                    copy.size = 0;
                    doubled.files.push_back(copy);
                    test::spit(manifest_path, json::write(doubled));
                    auto run_operation = [&]() -> coroutine::task<> {
                        co_await line({.action = "restore",
                                       .operation_id = std::string{"restore-"
                                                                   "double"
                                                                   "d"},
                                       .package = std::string{"greetin"
                                                              "g"}});
                    };
                    auto sized = co_await refused(std::move(run_operation));
                    expect(sized == "invalid_record") << sized;
                    test::spit(manifest_path, text);
                }
                auto run_operation_3 = [&]() -> coroutine::task<> {
                    co_await line({.action = "apply",
                                   .observed = before_greeting.version,
                                   .operation_id = std::string{"edit-a"},
                                   .intent = std::string{"change "
                                                         "greeting"},
                                   .changes = std::vector<tools::change>{{.kind = std::string{"write"},
                                                                          .path = "src/"
                                                                                  "message"
                                                                                  ".txt",
                                                                          .text = std::string{"another"
                                                                                              " greeti"
                                                                                              "ng"
                                                                                              "\n"}}}});
                };
                auto changed_input = co_await refused(std::move(run_operation_3));
                expect(changed_input == "identity_conflict") << "an operation ID keeps "
                                                                "its first committed "
                                                                "input: "
                                                             << changed_input;
                co_await fixture::write_file(services, {.project = "app", .path = "src/other.txt", .content = "other\n", .operation_id = "other"}, note,
                                             tester);
                auto run_operation_2 = [&]() -> coroutine::task<> {
                    co_await fixture::move_file(services,
                                                {.project = "app",
                                                 .from = "src/"
                                                         "other.txt",
                                                 .to = "src/"
                                                       "message.txt",
                                                 .operation_id = "onto"},
                                                note, tester);
                };
                auto onto = co_await refused(std::move(run_operation_2));
                expect(onto == "source_conflict") << "a move never replaces "
                                                     "a file: "
                                                  << onto;
                co_await fixture::remove_file(services, {.project = "app", .path = "src/other.txt", .operation_id = "other-gone"}, note, tester);
                // Reusing an operation ID with
                // another input remains
                // invalid.
                const worlds::actor rival{.issuer = "token", .user = "rival", .caller = "test-suite", .role = "member"};
                auto member_write = co_await fixture::write_file(services,
                                                                 {.project = "app",
                                                                  .path = "src/"
                                                                          "rival.txt",
                                                                  .content = "first\n",
                                                                  .operation_id = "rival"},
                                                                 note, rival);
                expect(!member_write.replayed) << "members publish "
                                                  "without scope locks";
                auto run_operation = [&]() -> coroutine::task<> {
                    co_await fixture::write_file(services,
                                                 {.project = "app",
                                                  .path = "src/"
                                                          "rival.txt",
                                                  .content = "second\n",
                                                  .operation_id = "rival"},
                                                 note, rival);
                };
                auto other_input = co_await refused(std::move(run_operation));
                expect(other_input == "identity_conflict") << other_input;
                auto second = co_await fixture::write_file(services,
                                                           {.project = "app",
                                                            .path = "src/"
                                                                    "rival.txt",
                                                            .content = "first\n",
                                                            .operation_id = "rival"},
                                                           note, rival);
                expect(second.replayed) << "the same committed "
                                           "input returns its "
                                           "durable receipt";
                co_await fixture::remove_file(services, {.project = "app", .path = "src/rival.txt", .operation_id = "rival-gone"}, note, rival);
                auto peer = co_await io::connect(io, {net::ip::address_v4{{127, 0, 0, 1}}, sources.local_endpoint().port()});
                transport::channel<native::socket> raw{peer};
                auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                    children.spawn(raw.pump([](const transport::frame&) {}));
                    co_await raw.post(jobs::hello{.name = "peer", .auth = jobs::source_token(), .platform = {}, .protocol = jobs::protocol_version});
                    auto anonymous = co_await raw.call(jobs::node_call{.project = "app",
                                                                       .principal = {},
                                                                       .request = {.action = "tre"
                                                                                             "e"}});
                    const worlds::actor roleless{.issuer = "token", .user = "mallory", .caller = "stale-key", .role = {}};
                    auto denied =
                        co_await raw.call(jobs::node_call{.project = "app", .principal = jobs::source_identity(roleless), .request = {.action = "tree"}});
                    auto* failure = anonymous ? nullptr : std::get_if<jobs::failure>(&anonymous.error());
                    expect(failure && failure->code == "permission_"
                                                       "denied")
                        << "no actor, no "
                           "commit";
                    auto* refusal = denied ? nullptr : std::get_if<jobs::failure>(&denied.error());
                    expect(refusal && refusal->code == "permission_"
                                                       "denied")
                        << "no role, no "
                           "commit";
                };
                co_await coroutine::with_scope(std::move(run_children));
                auto stalled = native::listener{io, {net::ip::address_v4::loopback(), 0}};
                storage::registry blocked{rt, tmp.dir / "cancel-state", config, gateway_disk,
                                          net::ip::tcp::endpoint{net::ip::address_v4{{127, 0, 0, 1}}, stalled.local_endpoint().port()}};
                unsigned requests = 0;
                auto run_pending = [&](coroutine::scope& pending) -> coroutine::task<> {
                    static constexpr auto run_child = [](auto& listener, unsigned& requests) -> coroutine::task<> {
                        auto [peer, endpoint] = co_await net::async_accept(listener);
                        transport::channel<native::socket> chan{peer};
                        co_await chan.recv();
                        co_await chan.recv();
                        ++requests;
                        co_await chan.recv();
                    };
                    pending.spawn(run_child(stalled, requests));
                    auto begin = std::chrono::steady_clock::now();
                    auto result = co_await coroutine::deadline(io, 100ms,
                                                               blocked.node(0, "app",
                                                                            {.action = "tre"
                                                                                       "e"},
                                                                            tester, true));
                    expect(!result && requests == 1u);
                    expect(std::chrono::steady_clock::now() - begin < 2s);
                };
                co_await coroutine::with_scope(std::move(run_pending));
            };
            co_await coroutine::with_scope(std::move(run_children_2));
        };
        rt.run(std::move(run_core));
    };
};
} // namespace
auto main(int argc, const char** argv) -> int {
    boost::ut::suite<"tools">{cases};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
