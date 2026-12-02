#include <sqlite3.h>
#if !defined(_WIN32)
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
import std;
import boost.ut;
import content;
import semantic;
import codec;
import kernel;
import archive;
import engine;
import launch;
import nodestore;
import storage;
import support;
import durability;
import syntax;
import mnemonic;
import json;

namespace {
using namespace boost::ut;
using nodes::value;
auto fixture_root(std::filesystem::path root) -> std::filesystem::path {
    std::filesystem::create_directories(root);
    return root;
}
auto op(std::string_view name) -> std::string { return content::hash_of(name).str(); }
auto attempt(nodes::local_node& node, nodes::node_request request) -> nodes::node_reply {
    if (request.owner.empty())
        request.owner = node.node_id();
    return node.call(request);
}
auto good(nodes::local_node& node, nodes::node_request request) -> nodes::node_reply {
    auto out = attempt(node, request);
    expect(out.code == "ok") << request.action << ": " << out.code << ": " << out.reason;
    if (out.code != "ok")
        throw std::runtime_error(request.action + ": " + out.reason);
    return out;
}
// The handle the plugin binds to one agent: the same on every call, a child of its parent agent's handle.
auto bind_agent(nodes::local_node& node, std::string_view agent, std::string_view parent = {}, std::uint64_t idle = 0) -> std::string {
    return good(node, {.action = "session_bind", .agent = std::string{agent}, .parent_agent = std::string{parent}, .session_idle = idle})
        .coordination.get()
        .session;
}
auto text(const nodes::node_reply& reply, std::string_view path) -> std::string {
    for (auto& f : reply.files)
        if (f.path == path)
            return f.text;
    throw std::runtime_error("file missing: " + std::string(path));
}
// One workspace with three callers. The store has one writer identity, so a test writes
// concurrently the way two agents do: against a frontier observed before another publication.

struct peers {
    test::scratch tmp{"node"};
    nodes::local_node a{fixture_root(tmp.dir / "a")};
    std::unique_ptr<nodes::local_node> b, c;
    peers() {
        good(a, {.action = "initialize", .genesis_nonce = op("node-fixture-genesis")});
        b = std::make_unique<nodes::local_node>(tmp.dir / "a");
        c = std::make_unique<nodes::local_node>(tmp.dir / "a");
    }
    auto seed(std::string path = "x", std::string source = "abcd") -> nodes::node_reply {
        return good(a, {.action = "apply", .operation = op("seed"), .edits = {{.kind = nodes::edit_kind::create, .path = path, .text = source}}});
    }
};

auto change(nodes::local_node& node, std::string name, const std::vector<std::string>& base, nodes::edit edit) -> nodes::node_reply {
    return good(node, {.action = "apply", .operation = op(name), .expected = base, .edits = {std::move(edit)}});
}
auto inspect(nodes::local_node& node) -> nodes::node_reply { return good(node, {.action = "inspect"}); }

const auto cases = [] {
    "a direction follows main, stays out of main reads and is adopted or withdrawn as a whole"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const std::string path = "x";
        const std::string source = "int f() {\n  return 1;\n}\nint g() {\n  return 2;\n}\n";
        workspace.seed(path, source);
        const auto lead = bind_agent(node, "lead");
        good(node, {.action = "fork", .session = lead, .target = "try"});
        expect(attempt(node, {.action = "fork", .session = lead, .target = "try"}).code == "name_conflict");
        const auto helper = good(node, {.action = "session_bind", .worldline = "try", .agent = "helper", .parent_agent = "lead"}).coordination.get().session;
        auto view = good(node, {.action = "head", .session = helper});
        const auto tried = good(node, {.action = "apply",
                                       .session = helper,
                                       .hold = true,
                                       .operation = op("direction edit"),
                                       .expected = view.frontier,
                                       .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "7", .offset = source.find('1'), .count = 1}}});
        expect(text(good(node, {.action = "read", .target = path}), path) == source);
        expect(text(good(node, {.action = "read", .session = helper, .target = path}), path).contains("return 7"));
        const auto main_head = good(node, {.action = "head", .session = lead});
        const auto moved = good(node, {.action = "apply",
                                       .session = lead,
                                       .operation = op("main edit"),
                                       .expected = main_head.frontier,
                                       .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "9", .offset = source.find('2'), .count = 1}}});
        const auto followed = text(good(node, {.action = "read", .session = helper, .target = path}), path);
        expect(followed.contains("return 7") && followed.contains("return 9")) << followed;
        expect(!text(good(node, {.action = "read", .target = path}), path).contains("return 7"));
        const auto adopted =
            good(node, {.action = "redo", .session = lead, .operation = op("adopt try"), .expected = moved.frontier, .contributions = {.select = "try"}});
        expect(text(good(node, {.action = "read", .target = path}), path) == followed);
        good(node, {.action = "reverse", .session = lead, .operation = op("withdraw try"), .expected = adopted.frontier, .contributions = {.select = "try"}});
        const auto withdrawn = text(good(node, {.action = "read", .target = path}), path);
        expect(!withdrawn.contains("return 7") && withdrawn.contains("return 9")) << withdrawn;
        expect(!tried.labels.get().revision_name.empty());
        // A sub-agent whose call comes before its parent's opens the parent's handle on the main line.
        good(node, {.action = "session_bind", .worldline = "try", .agent = "early", .parent_agent = "late"});
        const auto late = bind_agent(node, "late");
        good(node, {.action = "apply",
                    .session = late,
                    .operation = op("late writes"),
                    .expected = good(node, {.action = "head", .session = late}).frontier,
                    .edits = {{.kind = nodes::edit_kind::create, .path = "late.txt", .text = "on main"}}});
        expect(text(good(node, {.action = "read", .target = "late.txt"}), "late.txt") == "on main");
    };
    "a direction nobody uses for its idle limit is reclaimed and what main adopted from it stays"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        workspace.seed();
        const auto lead = bind_agent(node, "lead");
        good(node, {.action = "fork", .session = lead, .session_idle = 1, .target = "try"});
        const auto helper =
            good(node, {.action = "session_bind", .worldline = "try", .agent = "helper", .parent_agent = "lead", .session_idle = 1}).coordination.get().session;
        good(node, {.action = "apply",
                    .session = helper,
                    .operation = op("tried"),
                    .expected = good(node, {.action = "head", .session = helper}).frontier,
                    .edits = {{.kind = nodes::edit_kind::create, .path = "tried.txt", .text = "kept"}}});
        expect(node.session_deadline().has_value());
        good(node, {.action = "redo",
                    .session = lead,
                    .operation = op("adopt"),
                    .expected = good(node, {.action = "head", .session = lead}).frontier,
                    .contributions = {.select = "try"}});
        expect(attempt(node, {.action = "fork", .session = lead, .target = "try"}).code == "name_conflict");
        test::eventually([&] {
            node.expire_idle_sessions();
            return attempt(node, {.action = "head", .worldline = "try"}).code == "not_found";
        });
        expect(text(good(node, {.action = "read", .target = "tried.txt"}), "tried.txt") == "kept");
        good(node, {.action = "fork", .session = lead, .target = "try"});
    };
    "adopting part of a direction needs the contributions it depends on"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const std::string path = "x";
        workspace.seed(path, "int f() {\n  return 1;\n}\n");
        const auto lead = bind_agent(node, "lead");
        good(node, {.action = "fork", .session = lead, .target = "try"});
        const auto helper = good(node, {.action = "session_bind", .worldline = "try", .agent = "helper", .parent_agent = "lead"}).coordination.get().session;
        const auto base = good(node, {.action = "head", .session = helper});
        const auto first = good(node, {.action = "apply",
                                       .session = helper,
                                       .operation = op("first"),
                                       .expected = base.frontier,
                                       .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "// one\n", .offset = 0}}});
        const auto second = good(node, {.action = "apply",
                                        .session = helper,
                                        .operation = op("second"),
                                        .expected = first.frontier,
                                        .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "two", .offset = 3, .count = 3}}});
        const auto main_head = good(node, {.action = "head", .session = lead});
        const auto partial = attempt(node, {.action = "redo",
                                            .session = lead,
                                            .operation = op("adopt second"),
                                            .expected = main_head.frontier,
                                            .contributions = {.select = second.labels.get().revision_name}});
        expect(partial.code == "dependency_conflict") << partial.code << ": " << partial.reason;
        good(node, {.action = "redo",
                    .session = lead,
                    .operation = op("adopt first"),
                    .expected = main_head.frontier,
                    .contributions = {.select = first.labels.get().revision_name}});
        const auto main_text = text(good(node, {.action = "read", .target = path}), path);
        expect(main_text == "// one\nint f() {\n  return 1;\n}\n") << main_text;
    };
    "a sub-agent undoes only its own and its descendants' contributions, on its own projection"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const std::string path = "x";
        workspace.seed(path, "a\nb\nc\n");
        const auto lead = bind_agent(node, "lead");
        const auto helper = bind_agent(node, "helper", "lead");
        const auto nested = bind_agent(node, "nested", "helper");
        const auto write = [&](const std::string& session, std::string name, std::size_t offset) {
            return good(node, {.action = "apply",
                               .session = session,
                               .operation = op(name),
                               .expected = good(node, {.action = "head", .session = session}).frontier,
                               .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "!", .offset = offset}}});
        };
        const auto by_lead = write(lead, "by lead", 0);
        const auto by_nested = write(nested, "by nested", 2);
        const auto head = [&] { return good(node, {.action = "head", .session = helper}).frontier; };
        const auto foreign = attempt(node, {.action = "reverse",
                                            .session = helper,
                                            .operation = op("helper undoes lead"),
                                            .expected = head(),
                                            .contributions = {.select = by_lead.labels.get().revision_name}});
        expect(foreign.code == "not_yours") << foreign.code << ": " << foreign.reason;
        good(node, {.action = "fork", .session = lead, .target = "try"});
        const auto elsewhere = attempt(node, {.action = "reverse",
                                              .session = helper,
                                              .worldline = "try",
                                              .operation = op("helper undoes on try"),
                                              .expected = head(),
                                              .contributions = {.select = by_nested.labels.get().revision_name}});
        expect(elsewhere.code == "not_yours") << elsewhere.code << ": " << elsewhere.reason;
        good(node, {.action = "reverse",
                    .session = helper,
                    .operation = op("helper undoes nested"),
                    .expected = head(),
                    .contributions = {.select = by_nested.labels.get().revision_name}});
        expect(text(good(node, {.action = "read", .target = path}), path) == "!a\nb\nc\n");
    };
    "scope locks hold only within one projection"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const std::string path = "x";
        const std::string source = "int f() {\n  return 1;\n}\n";
        workspace.seed(path, source);
        const auto lead = bind_agent(node, "lead");
        const auto other = bind_agent(node, "other");
        good(node, {.action = "fork", .session = lead, .target = "try"});
        const auto helper = good(node, {.action = "session_bind", .worldline = "try", .agent = "helper", .parent_agent = "lead"}).coordination.get().session;
        const auto at = source.find('1');
        const auto held = good(node, {.action = "apply",
                                      .session = lead,
                                      .hold = true,
                                      .operation = op("lead holds f"),
                                      .expected = good(node, {.action = "head", .session = lead}).frontier,
                                      .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "5", .offset = at, .count = 1}}});
        expect(attempt(node, {.action = "apply",
                              .session = helper,
                              .hold = true,
                              .operation = op("helper writes f"),
                              .expected = good(node, {.action = "head", .session = helper}).frontier,
                              .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "6", .offset = at, .count = 1}}})
                   .code == "ok");
        expect(attempt(node, {.action = "apply",
                              .session = other,
                              .hold = true,
                              .operation = op("other writes f"),
                              .expected = held.frontier,
                              .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "8", .offset = at, .count = 1}}})
                   .code == "scope_conflict");
    };
    "source search groups matching lines at a pinned revision and narrows to each position"_test = [] {
        peers workspace;
        auto base = workspace.seed("src/helper.cpp", "literal ☂\r\nother line\r\nsecond literal\r\n");
        change(workspace.a, "search-new-file", base.frontier, {.kind = nodes::edit_kind::create, .path = "src/new.cpp", .text = "another literal\n"});
        nodes::search_request search{.query = R"(\blit(?:er)al\b)", .scope = nodes::search_scope{.path_prefix = "src/", .glob = "**/*.cpp"}};
        const auto literal = good(workspace.a, {.action = "search", .revision = base.version, .search = nodes::search_command{.selection = search}});
        expect(literal.search->matches == 0u);
        search.regex = true;
        auto invalid = search;
        invalid.query = "[";
        expect(attempt(workspace.a, {.action = "search", .search = nodes::search_command{.selection = invalid}}).code == "invalid_argument");
        const auto overview =
            good(workspace.a, {.action = "search", .revision = base.version, .limit = 1, .search = nodes::search_command{.selection = search}});
        expect(fatal(overview.search && overview.search->overview && overview.search->groups.size() == 2u));
        expect(overview.search->files == 1u && overview.search->matches == 2u && overview.search->items.empty());
        auto query = search;
        query.scope = overview.search->groups.back().select;
        const auto narrowed =
            good(workspace.a, {.action = "search", .revision = base.version, .limit = 1, .search = nodes::search_command{.selection = query}});
        expect(fatal(narrowed.search && !narrowed.search->overview && narrowed.search->items.size() == 1u));
        expect(narrowed.search->items.front().path == "src/helper.cpp" && narrowed.search->items.front().line == 3u &&
               narrowed.search->items.front().text == "second literal");
        nodes::node_request export_request{.action = "search",
                                           .revision = base.version,
                                           .max_bytes = 19,
                                           .limit = 1,
                                           .search = nodes::search_command{.selection = search, .transfer = nodes::search_transfer{}}};
        std::string records;
        std::uint64_t files = 0, hits = 0;
        do {
            auto chunk = good(workspace.a, export_request).search_export.value();
            records += chunk.records;
            files += chunk.files;
            hits += chunk.matches;
            export_request.search->transfer->from = std::move(chunk.next);
        } while (export_request.search->transfer->from);
        const auto exported = json::read<std::vector<nodes::search_match>>("[" + records.substr(1) + "]");
        expect(exported && files == 1u && hits == 2u && exported->size() == 2u && exported->front().text == "literal ☂" && exported->back().line == 3u &&
               exported->back().text == "second literal");
    };
    "a committed edit is visible across handles with its receipt and write scope"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const std::string path = "shared.cpp";
        const std::string source = "int first() { return 1; }\n";
        const auto base = workspace.seed(path, source);
        const auto writer = bind_agent(node, "writer");
        const auto reader = bind_agent(node, "reader");
        const auto changed = good(node, {.action = "apply",
                                         .session = writer,
                                         .hold = true,
                                         .operation = op("shared edit"),
                                         .expected = base.frontier,
                                         .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "7", .offset = source.find('1'), .count = 1}}});
        const auto shared = good(*workspace.b, {.action = "read", .target = path});
        expect(shared.version == changed.version && text(shared, path).contains("return 7"));
        const auto observed = good(node, {.action = "session_observe", .session = reader});
        expect(observed.version == changed.version);
        expect(good(node, {.action = "receipt", .operation = op("shared edit")}).version == changed.version);
        const auto locks = good(node, {.action = "scope_list"}).coordination.get().locks;
        expect(std::ranges::any_of(locks, [&](const auto& lock) { return lock.session == writer && lock.path == path; }));
    };
    "closing a handle preserves its committed revision and receipt"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const auto base = workspace.seed("notes.txt", "first\n");
        const auto session = bind_agent(node, "drafter");
        const auto draft = good(node, {.action = "apply",
                                       .session = session,
                                       .hold = true,
                                       .operation = op("draft-notes"),
                                       .expected = base.frontier,
                                       .edits = {{.kind = nodes::edit_kind::create, .path = "draft.txt", .text = "pending\n"}}});
        const auto close = good(node, {.action = "session_close", .sessions = {session, "absent"}, .end_reason = "cancelled"});
        const auto& members = close.coordination.get().closures.value();
        expect(fatal(members.size() == 2u));
        expect(members[0].status == "closed" && members[0].reason == "cancelled" && members[0].released_locks == 1u);
        expect(members[1].status == "not_found");
        const auto retry = good(node, {.action = "session_close", .session = session, .end_reason = "completed"});
        expect(retry.coordination.get().closures->front().reason == "cancelled" && retry.coordination.get().closures->front().released_locks == 0u);
        expect(good(node, {.action = "head"}).version == draft.version);
        const auto recovered = good(node, {.action = "receipt", .operation = op("draft-notes")});
        expect(recovered.version == draft.version && members[0].version == draft.labels.get().revision_name);
        expect(text(good(node, {.action = "read", .revision = *members[0].version, .target = "draft.txt"}), "draft.txt") == "pending\n");
    };
    "a stale caller edit sees the callee's changed declaration"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const std::string path = "contract.cpp";
        const std::string source = "int callee(int value) { return value; }\nint caller() { return callee(1); }\n";
        const auto base = workspace.seed(path, source);
        const auto caller = bind_agent(node, "caller");
        const auto callee = bind_agent(node, "callee");
        const auto changed =
            good(node, {.action = "apply",
                        .session = callee,
                        .hold = true,
                        .operation = op("callee-contract"),
                        .expected = base.frontier,
                        .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "long", .offset = source.find("int value"), .count = 3}},
                        .scope_hints = {.contract_revision = base.version,
                                        .contracts = {{"callee", {path, 0, source.find('{')}, {{path, source.find("int caller"), source.size()}}}}}});
        expect(changed.reach == "declaration_touched");
        nodes::node_request edit{.action = "apply",
                                 .session = caller,
                                 .hold = true,
                                 .operation = op("caller-stale-contract"),
                                 .expected = base.frontier,
                                 .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "2", .offset = source.find('1'), .count = 1}}};
        const auto refused = attempt(node, edit);
        expect(refused.code == "callee_contract_changed" && refused.reason.contains("int callee(long value)") && refused.coordination.get().conflict_source &&
               refused.coordination.get().conflict_source->ranges.size() == 2u);
        // Reading another function of the caller's file after the change does not answer for the caller.
        const auto other = bind_agent(node, "other");
        good(node,
             {.action = "session_observe", .revision = base.version, .session = other, .observations = {{{path, source.find("int caller"), source.size()}}}});
        good(node, {.action = "session_observe", .revision = changed.version, .session = other, .observations = {{{path, 0, source.find('\n')}}}});
        auto unrelated = edit;
        unrelated.session = other;
        unrelated.operation = op("caller-unrelated-read");
        unrelated.expected = changed.frontier;
        ++unrelated.edits.front().offset;
        expect(attempt(node, unrelated).code == "callee_contract_changed");
        edit.operation = op("caller-updated-contract");
        edit.expected = changed.frontier;
        ++edit.edits.front().offset;
        expect(good(node, edit).version != changed.version);
    };
    "a local binary edit reuses compressed extents across causal versions"_test = [] {
        test::scratch tmp{"chunked-asset"};
        const auto root = tmp.dir / "repository";
        nodes::local_node node{root};
        good(node, {.action = "initialize", .genesis_nonce = op("chunked-asset-genesis")});
        // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
        std::string asset(10 * 1024 * 1024, '\0');
        // NOLINTNEXTLINE(bugprone-random-generator-seed): deterministic content for a reproducible test
        std::mt19937 generator{20261118};
        for (auto& byte : asset)
            byte = static_cast<char>(generator() & 0xff);
        auto original = change(node, "chunked-original", {}, {.kind = nodes::edit_kind::binary_create, .path = "asset.bin", .text = nodes::hex(asset)});

        sqlite3* raw = nullptr;
        expect((sqlite3_open_v2((root / "repository.sqlite").string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) >> fatal);
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database{raw, sqlite3_close};
        auto scalar = [&](const char* sql) {
            sqlite3_stmt* query = nullptr;
            expect((sqlite3_prepare_v2(raw, sql, -1, &query, nullptr) == SQLITE_OK) >> fatal);
            expect((sqlite3_step(query) == SQLITE_ROW) >> fatal);
            const auto result = sqlite3_column_int64(query, 0);
            sqlite3_finalize(query);
            return result;
        };
        constexpr auto bytes = "SELECT SUM(length(data)) FROM blob_chunks";
        const auto first_payload = scalar(bytes);
        const auto first_pages = scalar("PRAGMA page_count");
        expect(first_payload > 0);
        // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
        constexpr std::size_t offset = 4 * 1024 * 1024;
        for (auto& byte : std::span{asset}.subspan(offset, 4096))
            byte ^= 0x5a;
        auto updated = change(node, "chunked-update", original.frontier, {.kind = nodes::edit_kind::binary, .path = "asset.bin", .text = nodes::hex(asset)});
        const auto payload_growth = scalar(bytes) - first_payload;
        const auto page_growth = (scalar("PRAGMA page_count") - first_pages) * scalar("PRAGMA page_size");
        std::cout << "Added compressed chunk bytes: " << payload_growth << ", SQLite page growth: " << page_growth << " bytes\n";
        // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
        expect(payload_growth > 0 && payload_growth <= 128 * 1024);
        // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
        expect(page_growth < 1024 * 1024);

        nodes::local_node reopened{root};
        const auto file = good(reopened, {.action = "read", .revision = updated.version, .target = "asset.bin"});
        expect(file.files.size() == 1u);
        const auto digest = content::hash_of(asset).str();
        const auto version = nodes::object_id(value::map{{"frontier", nodes::strings(updated.frontier)}, {"project_id", node.project_id()}});
        const auto root_digest = nodes::object_id(value::map{{"digest", digest},
                                                             {"executable", false},
                                                             {"file", file.files.front().id},
                                                             {"kind", "binary"},
                                                             {"path", "asset.bin"},
                                                             {"size", static_cast<std::uint64_t>(asset.size())}});
        expect(file.version == version && updated.version == version);
        expect(file.source_digest == nodes::state_digest(root_digest, {}));
        expect(file.files.front().digest == digest);
        expect(text(file, "asset.bin") == nodes::hex(asset));

        nodes::local_node audited{root, true};
        const auto recovered = good(audited, {.action = "tree", .target = "asset.bin"});
        expect(recovered.version == updated.version && recovered.source_digest == updated.source_digest);

        nodes::local_node cold{root};
        auto reversed = good(cold, {.action = "reverse", .operation = op("chunked-reverse"), .expected = updated.frontier, .target = updated.frontier.front()});
        expect(reversed.source_digest == original.source_digest);
    };
    "operation receipts and short revision selectors survive a closed session"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const auto initial = workspace.seed("x", "abcd");
        const auto session = bind_agent(node, "writer");
        const auto written = good(node, {.action = "apply",
                                         .session = session,
                                         .hold = true,
                                         .operation = op("write-first"),
                                         .expected = initial.frontier,
                                         .edits = {{.kind = nodes::edit_kind::create, .path = "y", .text = "y"}}});
        good(node, {.action = "session_close", .session = session});
        const auto recovered = good(node, {.action = "receipt", .operation = op("write-first")});
        expect(recovered.version == written.version && recovered.coordination.get().session == session);
        const auto original = good(node, {.action = "read", .revision = initial.labels.get().revision_name, .target = "x"});
        expect(original.version == initial.version && text(original, "x") == "abcd");
        const auto edited = change(node, "short-contribution", written.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "Z"});
        const auto history = good(node, {.action = "history"});
        expect(history.history.back().contribution == edited.labels.get().contribution);
        const auto overview = good(node, {.action = "history", .limit = 1, .contributions = {.history_scope = nodes::history_filter{.path_prefix = "x"}}});
        expect(fatal(overview.truncated && overview.history.empty() && overview.history_overview && overview.history_overview->groups.size() == 2u));
        const auto& group = overview.history_overview->groups.back();
        const auto narrowed =
            good(node, {.action = "history",
                        .limit = 1,
                        .contributions = {.history_scope = nodes::history_filter{.path_prefix = "x", .first = group.first, .last = group.last}}});
        expect(narrowed.history.size() == 1u && narrowed.history.front().contribution == edited.labels.get().contribution);
        const auto reversed = good(
            node,
            {.action = "reverse", .operation = op("reverse-short-contribution"), .expected = edited.frontier, .target = history.history.back().contribution});
        expect(text(good(node, {.action = "read", .revision = reversed.labels.get().revision_name, .target = "x"}), "x") == "abcd");
    };
    "DCN1 rejects ambiguous encodings and preserves typed values"_test = [] {
        value input =
            value::map{{"array", value::array{value{}, true, false, std::uint64_t{42}, nodes::bytes{std::string{"a\0b", 3}}}}, {"text", "hello 世界"}};
        auto bytes = nodes::codec::encode(input);
        expect(nodes::codec::decode(bytes) == input);
        expect(nodes::digest_of("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
        expect(nodes::digest_of("abc") == content::hash_of("abc"));
        expect(throws<nodes::error>([&] { nodes::codec::decode(bytes + "x"); }));
        expect(throws<nodes::error>([&] { nodes::codec::decode(std::string_view(bytes).substr(0, bytes.size() - 1)); }));
        for (auto invalid : {std::string{"\xc0\xaf", 2}, std::string{"\xed\xa0\x80", 3}, std::string{"\xf4\x90\x80\x80", 4}}) {
            expect(throws<nodes::error>([&] { nodes::scalars(invalid); }));
            expect(throws<nodes::error>([&] { nodes::scalar_count(invalid); }));
        }
        auto unicode = nodes::scalars("a😀é");
        expect(unicode.size() == 3u);
        expect(nodes::scalar_count("a😀é") == unicode.size());
        std::string out;
        for (auto cp : unicode)
            nodes::append_scalar(out, cp);
        expect(out == "a😀é");
    };
    "compressed archive bounds and streaming archive files preserve bytes"_test = [] {
        test::scratch tmp{"node-archive"};
        std::string raw(300000, 'x');
        raw.replace(120, 5, "hello");
        auto packed = nodes::archive::pack(raw);
        expect(packed.size() < raw.size() / 10);
        expect(nodes::archive::unpack(packed) == raw);
        expect(throws<nodes::error>([&] { nodes::archive::unpack(packed.substr(0, packed.size() - 2)); }));
        expect(throws<nodes::error>([&] { nodes::archive::unpack("wrong"); }));
        auto path = tmp.dir / "exchange";
        nodes::archive::output_file output(path);
        output.stream.write(raw.data(), raw.size());
        output.finish();
        nodes::archive::input_file input(path);
        std::string restored{std::istreambuf_iterator<char>{input.stream}, {}};
        expect(restored == raw);
    };
    "sparse causal sets preserve exact states"_test = [] {
        nodes::causal_set a, b;
        std::set<std::size_t> expected_a, expected_b;
        for (std::size_t i = 0; i < 512; ++i) {
            if (i % 3 != 0) {
                a.add(i);
                expected_a.insert(i);
            }
            if (i % 5 < 2) {
                b.add(i);
                expected_b.insert(i);
            }
        }
        auto merged = a;
        merged.unite(b);
        auto difference = a.without(b);
        for (std::size_t i = 0; i < 512; ++i) {
            expect(merged.contains(i) == (expected_a.contains(i) || expected_b.contains(i)));
            expect(difference.contains(i) == (expected_a.contains(i) && !expected_b.contains(i)));
        }
        nodes::causal_set serial;
        for (std::size_t i = 0; i < 10000; ++i)
            serial.add(i);
        expect(serial.ranges().size() == 1u);
        expect(serial.contains(9999u));
        expect(!serial.contains(10000u));
    };
    "cold counted sequence edits match an independent complete archive renderer"_test = [] {
        peers p;
        std::string initial;
        for (int i = 0; i < 800; ++i)
            initial += "a😀é\r\n";
        auto current = p.seed("x", initial);
        for (int i = 0; i < 32; ++i) {
            nodes::local_node cold{p.tmp.dir / "a"};
            auto before = good(cold, {.action = "read", .target = "x"});
            auto old = nodes::scalars(text(before, "x"));
            auto offset = std::uint64_t(i * 137) % (old.size() + 1);
            auto count = i % 4 && offset < old.size() ? std::min<std::uint64_t>(3, old.size() - offset) : 0;
            auto inserted = i % 3 ? std::string{"界😀é\n"} : std::string{};
            auto stats = cold.statistics();
            current = good(cold, {.action = "apply",
                                  .operation = op("demand-unicode-" + std::to_string(i)),
                                  .expected = before.frontier,
                                  .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = inserted, .offset = offset, .count = count}}});
            auto work = cold.statistics();
            expect(work.projected_files - stats.projected_files <= 1u);
            expect(work.file_histories_read - stats.file_histories_read <= 1u);
            expect(work.causal_headers_read - stats.causal_headers_read < 16u);
            nodes::local_node complete{p.tmp.dir / "a", true};
            auto reference = good(complete, {.action = "inspect"});
            auto actual = good(cold, {.action = "inspect"});
            expect(actual.source_digest == reference.source_digest);
            expect(text(actual, "x") == text(reference, "x"));
            auto replay = good(cold, {.action = "receipt", .target = current.receipt});
            expect(replay.receipt == current.receipt);
        }
    };
    "a cold edit never reads the large causal append tail"_test = [] {
        test::scratch tmp{"demand-append-tail"};
        std::vector<std::string> frontier;
        {
            nodes::local_node node{tmp.dir / "a"};
            good(node, {.action = "initialize"});
            std::vector<nodes::edit> files{{.kind = nodes::edit_kind::create, .path = "target", .text = "a"}};
            for (int i = 0; i < 64; ++i)
                files.push_back({.kind = nodes::edit_kind::create, .path = "unrelated/" + std::to_string(i), .text = std::string(1024, 'u')});
            frontier = good(node, {.action = "apply", .operation = op("append-tail-seed"), .edits = std::move(files)}).frontier;
        }
        nodes::local_node cold{tmp.dir / "a"};
        auto before = cold.statistics();
        auto edited = change(cold, "append-tail-edit", frontier, {.kind = nodes::edit_kind::edit, .path = "target", .text = "z"});
        auto after = cold.statistics();
        expect(after.projected_files - before.projected_files == 1u) << "projected " << before.projected_files << " -> " << after.projected_files;

        expect(after.file_payloads_read == before.file_payloads_read);
        expect(after.file_histories_read - before.file_histories_read == 1u);
        nodes::local_node reopened{tmp.dir / "a"};
        expect(text(inspect(reopened), "target") == "za");
        expect(good(reopened, {.action = "receipt", .target = edited.receipt}).receipt == edited.receipt);
    };
    "cold metadata changes reuse authenticated file content and sequence roots"_test = [] {
        test::scratch tmp{"demand-metadata"};
        std::vector<std::string> head;
        {
            nodes::local_node node{tmp.dir / "a"};
            good(node, {.action = "initialize"});
            head = change(node, "metadata-seed", {}, {.kind = nodes::edit_kind::create, .path = "x", .text = std::string(8192, 'a')}).frontier;
        }
        nodes::local_node cold{tmp.dir / "a"};
        auto mode = change(cold, "metadata-mode", head, {.kind = nodes::edit_kind::mode, .path = "x", .executable = true});
        auto before = cold.statistics();
        auto moved = change(cold, "metadata-move", mode.frontier, {.kind = nodes::edit_kind::move, .path = "x", .target = "y"});
        auto removed = change(cold, "metadata-remove", moved.frontier, {.kind = nodes::edit_kind::remove, .path = "y"});
        auto after = cold.statistics();
        expect(after.file_payloads_read == before.file_payloads_read);
        expect(after.file_histories_read == before.file_histories_read);
        expect(good(cold, {.action = "tree"}).files.empty());
        nodes::local_node complete{tmp.dir / "a", true};
        expect(inspect(complete).source_digest == removed.source_digest);
    };
    "historical queries restore activation effects from an authenticated current base"_test = [] {
        test::scratch tmp{"demand-history-control"};
        std::string version;
        std::vector<std::string> restored;
        {
            nodes::local_node node{tmp.dir / "a"};
            good(node, {.action = "initialize"});
            auto seed = change(node, "history-control-seed", {}, {.kind = nodes::edit_kind::create, .path = "x", .text = "ab"});
            auto edited = change(node, "history-control-edit", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "X", .offset = 1});
            version = edited.version;
            restored =
                good(node, {.action = "reverse", .operation = op("history-control-reverse"), .expected = edited.frontier, .target = edited.frontier.front()})
                    .frontier;
        }
        nodes::local_node cold{tmp.dir / "a"};
        expect(text(good(cold, {.action = "read", .revision = version, .target = "x"}), "x") == "aXb");
        expect(text(inspect(cold), "x") == "ab");
        expect(inspect(cold).frontier == restored);
    };
    "cold remote delta validation does not project unrelated files"_test = [] {
        peers p;
        std::vector<nodes::edit> files;
        for (int i = 0; i < 64; ++i)
            files.push_back({.kind = nodes::edit_kind::create, .path = std::to_string(i), .text = "v"});
        auto seed = good(p.a, {.action = "apply", .operation = op("delta-seed"), .edits = std::move(files)});
        nodes::local_node cold{p.tmp.dir / "a"};
        expect(text(inspect(cold), "0") == "v");
        auto local = change(p.a, "delta-local", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "0", .text = "A", .offset = 1});
        auto remote = change(*p.b, "delta-remote", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "1", .text = "B", .offset = 1});
        auto before = cold.statistics();
        auto merged = inspect(cold);
        auto after = cold.statistics();
        expect(after.projected_files - before.projected_files <= 4u) << "only the changed files are projected again";
        expect(merged.frontier.size() == 2u);
        expect(text(merged, "0") == "vA");
        expect(text(merged, "1") == "vB");
        expect(inspect(cold).frontier == merged.frontier);
        nodes::local_node complete{p.tmp.dir / "a", true};
        expect(inspect(complete).source_digest == merged.source_digest);
    };
    "cold concurrent branches and contribution reversal retain the complete renderer result"_test = [] {
        peers p;
        auto seed = p.seed("x", "a😀bcé");
        auto a = change(p.a, "demand-branch-a", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "审", .offset = 1});
        auto b = change(*p.b, "demand-branch-b", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "尾", .offset = 5});
        nodes::local_node cold{p.tmp.dir / "a"};
        auto merged = inspect(cold);
        expect(merged.conflicts.empty());
        expect(text(merged, "x") == "a审😀bcé尾");
        auto reversed = good(cold, {.action = "reverse", .operation = op("demand-reverse"), .expected = merged.frontier, .target = a.frontier.front()});
        expect(text(inspect(cold), "x") == "a😀bcé尾");
        nodes::local_node reopened{p.tmp.dir / "a"};
        auto redone = good(reopened, {.action = "redo", .operation = op("demand-redo"), .expected = reversed.frontier, .target = a.frontier.front()});
        nodes::local_node complete{p.tmp.dir / "a", true};
        expect(inspect(reopened).source_digest == inspect(complete).source_digest);
        expect(text(inspect(reopened), "x") == "a审😀bcé尾");
        expect(good(reopened, {.action = "receipt", .target = b.receipt}).receipt == b.receipt);
        expect(redone.receipt != reversed.receipt);
    };
    "a batch places each file on a path that is free once it is done"_test = [] {
        test::scratch tmp{"placing"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        auto seed = good(node, {.action = "apply",
                                .operation = op("placing-seed"),
                                .edits = {{.kind = nodes::edit_kind::create, .path = "a", .text = "A"},
                                          {.kind = nodes::edit_kind::create, .path = "b", .text = "B"},
                                          {.kind = nodes::edit_kind::create, .path = "c", .text = "C"},
                                          {.kind = nodes::edit_kind::create, .path = "d/e", .text = "E"}}});
        auto onto = attempt(
            node,
            {.action = "apply", .operation = op("onto"), .expected = seed.frontier, .edits = {{.kind = nodes::edit_kind::move, .path = "a", .target = "b"}}});
        expect(onto.code == "source_conflict") << onto.reason;
        auto both = attempt(
            node, {.action = "apply",
                   .operation = op("both"),
                   .expected = seed.frontier,
                   .edits = {{.kind = nodes::edit_kind::move, .path = "a", .target = "z"}, {.kind = nodes::edit_kind::move, .path = "c", .target = "z"}}});
        expect(both.code == "source_conflict") << "two files of one batch never land on one path: " << both.reason;
        auto created = attempt(
            node, {.action = "apply",
                   .operation = op("created"),
                   .expected = seed.frontier,
                   .edits = {{.kind = nodes::edit_kind::create, .path = "z", .text = "Z"}, {.kind = nodes::edit_kind::move, .path = "a", .target = "z"}}});
        expect(created.code == "source_conflict") << created.reason;
        auto inward = attempt(node, {.action = "apply",
                                     .operation = op("inward"),
                                     .expected = seed.frontier,
                                     .edits = {{.kind = nodes::edit_kind::directory_move, .path = "d", .target = "x"},
                                               {.kind = nodes::edit_kind::move, .path = "a", .target = "x/e"}}});
        expect(inward.code == "source_conflict") << inward.reason;
        auto parent = attempt(node, {.action = "apply",
                                     .operation = op("parent"),
                                     .expected = seed.frontier,
                                     .edits = {{.kind = nodes::edit_kind::create, .path = "z/child", .text = "child"},
                                               {.kind = nodes::edit_kind::create, .path = "z", .text = "parent"}}});
        expect(parent.code == "source_conflict") << parent.reason;
        auto swapped = good(node, {.action = "apply",
                                   .operation = op("swapped"),
                                   .expected = seed.frontier,
                                   .edits = {{.kind = nodes::edit_kind::remove, .path = "b"},
                                             {.kind = nodes::edit_kind::move, .path = "a", .target = "b"},
                                             {.kind = nodes::edit_kind::create, .path = "z-one", .text = "sibling"},
                                             {.kind = nodes::edit_kind::create, .path = "z/two", .text = "child"}}});
        expect(text(good(node, {.action = "inspect"}), "b") == "A") << "a path the batch empties takes another file";
        expect(inspect(node).frontier == swapped.frontier);
    };
    "only the workspace's own actions are accepted"_test = [] {
        test::scratch tmp{"no-locks"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        for (const auto action : {"lock", "unlock", "locks", "semantic", "semantic.publish", "anchor"})
            expect(attempt(node, {.action = action}).code == "invalid_record") << action;
        for (const auto action : {"policy", "offer", "receive", "send", "rejected", "integrate", "admit", "recover", "audit", "checkpoint", "materialize"})
            expect(attempt(node, {.action = action}).code == "invalid_record") << action;
    };
    "size limits hold for the state a publication leaves, reversals included"_test = [] {
        test::scratch tmp{"limits"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        auto seed = good(node, {.action = "apply",
                                .operation = op("limit-seed"),
                                .edits = {{.kind = nodes::edit_kind::create, .path = "a", .text = std::string(60, 'a')}},
                                .file_limit = 64,
                                .project_limit = 100});
        auto grown = attempt(node, {.action = "apply",
                                    .operation = op("grown"),
                                    .expected = seed.frontier,
                                    .edits = {{.kind = nodes::edit_kind::edit, .path = "a", .text = std::string(5, 'g'), .offset = 0}},
                                    .file_limit = 64,
                                    .project_limit = 100});
        expect(grown.code == "resource_limit") << grown.reason;
        auto dropped = good(node, {.action = "apply",
                                   .operation = op("dropped"),
                                   .expected = seed.frontier,
                                   .edits = {{.kind = nodes::edit_kind::remove, .path = "a"}},
                                   .file_limit = 64,
                                   .project_limit = 100});
        auto other = good(node, {.action = "apply",
                                 .operation = op("other"),
                                 .expected = dropped.frontier,
                                 .edits = {{.kind = nodes::edit_kind::create, .path = "b", .text = std::string(60, 'b')}},
                                 .file_limit = 64,
                                 .project_limit = 100});
        auto restored = attempt(node, {.action = "reverse",
                                       .operation = op("restored"),
                                       .expected = other.frontier,
                                       .target = dropped.frontier.front(),
                                       .file_limit = 64,
                                       .project_limit = 100});
        expect(restored.code == "resource_limit") << "a reversal cannot bring the project past its limit: " << restored.reason;
        auto shrunk = good(node, {.action = "apply",
                                  .operation = op("shrunk"),
                                  .expected = other.frontier,
                                  .edits = {{.kind = nodes::edit_kind::edit, .path = "b", .text = "", .offset = 0, .count = 30}},
                                  .file_limit = 10,
                                  .project_limit = 10});
        expect(text(good(node, {.action = "inspect"}), "b").size() == 30u) << "a file or project already past its limit may still shrink";
        expect(inspect(node).frontier == shrunk.frontier);
    };
    "rewriting a text longer than one collection erases it as ranges"_test = [] {
        peers p;
        auto seed = p.seed();
        auto length = nodes::codec::collection_limit + 1024;
        auto long_text = change(*p.b, "long-create", seed.frontier, {.kind = nodes::edit_kind::create, .path = "long", .text = std::string(length, 'a')});
        auto middle = change(*p.b, "long-middle", long_text.frontier, {.kind = nodes::edit_kind::edit, .path = "long", .text = "m", .offset = 10, .count = 10});
        auto rewritten = change(*p.b, "long-rewrite", middle.frontier, {.kind = nodes::edit_kind::write, .path = "long", .text = std::string(length, 'b')});
        expect(text(good(*p.b, {.action = "inspect"}), "long") == std::string(length, 'b'));
        auto reversed =
            good(*p.b, {.action = "reverse", .operation = op("long-reverse"), .expected = rewritten.frontier, .target = rewritten.frontier.front()});
        auto restored = std::string(length - 9, 'a');
        restored[10] = 'm';
        expect(text(good(*p.b, {.action = "inspect"}), "long") == restored);
        expect(text(good(p.a, {.action = "inspect"}), "long") == restored) << "a second connection replays the range erasures";
        nodes::local_node reopened{p.tmp.dir / "a"};
        expect(text(good(reopened, {.action = "inspect"}), "long") == restored);
    };
    "writers publish from the same observed project revision and converge"_test = [] {
        test::scratch tmp{"shared-line"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        auto seed = change(node, "shared-seed", {}, {.kind = nodes::edit_kind::create, .path = "x", .text = "abcd"});
        auto first = good(node, {.action = "apply",
                                 .operation = op("shared-first"),
                                 .caller_operation = "shared-first",
                                 .expected = seed.frontier,
                                 .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "1", .offset = 1}}});
        auto second = good(node, {.action = "apply",
                                  .operation = op("shared-second"),
                                  .caller_operation = "shared-second",
                                  .expected = seed.frontier,
                                  .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "2", .offset = 3}}});
        expect(second.frontier.size() == 2u);
        expect(std::ranges::contains(second.frontier, first.frontier.front()));
        expect(text(inspect(node), "x") == "a1bc2d");
        auto history = good(node, {.action = "history"});
        expect(std::ranges::contains(history.history, std::string{"shared-first"}, &nodes::history_entry::operation));
        expect(std::ranges::contains(history.history, std::string{"shared-second"}, &nodes::history_entry::operation));
    };
    "semantic declaration anchors follow source identity through moves and insertions"_test = [] {
        test::scratch tmp{"semantic-anchors"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        auto base = good(
            node,
            {.action = "apply", .operation = op("declaration-seed"), .edits = {{.kind = nodes::edit_kind::create, .path = "a.cpp", .text = "int run();\n"}}});
        auto original = good(node, {.action = "scope_register", .revision = base.version, .declaration_ranges = {{"run", {"a.cpp", 4, 7}}}});
        auto renamed = good(node, {.action = "apply",
                                   .operation = op("declaration-move"),
                                   .expected = base.frontier,
                                   .edits = {{.kind = nodes::edit_kind::move, .path = "a.cpp", .target = "src/a.cpp"}}});
        auto changed = good(node, {.action = "apply",
                                   .operation = op("declaration-insert"),
                                   .expected = renamed.frontier,
                                   .edits = {{.kind = nodes::edit_kind::edit, .path = "src/a.cpp", .text = "// 🌍\n", .offset = 0}}});
        auto moved = good(node, {.action = "scope_register", .revision = changed.version, .declaration_ranges = {{"run", {"src/a.cpp", 9, 12}}}});
        expect(original.declaration_anchors.at("run") == moved.declaration_anchors.at("run"));
        auto pinned = good(node, {.action = "scope_register", .revision = base.version, .declaration_ranges = {{"run", {"a.cpp", 4, 7}}}});
        expect(pinned.declaration_anchors.at("run") == original.declaration_anchors.at("run"));
    };
    "numbered names give their counter value back"_test = [] {
        for (const std::uint64_t value : {std::uint64_t{0}, std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{12345}, (std::uint64_t{1} << 33) - 1}) {
            const auto name = mnemonic::numbered(value);
            expect(mnemonic::well_formed(name)) << name;
            expect(mnemonic::number_of(name) == std::optional{value}) << name;
        }
        expect(mnemonic::numbered(1) != mnemonic::numbered(2));
        expect(!mnemonic::number_of("not-a-name"));
    };
    "closing a handle releases the scopes its writes hold and keeps its contributions"_test = [] {
        test::scratch tmp{"scope-sessions"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        auto state =
            good(node, {.action = "apply",
                        .operation = op("session-seed"),
                        .edits = {{.kind = nodes::edit_kind::create, .path = "a.cpp", .text = "int f() {\n  return 1;\n}\nint g() {\n  return 2;\n}\n"}}});
        auto open = [&](std::string agent) {
            auto session = bind_agent(node, agent);
            expect(mnemonic::well_formed(session)) << session;
            return session;
        };
        auto first = open("first"), second = open("second");
        expect(first != second);
        // The same agent is bound to the same handle on every call.
        expect(open("first") == first);
        auto write = [&](std::string id, std::string session, std::uint64_t offset, std::string text) {
            auto out = attempt(node, {.action = "apply",
                                      .session = session,
                                      .hold = !session.empty(),
                                      .operation = op(id),
                                      .expected = state.frontier,
                                      .edits = {{.kind = nodes::edit_kind::edit, .path = "a.cpp", .text = std::move(text), .offset = offset, .count = 1}},
                                      .intent = id});
            if (out.code == "ok")
                state = out;
            return out;
        };
        expect(write("rename f", first, 19, "5").code == "ok");
        auto listed = good(node, {.action = "scope_list"});
        expect(fatal(listed.coordination.get().locks.size() == 1u));
        expect(listed.coordination.get().locks[0].scope == "a.cpp#f" && listed.coordination.get().locks[0].session == first &&
               listed.coordination.get().locks[0].note == "rename f")
            << listed.coordination.get().locks[0].scope;
        expect(listed.coordination.get().sessions.size() == 1u && listed.coordination.get().holding_sessions.size() == 1u);
        // The holder keeps writing there; other sessions are refused, naming the holder. A session-less publication, such as
        // a directory sync, is an outside contribution and converges through the text history.
        expect(write("again", first, 19, "6").code == "ok");
        auto intruder = write("intruder", second, 19, "7");
        expect(intruder.code == "scope_conflict" && intruder.reason.contains(first) && intruder.reason.contains("rename f")) << intruder.reason;
        expect(write("loose", "", 19, "7").code == "ok");
        expect(write("other scope", second, 43, "8").code == "ok");
        const auto closed = good(node, {.action = "session_close", .session = first, .end_reason = "completed"});
        expect(closed.coordination.get().closures->front().released_locks == 1u);
        expect(good(node, {.action = "scope_list"}).coordination.get().locks.size() == 1u);
        expect(write("after close", second, 19, "9").code == "ok");
        expect(text(good(node, {.action = "read", .target = "a.cpp"}), "a.cpp") == "int f() {\n  return 9;\n}\nint g() {\n  return 8;\n}\n");
        // A closed handle writes nothing; its agent is bound to a new one.
        expect(write("closed handle", first, 43, "3").code == "session_not_found");
        expect(open("first") != first);
        // A closed handle's reverted write regains no scope when another agent redoes it.
        good(node, {.action = "session_close", .session = second, .end_reason = "completed"});
        const auto third = open("third");
        const auto undone = write("undone", third, 19, "4");
        expect(fatal(undone.code == "ok")) << undone.reason;
        const auto reversed = attempt(node, {.action = "reverse",
                                             .session = third,
                                             .hold = true,
                                             .operation = op("third reverses"),
                                             .expected = state.frontier,
                                             .target = undone.frontier.front()});
        expect(fatal(reversed.code == "ok")) << reversed.reason;
        good(node, {.action = "session_close", .session = third, .end_reason = "completed"});
        const auto redone =
            attempt(node, {.action = "redo", .operation = op("redo after close"), .expected = reversed.frontier, .target = undone.frontier.front()});
        expect(fatal(redone.code == "ok")) << redone.reason;
        state = redone;
        expect(good(node, {.action = "scope_list"}).coordination.get().locks.empty());
        expect(write("after redo", open("fourth"), 19, "2").code == "ok");
    };
    "a descendant writes in its ancestor's scopes and its edits exclude siblings"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const std::string path = "a.cpp", source = "int one() { return 1; }\nint two() { return 2; }\n";
        const auto base = workspace.seed(path, source);
        // A sub-agent's first call opens its parent agent's handle when the parent has made none.
        const auto first = bind_agent(node, "first", "root");
        const auto root = bind_agent(node, "root");
        const auto sibling = bind_agent(node, "sibling", "root");
        // A grandchild that calls before its parent opens the parent as a root; the parent's first call attaches it.
        const auto grandchild = bind_agent(node, "grandchild", "middle");
        const auto middle = bind_agent(node, "middle", "root");
        expect(bind_agent(node, "middle", "root") == middle);
        // A parent never becomes a child of its own descendant.
        expect(bind_agent(node, "root", "grandchild") == root);
        const auto listed = good(node, {.action = "scope_list"}).coordination.get().sessions;
        const auto parent_of = [&](const std::string& id) {
            const auto found = std::ranges::find(listed, id, &nodes::session_view::id);
            return found == listed.end() ? std::optional<std::string>{} : found->parent;
        };
        expect(parent_of(first) == std::optional{root} && parent_of(sibling) == std::optional{root});
        expect(parent_of(grandchild) == std::optional{middle} && parent_of(middle) == std::optional{root});
        expect(std::ranges::contains(listed, root, &nodes::session_view::id) && !parent_of(root));
        auto write = [&](const std::string& session, std::string_view operation, char digit, const std::vector<std::string>& frontier) {
            return attempt(node, {.action = "apply",
                                  .session = session,
                                  .hold = true,
                                  .operation = op(operation),
                                  .expected = frontier,
                                  .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "7", .offset = source.find(digit), .count = 1}}});
        };
        const auto child_edit = write(first, "child writes one", '1', base.frontier);
        expect(fatal(child_edit.code == "ok")) << child_edit.reason;
        expect(write(sibling, "sibling writes one", '1', child_edit.frontier).code == "scope_conflict");
        expect(attempt(node, {.action = "reverse",
                              .session = sibling,
                              .hold = true,
                              .operation = op("sibling reverses one"),
                              .expected = child_edit.frontier,
                              .target = child_edit.frontier.front()})
                   .code == "scope_conflict");
        const auto parent_edit = write(root, "root writes two", '2', child_edit.frontier);
        expect(fatal(parent_edit.code == "ok")) << parent_edit.reason;
        // A descendant writes in its ancestor's scope and then holds it.
        const auto sibling_edit = write(sibling, "sibling writes two", '2', parent_edit.frontier);
        expect(fatal(sibling_edit.code == "ok")) << sibling_edit.reason;
        good(node, {.action = "session_close", .session = root});
        // Closing the root releases its scopes; the root agent's next child opens under a new root handle and is not the
        // sibling's descendant.
        const auto child = bind_agent(node, "child", "root");
        expect(bind_agent(node, "root") != root);
        expect(write(child, "child writes two", '2', sibling_edit.frontier).code == "scope_conflict");
        good(node, {.action = "session_close", .session = sibling});
        expect(write(child, "after sibling closed", '2', sibling_edit.frontier).code == "ok");
    };
    "a C++ declaration macro preserves the lock on its function"_test = [] {
        peers workspace;
        const std::string path = "macro.cpp";
        const std::string source = "namespace project {\nMACRO void f() { int a = 1; int b = 2; }\nvoid g() { int c = 3; }\n}\n";
        const auto base = workspace.seed(path, source);
        auto open = [&](std::string_view operation) { return bind_agent(workspace.a, operation); };
        const auto first = open("macro-first-session");
        const auto second = open("macro-second-session");
        auto edit = [&](const nodes::node_reply& seen, std::string_view operation, const std::string& session, std::string_view marker) {
            return attempt(workspace.a, {.action = "apply",
                                         .session = session,
                                         .hold = true,
                                         .operation = op(operation),
                                         .expected = seen.frontier,
                                         .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "4", .offset = source.find(marker), .count = 1}}});
        };
        const auto held = edit(base, "macro-hold", first, "1;");
        expect(fatal(held.code == "ok")) << held.reason;
        const auto conflict = edit(held, "macro-conflict", second, "2;");
        expect(conflict.code == "scope_conflict" && conflict.reason.contains(path + "#f") && conflict.reason.contains(first)) << conflict.reason;
        const auto& feedback = conflict.coordination.get().conflict_source;
        expect(feedback && feedback->ranges.size() == 1u && !feedback->ranges.front().text && feedback->ranges.front().session == first &&
               feedback->ranges.front().start_line == 2u);
        const auto neighbor = edit(held, "macro-neighbor", second, "3;");
        expect(neighbor.code == "ok") << neighbor.reason;
    };
    "container declarations and member bodies can be edited from the same observation"_test = [] {
        for (const bool skeleton_first : {false, true}) {
            peers workspace;
            const std::string path = "server.cpp";
            const std::string source = "class Server {\npublic:\n  int serve() { return 1; }\n};\n";
            const auto base = workspace.seed(path, source);
            using kind = decltype(semantic::records::scope::kind);
            const semantic::ownership owner{.owner_unit = path, .context = "fixture", .origin = {.provider = "fixture", .kind = "source"}};
            good(workspace.a, {.action = "scope_register",
                               .revision = base.version,
                               .analyzed_scopes = {{.id = "server-type",
                                                    .ownership = owner,
                                                    .location = {.source = semantic::place{path, 0, source.rfind('}') + 1}},
                                                    .kind = kind::make<"type">()}}});
            const auto skeleton = bind_agent(workspace.a, "server-fields");
            const auto body = bind_agent(workspace.a, "server-body");
            auto write = [&](bool member_field) {
                return good(workspace.a, {.action = "apply",
                                          .session = member_field ? skeleton : body,
                                          .hold = true,
                                          .operation = op(member_field ? "add-field" : "update-body"),
                                          .expected = base.frontier,
                                          .edits = {{.kind = nodes::edit_kind::edit,
                                                     .path = path,
                                                     .text = member_field ? "  int status;\n" : "2",
                                                     .offset = source.find(member_field ? "  int serve" : "1;"),
                                                     .count = member_field ? 0u : 1u}}});
            };
            write(skeleton_first);
            const auto merged = write(!skeleton_first);
            const auto current = text(good(workspace.a, {.action = "read", .target = path}), path);
            expect(current.contains("int status;") && current.contains("return 2;") && merged.conflicts.empty());
            const auto listed = good(workspace.a, {.action = "scope_list"});
            expect(std::ranges::any_of(listed.coordination.get().locks, [&](const auto& lock) {
                return lock.session == skeleton && lock.kind == semantic::lock_extent::scope && lock.ranges && lock.ranges->size() == 2;
            }));
            auto remove = attempt(workspace.a, {.action = "apply",
                                                .session = skeleton,
                                                .hold = true,
                                                .operation = op("remove-server"),
                                                .expected = merged.frontier,
                                                .edits = {{.kind = nodes::edit_kind::edit, .path = path, .count = current.size()}}});
            expect(remove.code == "scope_conflict" && remove.reason.contains("#serve") && remove.reason.contains(body)) << remove.reason;
        }
    };
    "top imports and manifests retain concurrent insertions at the same anchor"_test = [] {
        peers workspace;
        const std::string path = "main.cpp", manifest_path = "Cargo.toml";
        const std::string manifest = "[dependencies]\n";
        const auto base = good(workspace.a, {.action = "apply",
                                             .operation = op("import-seed"),
                                             .edits = {{.kind = nodes::edit_kind::create, .path = path, .text = "#include <utility>\nvoid incomplete() {\n"},
                                                       {.kind = nodes::edit_kind::create, .path = manifest_path, .text = manifest}}});
        auto write = [&](std::string_view name, std::string imports, std::string dependency) {
            const auto session = bind_agent(workspace.a, name);
            return good(workspace.a,
                        {.action = "apply",
                         .session = session,
                         .hold = true,
                         .operation = op(name),
                         .expected = base.frontier,
                         .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = std::move(imports)},
                                   {.kind = nodes::edit_kind::edit, .path = manifest_path, .text = std::move(dependency), .offset = manifest.size()}}});
        };
        write("alpha", "#include <string>\n#include <memory>\n", "alpha = \"1\"\n");
        const auto merged = write("beta", "#include <vector>\n#include <memory>\n", "beta = \"2\"\n");
        const auto result = inspect(*workspace.b);
        const auto imports = text(result, path);
        const auto dependencies = text(result, manifest_path);
        const auto duplicate = imports.find("#include <memory>");
        expect(merged.conflicts.empty() && result.conflicts.empty());
        expect(imports.contains("#include <string>") && imports.contains("#include <vector>") && duplicate != std::string::npos &&
               imports.find("#include <memory>", duplicate + 1) != std::string::npos);
        expect(dependencies.contains("alpha = \"1\"") && dependencies.contains("beta = \"2\""));
        const auto locks = good(workspace.a, {.action = "scope_list"}).coordination.get().locks;
        expect(locks.size() == 4u &&
               std::ranges::all_of(locks, [](const auto& lock) { return lock.kind == semantic::lock_extent::scope && lock.ranges.has_value(); }));
    };
    "adjacent edits to one line reserve their own characters"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const auto base = workspace.seed("plain.txt", "abcd\n");
        const auto first = bind_agent(node, "first");
        const auto second = bind_agent(node, "second");
        auto write = [&](std::string_view name, const std::string& session, std::uint64_t offset, std::string text) {
            return attempt(node, {.action = "apply",
                                  .session = session,
                                  .hold = true,
                                  .operation = op(name),
                                  .expected = base.frontier,
                                  .edits = {{.kind = nodes::edit_kind::edit, .path = "plain.txt", .text = std::move(text), .offset = offset, .count = 1}}});
        };
        expect(write("text-b", first, 1, "B").code == "ok");
        expect(write("text-c", second, 2, "C").code == "ok");
        expect(inspect(node).conflicts.empty()) << "adjacent replacement anchors can share the boundary";
        expect(write("text-overlap", second, 1, "x").code == "scope_conflict");
        auto read = [&] { return text(good(node, {.action = "read", .target = "plain.txt"}), "plain.txt"); };
        expect(read() == "aBCd\n");
        good(node, {.action = "session_close", .session = first, .end_reason = "completed"});
        expect(read() == "aBCd\n");
    };
    "an idle handle releases its write scopes and its contributions stay"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const auto base = workspace.seed("notes.txt", "first line\n");
        const auto holder = bind_agent(node, "holder", {}, 1);
        good(node,
             {.action = "session_observe", .revision = base.version, .session = holder, .observations = {{.range = {.path = "notes.txt"}, .whole = true}}});
        const auto written = good(node, {.action = "apply",
                                         .session = holder,
                                         .hold = true,
                                         .operation = op("edit with a scope"),
                                         .expected = base.frontier,
                                         .edits = {{.kind = nodes::edit_kind::edit, .path = "notes.txt", .text = "new", .count = 5}}});
        auto held = [&](const std::string& session) {
            const auto status = good(*workspace.b, {.action = "scope_list"});
            return std::ranges::any_of(status.coordination.get().locks, [&](const auto& lock) { return lock.session == session && lock.path == "notes.txt"; });
        };
        expect(held(holder));
        test::eventually([&] {
            node.expire_idle_sessions();
            return node.coordination_counts().sessions == 0;
        });
        expect(node.coordination_counts().observations == 0u && !held(holder));
        expect(text(good(node, {.action = "read", .target = "notes.txt"}), "notes.txt") == "new line\n");
        expect(attempt(node, {.action = "reverse",
                              .session = holder,
                              .hold = true,
                              .operation = op("reverse from an ended handle"),
                              .expected = written.frontier,
                              .target = written.labels.get().contribution})
                   .code == "session_not_found");
        const auto again = bind_agent(node, "holder");
        expect(again != holder);
        const auto reversed = good(node, {.action = "reverse",
                                          .session = again,
                                          .hold = true,
                                          .operation = op("reverse scoped write"),
                                          .expected = written.frontier,
                                          .target = written.labels.get().contribution});
        good(node, {.action = "redo",
                    .session = again,
                    .hold = true,
                    .operation = op("redo scoped write"),
                    .expected = reversed.frontier,
                    .target = written.labels.get().contribution});
        expect(text(good(node, {.action = "read", .target = "notes.txt"}), "notes.txt") == "new line\n");
    };
    "a child follows its parent agent to the handle that replaced an idle one"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const auto parent = bind_agent(node, "lead", {}, 1);
        const auto child = bind_agent(node, "helper", "lead");
        test::eventually([&] {
            node.expire_idle_sessions();
            return node.coordination_counts().sessions == 1;
        });
        const auto renewed = bind_agent(node, "lead");
        expect(renewed != parent);
        expect(bind_agent(node, "helper", "lead") == child);
        const auto listed = good(node, {.action = "scope_list"}).coordination.get().sessions;
        const auto found = std::ranges::find(listed, child, &nodes::session_view::id);
        expect(found != listed.end() && found->parent == std::optional{renewed});
    };
    "whole-file writes retain unchanged Unicode anchors for concurrent edits and reversal"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const auto base = workspace.seed("notes.txt", "aé中keepβz\n");
        const auto rewritten =
            change(node, "rewrite two ranges", base.frontier, {.kind = nodes::edit_kind::write, .path = "notes.txt", .text = "a😀中keepδz\n"});
        const auto concurrent = change(node, "rewrite unchanged middle", base.frontier,
                                       {.kind = nodes::edit_kind::edit, .path = "notes.txt", .text = "stay", .offset = 3, .count = 4});
        expect(text(inspect(node), "notes.txt") == "a😀中stayδz\n");
        good(node, {.action = "reverse",
                    .operation = op("reverse only the whole-file writer"),
                    .expected = concurrent.frontier,
                    .target = rewritten.labels.get().contribution});
        expect(text(inspect(node), "notes.txt") == "aé中stayβz\n");
    };
    "new text and deletion conflicts refuse the whole batch and name the committed contribution"_test = [] {
        peers workspace;
        auto& node = workspace.a;
        const auto base = workspace.seed("notes.txt", "ab\n");
        const auto first = change(node, "insert first", base.frontier, {.kind = nodes::edit_kind::write, .path = "notes.txt", .text = "aXb\n"});
        const auto reject = [&](nodes::edit edit, std::string caller, std::string_view type) {
            nodes::node_request request{.action = "apply",
                                        .operation = op(caller),
                                        .caller_operation = caller,
                                        .expected = base.frontier,
                                        .edits = {std::move(edit), {.kind = nodes::edit_kind::create, .path = "uncommitted", .text = "discard"}},
                                        .operation_input = op("caller:" + caller)};
            const auto reply = attempt(node, request);
            const auto& feedback = reply.coordination.get().conflict_source;
            expect(fatal(reply.code == "source_conflict" && feedback && !feedback->ranges.empty())) << reply.code << reply.reason;
            const auto& location = feedback->ranges.front();
            expect(feedback->operation_id == caller && location.type == type && location.range.path == "notes.txt" &&
                   location.version == base.labels.get().revision_name && location.start_line == 1u &&
                   location.contribution == first.labels.get().contribution && reply.labels.get().contribution.empty());
            const auto replay = attempt(node, request);
            expect(replay.replayed && replay.code == "source_conflict" && replay.labels.get().contribution.empty());
            const auto kept = inspect(node);
            expect(kept.version == first.version && kept.files.size() == 1u && text(kept, "notes.txt") == "aXb\n");
        };
        reject({.kind = nodes::edit_kind::write, .path = "notes.txt", .text = "aYb\n"}, "insert-second", "text_overlap");
        reject({.kind = nodes::edit_kind::remove, .path = "notes.txt"}, "delete-over-insertion", "delete_change");
    };
    "file and entry holds protect directory ancestors and move destinations"_test = [] {
        test::scratch tmp{"scope-paths"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        auto state =
            good(node, {.action = "apply", .operation = op("path-seed"), .edits = {{.kind = nodes::edit_kind::create, .path = "dir/x", .text = "text"}}});
        const auto before_move = state.version;
        auto holder = bind_agent(node, "path-holder"), intruder = bind_agent(node, "path-intruder");
        auto apply = [&](std::string id, nodes::edit edit, bool owns = false) {
            auto out = attempt(node, {.action = "apply",
                                      .session = owns ? holder : intruder,
                                      .hold = true,
                                      .operation = op(id),
                                      .expected = state.frontier,
                                      .edits = {std::move(edit)}});
            if (out.code == "ok")
                state = out;
            return out;
        };
        expect(apply("holder-edit", {.kind = nodes::edit_kind::edit, .path = "dir/x", .text = "s", .offset = 4}, true).code == "ok");
        expect(apply("sibling", {.kind = nodes::edit_kind::create, .path = "target-other/x", .text = "free"}).code == "ok");
        expect(apply("ancestor", {.kind = nodes::edit_kind::directory_move, .path = "dir", .target = "elsewhere"}).code == "scope_conflict");
        expect(apply("owner-move", {.kind = nodes::edit_kind::directory_move, .path = "dir", .target = "target"}, true).code == "ok");
        const auto moved_revision = state.version;
        expect(apply("moved-file", {.kind = nodes::edit_kind::edit, .path = "target/x", .text = "!", .offset = 1}).code == "scope_conflict");
        expect(apply("owner-edit", {.kind = nodes::edit_kind::edit, .path = "target/x", .text = "!", .offset = 1}, true).code == "ok");
        expect(good(node, {.action = "tree", .revision = state.version}).base_version == moved_revision);
        const auto reader = bind_agent(node, "reader");
        good(node, {.action = "session_observe", .revision = before_move, .session = reader, .observations = {{{"dir/x"}, {}, {}, true}}});
        const auto range_reader = bind_agent(node, "range-reader");
        good(node, {.action = "session_observe", .revision = before_move, .session = range_reader, .observations = {{{"dir/x", 0, 1}}}});
        const auto diagnostics = good(node, {.action = "scope_match_observations",
                                             .revision = state.version,
                                             .session = range_reader,
                                             .scope_hints = {.reproject_places = {{"target/x", 0, 1}, {"target/x", 3, 4}}}});
        expect(diagnostics.coordination.get().observed_ranges == std::vector<std::size_t>{0});
        good(node, {.action = "session_observe", .session = holder, .observations = {{{"target/x"}, {}, {}, true}}});
        const auto observed = good(node, {.action = "session_observations", .session = reader, .symbols = {"dir/x", "target/x"}});
        const auto& observations = observed.coordination.get().observations;
        expect(observed.files.size() == 1u && observed.files.front().path == "target/x" && observations.size() == 1u &&
               observations.front().range.path == "dir/x");
        expect(text(good(node, {.action = "read", .target = "target/x"}), "target/x") == "t!exts");
        // Closing the holder releases its scopes.
        good(node, {.action = "session_close", .session = holder});
        expect(apply("after-close", {.kind = nodes::edit_kind::edit, .path = "target/x", .text = "?", .offset = 0}).code == "ok");
    };
    "an apply from an older version lands unless its enclosing scope changed"_test = [] {
        using kind = decltype(semantic::records::scope::kind);
        test::scratch tmp{"scope-observed"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        auto seen = good(
            node,
            {.action = "apply", .operation = op("observed-seed"), .edits = {{.kind = nodes::edit_kind::create, .path = "x", .text = "aaaa{1111}bbbb{2222}"}}});
        const semantic::ownership owner{.owner_unit = "x", .context = "fixture", .origin = {.provider = "fixture", .kind = "source"}};
        good(node, {.action = "scope_register",
                    .revision = seen.version,
                    .analyzed_scopes = {
                        {.id = "unit", .ownership = owner, .location = {.source = semantic::place{"x", 0, 20}}, .kind = kind::make<"translation_unit">()},
                        {.id = "fa", .ownership = owner, .location = {.source = semantic::place{"x", 0, 10}}, .kind = kind::make<"function">()},
                        {.id = "fb", .ownership = owner, .location = {.source = semantic::place{"x", 10, 20}}, .kind = kind::make<"function">()}}});
        unsigned step = 0;
        auto edit = [&](const nodes::node_reply& base, std::uint64_t offset) {
            return attempt(node, {.action = "apply",
                                  .operation = op("observed-" + std::to_string(++step)),
                                  .expected = base.frontier,
                                  .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "X", .offset = offset, .count = 1}}});
        };
        auto first = edit(seen, 6);
        expect(first.code == "ok") << first.code << first.reason;
        // fb did not change since the version this caller read, so its edit lands on the newer head.
        auto second = edit(seen, 16);
        expect(second.code == "ok") << second.code << second.reason;
        // fa did change, so an edit inside it from the old version is refused with the version to read.
        auto stale = edit(seen, 7);
        expect(stale.code == "stale_scope" && stale.reason.contains(second.labels.get().revision_name) && stale.reason.contains("x:1")) << stale.reason;
        expect(edit(second, 7).code == "ok");
        expect(text(good(node, {.action = "read", .target = "x"}), "x") == "aaaa{1XX1}bbbb{2X22}");
        // A replay answers with the recorded reach.
        nodes::node_request boundary{.action = "apply",
                                     .operation = op("observed-boundary"),
                                     .expected = good(node, {.action = "read", .target = "x"}).frontier,
                                     .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "Y", .offset = 10, .count = 0}}};
        auto placed = good(node, boundary);
        expect(placed.reach == "declaration_touched") << placed.reach;
        auto replayed = good(node, boundary);
        expect(replayed.replayed && replayed.reach == "declaration_touched") << replayed.reach;
    };
    "cold-start C++ edits snap to disjoint function scopes"_test = [] {
        peers workspace;
        const std::string path = "math.cppm";
        const std::string original = "export module math;\n// π 🧮\nexport int first() { return 1; }\n\nexport int second() { return 2; }\n";
        const auto base = workspace.seed(path, original);
        auto offset = [&](std::string_view marker) { return nodes::scalar_count(std::string_view{original}.substr(0, original.find(marker))); };
        auto edit = [&](std::string_view operation, std::uint64_t at, std::string replacement) {
            return attempt(workspace.a, {.action = "apply",
                                         .operation = op(operation),
                                         .expected = base.frontier,
                                         .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = std::move(replacement), .offset = at, .count = 1}}});
        };
        const auto a = edit("syntax-first", offset("1;"), "3");
        expect(a.code == "ok" && a.reach == "syntax_body_only") << a.reason << a.reach;
        // Both edits read the same version; the second lands because function second did not change.
        const auto b = edit("syntax-second", offset("2;"), "4");
        expect(b.code == "ok" && b.reach == "syntax_body_only") << b.reason << b.reach;
        const auto overlap = edit("syntax-overlap", offset("1;"), "5");
        expect(overlap.code == "stale_scope" && overlap.reason.contains("first")) << overlap.reason;

        const auto classified = good(workspace.a, {.action = "scope_classify", .revision = a.version, .target = base.version});
        expect(classified.classification && classified.classification->body_only && !classified.classification->sealed_body_only);
    };
    "C++ module declaration and namespace locks have source ranges"_test = [] {
        peers workspace;
        const std::string path = "module.cppm";
        const std::string original = "export module scopes;\n"
                                     "export constexpr int first = 1, second = 2;\n"
                                     "// Between declarations.\n"
                                     "export using Count = int;\n"
                                     "namespace local {\n"
                                     "struct Element {};\n"
                                     "enum class Kind { a, b };\n"
                                     "}\n";
        const auto base = workspace.seed(path, original);
        const auto session = bind_agent(workspace.a, "holder");
        const auto held =
            good(workspace.a, {.action = "apply",
                               .session = session,
                               .hold = true,
                               .operation = op("hold-declarations"),
                               .expected = base.frontier,
                               .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "3", .offset = original.find("2;"), .count = 1},
                                         {.kind = nodes::edit_kind::edit, .path = path, .text = "x", .offset = original.find("{ a") + 2, .count = 1}}});
        const auto locks = good(workspace.a, {.action = "scope_list"}).coordination.get().locks;
        // One declaration with two declarators is one scope, named by its first.
        const auto declaration = std::ranges::find(locks, path + "#first", &nodes::scope_lock::scope);
        expect(fatal(declaration != locks.end())) << locks.size() << (locks.empty() ? std::string{} : locks.front().scope);
        expect(declaration->begin == original.find("export constexpr"));
        const auto other = bind_agent(*workspace.b, "other");
        const auto refused =
            attempt(*workspace.b, {.action = "apply",
                                   .session = other,
                                   .hold = true,
                                   .operation = op("change-enum"),
                                   .expected = held.frontier,
                                   .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "c", .offset = original.find(", b") + 2, .count = 1}}});
        expect(refused.code == "scope_conflict") << refused.code;
    };
    "C++ edits use syntax for functions outside the registered ranges"_test = [] {
        peers workspace;
        const std::string path = "math.cpp";
        const std::string original = "int first() { return 1; }\nint second() { return 2 + 3; }\n";
        const auto base = workspace.seed(path, original);
        good(workspace.a,
             {.action = "scope_register", .revision = base.version, .body_ranges = {{"sym:first", {path, original.find('{'), original.find('}') + 1}}}});
        const auto changed = change(workspace.a, "mixed-second", base.frontier,
                                    {.kind = nodes::edit_kind::edit, .path = path, .text = "4", .offset = original.find("2 +"), .count = 1});
        expect(changed.reach == "syntax_body_only") << changed.reach;
        const auto stale =
            attempt(workspace.a, {.action = "apply",
                                  .operation = op("mixed-stale-second"),
                                  .expected = base.frontier,
                                  .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "5", .offset = original.find("3;"), .count = 1}}});
        expect(stale.code == "stale_scope" && stale.reason.contains("second") && stale.reason.contains(changed.labels.get().revision_name))
            << stale.code << stale.reason;
    };
    "text no read showed is checked from the frontier the edit was matched at"_test = [] {
        peers work;
        auto& node = work.a;
        const std::string code = "int f(){int a=1;int b=2;return a+b;}\nint g(){return 2;}\n";
        const auto first = work.seed("math.cpp", code);
        const auto reader = bind_agent(node, "reader");
        const auto two = code.find("return 2");
        good(node, {.action = "session_observe", .revision = first.version, .session = reader, .observations = {{.range = {"math.cpp", two, two + 8}}}});
        const auto rival = bind_agent(node, "rival");
        good(node, {.action = "apply",
                    .session = rival,
                    .operation = op("rival-a"),
                    .expected = first.frontier,
                    .edits = {{.kind = nodes::edit_kind::edit, .path = "math.cpp", .text = "7", .offset = code.find("a=1") + 2, .count = 1}}});
        good(node, {.action = "session_close", .sessions = {rival}});
        // The gateway matched the reader's edit of b before the rival's change landed, and the reader never read f.
        const auto refused =
            attempt(node, {.action = "apply",
                           .session = reader,
                           .operation = op("reader-b"),
                           .expected = first.frontier,
                           .edits = {{.kind = nodes::edit_kind::edit, .path = "math.cpp", .text = "3", .offset = code.find("b=2") + 2, .count = 1}}});
        expect(refused.code == "stale_scope") << refused.code << refused.reason;
    };
    "one session publishes ranges read at different revisions in a single atomic batch"_test = [] {
        peers work;
        auto& node = work.a;
        const std::string code = "int f(){return 1;}\nint g(){return 2;}\n";
        const auto first = work.seed("math.cpp", code);
        auto reading = good(node, {.action = "session_observe",
                                   .revision = first.version,
                                   .session = bind_agent(node, "reader"),
                                   .observations = {{.range = {"math.cpp", code.find('1'), code.find('1') + 1}}}});
        const auto next = good(node, {.action = "apply",
                                      .operation = op("prefix"),
                                      .expected = first.frontier,
                                      .edits = {{.kind = nodes::edit_kind::edit, .path = "math.cpp", .text = "// math\n", .offset = 0}}});
        const auto later = code.find('2') + 8;
        good(node, {.action = "session_observe",
                    .revision = next.version,
                    .session = reading.coordination.get().session,
                    .observations = {{.range = {"math.cpp", later, later + 1}}}});
        auto records = good(node, {.action = "session_observations", .session = reading.coordination.get().session, .symbols = {"math.cpp"}});
        expect(records.coordination.get().observations.size() == 2_u);
        const auto prefix = std::string_view{"// math\n"}.size();
        nodes::node_request write{.action = "apply",
                                  .session = reading.coordination.get().session,
                                  .operation = op("both"),
                                  .expected = next.frontier,
                                  .edits = {{.kind = nodes::edit_kind::edit, .path = "math.cpp", .text = "3", .offset = prefix + code.find('1'), .count = 1},
                                            {.kind = nodes::edit_kind::edit, .path = "math.cpp", .text = "4", .offset = later, .count = 1}}};
        auto published = good(node, write);
        const auto expected = std::string{"// math\nint f(){return 3;}\nint g(){return 4;}\n"};
        expect(text(good(node, {.action = "read", .target = "math.cpp"}), "math.cpp") == expected);
        // Another handle rewrites f after the reader's batch, which holds no scope; a later edit of f from the reader must read it first.
        const auto digit = expected.find('3');
        const auto rival = bind_agent(node, "other");
        good(node, {.action = "session_observe", .revision = published.version, .session = rival, .observations = {{.range = {"math.cpp", digit, digit + 1}}}});
        const auto other = good(node, {.action = "apply",
                                       .session = rival,
                                       .hold = true,
                                       .operation = op("other-edit"),
                                       .expected = published.frontier,
                                       .edits = {{.kind = nodes::edit_kind::edit, .path = "math.cpp", .text = "7", .offset = digit, .count = 1}}});
        good(node, {.action = "session_close", .sessions = {rival}});
        nodes::node_request stale{.action = "apply",
                                  .session = write.session,
                                  .operation = op("both-stale"),
                                  .caller_operation = "both-stale",
                                  .expected = published.frontier,
                                  .edits = {{.kind = nodes::edit_kind::edit, .path = "math.cpp", .text = "5", .offset = digit, .count = 1}},
                                  .operation_input = op("both-stale-input")};
        auto refused = attempt(node, stale);
        expect(refused.code == "stale_scope") << refused.reason;
        const auto& conflict = refused.coordination.get().conflict_source;
        expect(fatal(conflict && conflict->ranges.size() == 1u));
        expect(conflict->version == other.labels.get().revision_name && conflict->ranges.front().text == "{return 7;}");
        expect(good(node, {.action = "head"}).version == other.version);
        auto observations = [&] {
            return good(node, {.action = "session_observations", .session = write.session, .symbols = {"math.cpp"}}).coordination.get().observations;
        };
        expect(
            std::ranges::any_of(observations(), [&](const auto& row) { return row.version == other.version && row.range == conflict->ranges.front().range; }));
        const auto replay = attempt(node, stale);
        const auto& replayed_source = replay.coordination.get().conflict_source;
        expect(replay.replayed && replay.receipt == refused.receipt && replayed_source && replayed_source->version == conflict->version &&
               replayed_source->ranges.front().text == conflict->ranges.front().text);
    };
    "adjacent edits and boundary insertions share one observed batch"_test = [] {
        peers workspace;
        const auto base = workspace.seed("x", "abcdefgh");
        const auto written = good(workspace.a, {.action = "apply",
                                                .operation = op("adjacent-edits"),
                                                .expected = base.frontier,
                                                .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "Z", .offset = 3, .count = 2},
                                                          {.kind = nodes::edit_kind::edit, .path = "x", .text = "!", .offset = 1},
                                                          {.kind = nodes::edit_kind::edit, .path = "x", .text = "?", .offset = 1},
                                                          {.kind = nodes::edit_kind::edit, .path = "x", .text = "LONG", .offset = 1, .count = 2},
                                                          {.kind = nodes::edit_kind::edit, .path = "x", .text = ".", .offset = 5}}});
        const auto read = good(workspace.a, {.action = "read", .revision = written.version, .target = "x"});
        expect(text(read, "x") == "a!?LONGZ.fgh");
        expect(written.conflicts.empty());
    };
    "C++ CST distinguishes module comments from raw strings and macro spelling"_test = [] {
        peers workspace;
        const std::string path = "message.cppm";
        const std::string original = "export module message;\n#define VERSION 1\nexport auto message = R\"(// fake comment)\";\n";
        auto base = workspace.seed(path, original);
        auto comment_only = [&](std::string_view operation, std::size_t at, std::size_t count, std::string replacement) {
            const auto changed = change(workspace.a, std::string{operation}, base.frontier,
                                        {.kind = nodes::edit_kind::edit, .path = path, .text = std::move(replacement), .offset = at, .count = count});
            const auto classified = good(workspace.a, {.action = "scope_classify", .revision = changed.version, .target = base.version});
            base = changed;
            return classified.classification && classified.classification->comment_or_whitespace_only;
        };
        const std::string comments = "// module header\n/* interface */\n\n";
        expect(comment_only("syntax-module-comments", 0, 0, comments));
        expect(!comment_only("syntax-raw-string", comments.size() + original.find("fake"), 4, "real"));
        expect(!comment_only("syntax-macro-whitespace", comments.size() + original.find("VERSION") + 7, 1, "  "));
    };
    "C++ syntax errors cannot enable comment-only reuse"_test = [] {
        peers workspace;
        const std::string path = "operator.cpp";
        const std::string source = "int f(int a, int b) { return a - -b; }\n";
        const auto base = workspace.seed(path, source);
        const auto changed = change(workspace.a, "merge-minus-tokens", base.frontier,
                                    {.kind = nodes::edit_kind::edit, .path = path, .offset = source.find("- -") + 1, .count = 1});
        const auto classified = good(workspace.a, {.action = "scope_classify", .revision = changed.version, .target = base.version});
        expect(classified.classification && !classified.classification->comment_or_whitespace_only && !classified.classification->sealed_body_only);
    };
    "C++ token comparison rejects a valid change from unary minus to decrement"_test = [] {
        peers workspace;
        const std::string path = "operator.cpp";
        const std::string source = "int f(int y) { int x = - -y; return x; }\n";
        const auto base = workspace.seed(path, source);
        const auto changed = change(workspace.a, "prefix-decrement", base.frontier,
                                    {.kind = nodes::edit_kind::edit, .path = path, .text = "--", .offset = source.find("- -"), .count = 3});
        const auto classified = good(workspace.a, {.action = "scope_classify", .revision = changed.version, .target = base.version});
        expect(classified.classification && classified.classification->body_only && !classified.classification->comment_or_whitespace_only);
    };
    "C++ directives inside a function affect declaration reach with or without sealed bodies"_test = [] {
        peers workspace;
        const std::string path = "macro.cpp";
        const std::string source = "int f() {\n  return 1;\n}\nint tail;\n";
        const std::string directive = "#define int long\n";
        const auto offset = source.find("  return");
        const auto base = workspace.seed(path, source);
        const auto inserted =
            change(workspace.a, "directive-insert", base.frontier, {.kind = nodes::edit_kind::edit, .path = path, .text = directive, .offset = offset});
        const auto cold = good(workspace.a, {.action = "scope_classify", .revision = inserted.version, .target = base.version});
        expect(inserted.reach == "declaration_touched" && cold.classification && !cold.classification->body_only);

        good(workspace.a, {.action = "scope_register",
                           .revision = base.version,
                           .body_ranges = {{"sym:f", {path, source.find('{'), source.find('}') + 1}}},
                           .scope_hints = {.sealed_bodies = {"sym:f"}}});
        const auto commented =
            change(workspace.a, "directive-comment", inserted.frontier, {.kind = nodes::edit_kind::edit, .path = path, .text = "//", .offset = offset});
        const auto registered = good(workspace.a, {.action = "scope_classify", .revision = commented.version, .target = inserted.version});
        expect(commented.reach == "declaration_touched" && registered.classification && !registered.classification->body_only &&
               !registered.classification->sealed_body_only);
    };
    "C++ header guards preserve body-only reach for edits in conditional branches"_test = [] {
        peers workspace;
        const std::string path = "guarded.hpp";
        const std::string source = "#ifndef GUARDED_HPP\n#define GUARDED_HPP\n"
                                   "inline int f() {\n#if FEATURE\n  return 1;\n#elif OTHER\n  return 2;\n#else\n  return 3;\n#endif\n}\n"
                                   "#endif\n";
        const auto base = workspace.seed(path, source);
        const auto body_offset = source.find("3;");
        const auto cold = change(workspace.a, "guarded-cold-body", base.frontier,
                                 {.kind = nodes::edit_kind::edit, .path = path, .text = "4", .offset = body_offset, .count = 1});
        const auto cold_class = good(workspace.a, {.action = "scope_classify", .revision = cold.version, .target = base.version});
        expect(cold.reach == "syntax_body_only" && cold_class.classification && cold_class.classification->body_only &&
               !cold_class.classification->sealed_body_only);

        good(workspace.a, {.action = "scope_register",
                           .revision = cold.version,
                           .body_ranges = {{"sym:f", {path, source.find('{'), source.find('}') + 1}}},
                           .scope_hints = {.sealed_bodies = {"sym:f"}}});
        const auto sealed = change(workspace.a, "guarded-sealed-body", cold.frontier,
                                   {.kind = nodes::edit_kind::edit, .path = path, .text = "5", .offset = body_offset, .count = 1});
        const auto sealed_class = good(workspace.a, {.action = "scope_classify", .revision = sealed.version, .target = cold.version});
        expect(sealed.reach == "body_only" && sealed_class.classification && sealed_class.classification->sealed_body_only);

        const auto guard = change(workspace.a, "guarded-macro-name", sealed.frontier,
                                  {.kind = nodes::edit_kind::edit, .path = path, .text = "X", .offset = source.find("GUARDED_HPP"), .count = 1});
        const auto guard_class = good(workspace.a, {.action = "scope_classify", .revision = guard.version, .target = sealed.version});
        expect(guard.reach == "declaration_touched" && guard_class.classification && !guard_class.classification->body_only);

        const auto endif =
            change(workspace.a, "guarded-endif", guard.frontier, {.kind = nodes::edit_kind::edit, .path = path, .offset = source.find("#endif"), .count = 6});
        const auto endif_class = good(workspace.a, {.action = "scope_classify", .revision = endif.version, .target = guard.version});
        expect(endif.reach == "declaration_touched" && endif_class.classification && !endif_class.classification->body_only &&
               !endif_class.classification->sealed_body_only);
    };
    "braces inserted inside a sealed body that split it touch declarations"_test = [] {
        peers workspace;
        const std::string path = "split.cpp";
        const std::string source = "int f() { return 1; }\n";
        const auto base = workspace.seed(path, source);
        good(workspace.a, {.action = "scope_register",
                           .revision = base.version,
                           .body_ranges = {{"sym:f", {path, source.find('{'), source.find('}') + 1}}},
                           .scope_hints = {.sealed_bodies = {"sym:f"}}});
        const auto split = change(workspace.a, "split-body", base.frontier,
                                  {.kind = nodes::edit_kind::edit, .path = path, .text = "return 0; } int added() { ", .offset = source.find("return")});
        const auto classified = good(workspace.a, {.action = "scope_classify", .revision = split.version, .target = base.version});
        expect(split.reach == "declaration_touched" && classified.classification && !classified.classification->body_only &&
               !classified.classification->sealed_body_only);
    };
    "comment delimiters inside two sealed bodies that hide a declaration touch declarations"_test = [] {
        peers workspace;
        const std::string path = "hidden.cpp";
        const std::string source = "int f() { return 1; }\nint g() { return 2; }\n";
        const auto base = workspace.seed(path, source);
        const auto f_open = source.find('{'), f_close = source.find('}');
        const auto g_open = source.find('{', f_close), g_close = source.find('}', g_open);
        good(workspace.a, {.action = "scope_register",
                           .revision = base.version,
                           .body_ranges = {{"sym:f", {path, f_open, f_close + 1}}, {"sym:g", {path, g_open, g_close + 1}}},
                           .scope_hints = {.sealed_bodies = {"sym:f", "sym:g"}}});
        // The later offset goes first, so both edits address the original text.
        const auto hidden = good(workspace.a, {.action = "apply",
                                               .operation = op("hide-g"),
                                               .expected = base.frontier,
                                               .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "*/", .offset = g_open + 1},
                                                         {.kind = nodes::edit_kind::edit, .path = path, .text = "/*", .offset = f_close}}});
        const auto classified = good(workspace.a, {.action = "scope_classify", .revision = hidden.version, .target = base.version});
        expect(hidden.reach == "declaration_touched" && classified.classification && !classified.classification->body_only &&
               !classified.classification->sealed_body_only);
    };
    "a body edit that rewrites a later signature under the same names touches declarations"_test = [] {
        peers workspace;
        const std::string path = "signature.cpp";
        const std::string source = "int f() { return 1; }\nint g() { return 2; }\n";
        const auto base = workspace.seed(path, source);
        const auto f_open = source.find('{'), f_close = source.find('}');
        const auto g_open = source.find('{', f_close), g_close = source.find('}', g_open);
        good(workspace.a, {.action = "scope_register",
                           .revision = base.version,
                           .body_ranges = {{"sym:f", {path, f_open, f_close + 1}}, {"sym:g", {path, g_open, g_close + 1}}},
                           .scope_hints = {.sealed_bodies = {"sym:f", "sym:g"}}});
        const auto rewritten = good(workspace.a, {.action = "apply",
                                                  .operation = op("rewrite-g"),
                                                  .expected = base.frontier,
                                                  .edits = {{.kind = nodes::edit_kind::edit, .path = path, .text = "*/", .offset = g_open + 1},
                                                            {.kind = nodes::edit_kind::edit, .path = path, .text = "} int g(int x) { /*", .offset = f_close}}});
        const auto classified = good(workspace.a, {.action = "scope_classify", .revision = rewritten.version, .target = base.version});
        expect(rewritten.reach == "declaration_touched" && classified.classification && !classified.classification->body_only &&
               !classified.classification->sealed_body_only);
    };
    "a body edit that adds multibyte text before later declarations stays inside the body"_test = [] {
        peers workspace;
        const std::string path = "wide.cpp";
        const std::string source = "const char* f() { return \"a\"; }\nint g() { return 2; }\n";
        const auto base = workspace.seed(path, source);
        const auto widened = change(workspace.a, "widen-f", base.frontier,
                                    {.kind = nodes::edit_kind::edit, .path = path, .text = "中", .offset = source.find("\"a\"") + 1, .count = 1});
        expect(widened.reach == "syntax_body_only") << widened.reach;
    };
    "language grammars provide cold scopes and preserve meaningful source during comment reuse"_test = [] {
        struct example {
            std::string path, source;
            std::string_view changed_code, replacement;
        };
        const example examples[]{
            {"calculate.rs", "fn calculate() -> i32 { /* old /* nested */ */ let _s = r#\"// alpha\"#; 41 }\n", "alpha", "omega"},
            {"calculate.py", "def calculate():\n    # old note\n    value = 41  # type: int\n    return value\n", "type: int", "type: str"},
            {"calculate.js", "function calculate() { // old note\n  const pattern = /[//]alpha/; return 41;\n}\n", "alpha", "omega"},
            {"calculate.ts", "function calculate(): number { // old note\n  const url = `http://alpha/${41}`; return 41;\n}\n", "alpha", "omega"},
            {"calculate.tsx", "const calculate = () => { // old note\n  return <div title=\"alpha\">{41}</div>;\n};\n", "alpha", "omega"},
            {"calculate.kt", "fun calculate(): Int { /* old /* nested */ */ return 41 }\n", "Int", "Any"},
            {"Calculate.java", "class Calculate { int calculate() { // old note\n return 41; } }\n", "int calculate", "long calculate"},
            {"Calculate.cs", "class Calculate { int calculate() { // old note\n return 41; } }\n", "int calculate", "long calculate"},
            {"Calculate.scala", "object Calculate { def calculate(): Int = { // old note\n  41\n} }\n", "Int", "Long"},
            {"Calculate.fs", "module Calculate\nlet calculate x =\n    (* old (* nested *) *) x + 41 + x\n", "x +", "x -"}};
        for (const auto& sample : examples) {
            peers workspace;
            const auto base = workspace.seed(sample.path, sample.source);
            auto apply = [&](std::string_view operation, const nodes::node_reply& previous, std::size_t offset, std::size_t count, std::string replacement) {
                return good(
                    workspace.a,
                    {.action = "apply",
                     .operation = op(operation),
                     .expected = previous.frontier,
                     .edits = {{.kind = nodes::edit_kind::edit, .path = sample.path, .text = std::move(replacement), .offset = offset, .count = count}}});
            };
            const auto body = apply("cold-function-body", base, sample.source.rfind("41"), 2, "42");
            const auto classification = good(workspace.a, {.action = "scope_classify", .revision = body.version, .target = base.version});
            expect(body.reach == "syntax_body_only" && classification.classification && classification.classification->body_only &&
                   !classification.classification->sealed_body_only)
                << sample.path;

            const std::string new_comment = "new prose";
            const auto prose = apply("rewrite-comment", body, sample.source.find("old"), 3, new_comment);
            const auto prose_class = good(workspace.a, {.action = "scope_classify", .revision = prose.version, .target = body.version});
            expect(prose_class.classification && prose_class.classification->comment_or_whitespace_only) << sample.path;

            const auto code = text(good(workspace.a, {.action = "read", .revision = prose.version, .target = sample.path}), sample.path);
            const auto code_offset = code.find(sample.changed_code);
            expect(fatal(code_offset != std::string::npos)) << sample.path;
            const auto edited = apply("change-meaningful-source", prose, code_offset, sample.changed_code.size(), std::string{sample.replacement});
            const auto edited_class = good(workspace.a, {.action = "scope_classify", .revision = edited.version, .target = prose.version});
            expect(edited_class.classification && !edited_class.classification->comment_or_whitespace_only) << sample.path;
        }
    };
    "F# signature grammar parses an outline and compares signature comments"_test = [] {
        const syntax::parsed_file before{"Calculate.fsi", "module Calculate\n// Before\nval calculate: int -> int\n"};
        const syntax::parsed_file after{"Calculate.fsi", "module Calculate\n// After\nval calculate: int -> int\n"};
        const auto outline = after.analyze(true);
        expect(before.comment_or_whitespace_only(after) && outline.bodies.empty() &&
               std::ranges::any_of(outline.scopes, [](const auto& scope) { return scope.kind == "module" && scope.name == "Calculate"; }));
    };
    "scope_classify proves sealed body edits and reprojects CRDT places without analysis"_test = [] {
        test::scratch tmp{"scope-classify"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        auto base = good(node, {.action = "apply",
                                .operation = op("classify-seed"),
                                .edits = {{.kind = nodes::edit_kind::create, .path = "a.cpp", .text = "int f(){return 1;}\nint g(){return 2;}\n"},
                                          {.kind = nodes::edit_kind::create, .path = "u.cpp", .text = "int h(){return 3;}\n"}}});
        // Register body A ("f") as sealed and body B ("g") as unsealed.
        good(node, {.action = "scope_register",
                    .revision = base.version,
                    .body_ranges = {{"sym:f", {"a.cpp", 7, 18}}, {"sym:g", {"a.cpp", 26, 37}}},
                    .scope_hints = {.sealed_bodies = {"sym:f"}}});
        // Edit strictly inside sealed body f (multi-line expansion shifts g down).
        auto inside_sealed =
            good(node, {.action = "apply",
                        .operation = op("classify-sealed"),
                        .expected = base.frontier,
                        .edits = {{.kind = nodes::edit_kind::edit, .path = "a.cpp", .text = "\n  int k = 42;\n  return k;\n", .offset = 8, .count = 9}}});
        auto classified = good(node, {.action = "scope_classify",
                                      .revision = inside_sealed.version,
                                      .target = base.version,
                                      .scope_hints = {.reproject_places = {{"a.cpp", 7, 18}, {"a.cpp", 23, 24}, {"a.cpp", 26, 37}, {"u.cpp", 4, 5}}}});
        expect(fatal(classified.classification.has_value()));
        expect(classified.classification->body_only && classified.classification->sealed_body_only);
        expect(classified.classification->touched_files == std::vector<std::string>{"a.cpp"});
        expect(classified.classification->touched_symbols == std::vector<std::string>{"sym:f"});
        expect(fatal(classified.reprojected.size() == 4u));
        auto new_text = text(good(node, {.action = "read", .revision = inside_sealed.version, .target = "a.cpp"}), "a.cpp");
        const auto slice = [](const std::string& s, const semantic::place& p) { return s.substr(p.begin, p.end - p.begin); };
        expect(classified.reprojected[0] && slice(new_text, *classified.reprojected[0]) == "{\n  int k = 42;\n  return k;\n}");
        expect(classified.reprojected[1] && slice(new_text, *classified.reprojected[1]) == "g");
        expect(classified.reprojected[2] && slice(new_text, *classified.reprojected[2]) == "{return 2;}");
        expect(classified.reprojected[3] && classified.reprojected[3]->path == "u.cpp" && classified.reprojected[3]->begin == 4u &&
               classified.reprojected[3]->end == 5u);

        // Editing unsealed body g keeps body_only=true but drops sealed_body_only=false.
        const auto g_body = *classified.reprojected[2];
        auto inside_unsealed =
            good(node, {.action = "apply",
                        .operation = op("classify-unsealed"),
                        .expected = inside_sealed.frontier,
                        .edits = {{.kind = nodes::edit_kind::edit, .path = "a.cpp", .text = "return 9;", .offset = g_body.begin + 1, .count = 9}}});
        auto unsealed_class = good(node, {.action = "scope_classify", .revision = inside_unsealed.version, .target = base.version});
        expect(unsealed_class.classification && unsealed_class.classification->body_only && !unsealed_class.classification->sealed_body_only);

        // CRDT reversal of the unsealed edit restores net sealed_body_only=true!
        auto reversed = good(
            node, {.action = "reverse", .operation = op("classify-reverse"), .expected = inside_unsealed.frontier, .target = inside_unsealed.frontier.front()});
        auto restored_class = good(node, {.action = "scope_classify", .revision = reversed.version, .target = base.version});
        expect(restored_class.classification && restored_class.classification->body_only && restored_class.classification->sealed_body_only);

        // Editing outside any body (declaration signature) marks both flags false.
        auto decl_edit = good(node, {.action = "apply",
                                     .operation = op("classify-decl"),
                                     .expected = reversed.frontier,
                                     .edits = {{.kind = nodes::edit_kind::edit, .path = "a.cpp", .text = "long", .offset = 0, .count = 3}}});
        auto decl_class = good(node, {.action = "scope_classify", .revision = decl_edit.version, .target = base.version});
        expect(decl_class.classification && !decl_class.classification->body_only && !decl_class.classification->sealed_body_only);
    };
    "multi-hunk disjoint edits, comment-only edits and FFI boundary warnings work without compilation"_test = [] {
        test::scratch tmp{"scope-advanced"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        auto base =
            good(node,
                 {.action = "apply",
                  .operation = op("adv-seed"),
                  .edits = {{.kind = nodes::edit_kind::create, .path = "jni.cpp", .text = "extern \"C\" int Java_pkg_App_f(){return 1;}\nint g(){return 2;}\n"},
                            {.kind = nodes::edit_kind::create, .path = "hdr.hpp", .text = "#define K 1\nint api(int x);\n"}}});
        // Register both bodies as sealed and the JNI declaration as an FFI boundary.
        good(node, {.action = "scope_register",
                    .revision = base.version,
                    .body_ranges = {{"sym:jni_f", {"jni.cpp", 31, 42}}, {"sym:g", {"jni.cpp", 50, 61}}},
                    .scope_hints = {.sealed_bodies = {"sym:jni_f", "sym:g"}, .ffi_boundaries = {{"sym:jni_f", {"jni.cpp", 15, 29}}}}});
        // Single batch with two strictly disjoint body edits stays body_only & sealed_body_only.
        auto multi = good(node, {.action = "apply",
                                 .operation = op("adv-multi"),
                                 .expected = base.frontier,
                                 .edits = {{.kind = nodes::edit_kind::edit, .path = "jni.cpp", .text = "return 10;", .offset = 32, .count = 9},
                                           {.kind = nodes::edit_kind::edit, .path = "jni.cpp", .text = "return 20;", .offset = 51, .count = 9}}});
        expect(multi.reach == "body_only") << multi.reach;
        auto multi_class = good(node, {.action = "scope_classify", .revision = multi.version, .target = base.version});
        expect(multi_class.classification && multi_class.classification->body_only && multi_class.classification->sealed_body_only &&
               !multi_class.classification->ffi_boundary_touched && !multi_class.classification->comment_or_whitespace_only);
        // Two edits that replace a shared character still need separate observed batches.
        expect(attempt(node, {.action = "apply",
                              .operation = op("adv-overlap"),
                              .expected = multi.frontier,
                              .edits = {{.kind = nodes::edit_kind::edit, .path = "jni.cpp", .text = "a", .offset = 32, .count = 2},
                                        {.kind = nodes::edit_kind::edit, .path = "jni.cpp", .text = "b", .offset = 33, .count = 1}}})
                   .code == nodes::code::invalid_record);
        // Comment/whitespace-only edit in a C++ header is classified as comment_or_whitespace_only.
        auto commented = good(node, {.action = "apply",
                                     .operation = op("adv-comment"),
                                     .expected = multi.frontier,
                                     .edits = {{.kind = nodes::edit_kind::edit, .path = "hdr.hpp", .text = "// doc note\n", .offset = 12, .count = 0}}});
        auto comment_class = good(node, {.action = "scope_classify", .revision = commented.version, .target = multi.version});
        expect(comment_class.classification && comment_class.classification->comment_or_whitespace_only);
        // Changing a preprocessor directive is NOT comment_or_whitespace_only.
        auto pp_edit = good(node, {.action = "apply",
                                   .operation = op("adv-pp"),
                                   .expected = commented.frontier,
                                   .edits = {{.kind = nodes::edit_kind::edit, .path = "hdr.hpp", .text = "2", .offset = 10, .count = 1}}});
        auto pp_class = good(node, {.action = "scope_classify", .revision = pp_edit.version, .target = commented.version});
        expect(pp_class.classification && !pp_class.classification->comment_or_whitespace_only);
        // Touching the JNI FFI contract name triggers immediate zero-compile ffi_boundary_touched.
        auto ffi_break = good(node, {.action = "apply",
                                     .operation = op("adv-ffi"),
                                     .expected = pp_edit.frontier,
                                     .edits = {{.kind = nodes::edit_kind::edit, .path = "jni.cpp", .text = "Java_pkg_App_h", .offset = 15, .count = 14}}});
        expect(ffi_break.reach == "ffi_boundary_touched") << ffi_break.reach;
        auto ffi_class = good(node, {.action = "scope_classify", .revision = ffi_break.version, .target = pp_edit.version});
        expect(ffi_class.classification && ffi_class.classification->ffi_boundary_touched &&
               ffi_class.classification->touched_ffi_symbols == std::vector<std::string>{"sym:jni_f"});
    };
    "missing causal log and corrupt effect pages refuse edits and a rebuild reconstructs them"_test = [] {
        for (bool missing : {false, true}) {
            test::scratch tmp{"demand-damaged"};
            std::vector<std::string> head;
            std::string receipt;
            {
                nodes::local_node seed{tmp.dir / "a"};
                good(seed, {.action = "initialize"});
                auto result = change(seed, "demand-damaged-seed", {}, {.kind = nodes::edit_kind::create, .path = "x", .text = "a😀bc"});
                head = result.frontier;
                receipt = result.receipt;
            }
            sqlite3* raw = nullptr;
            expect((sqlite3_open((tmp.dir / "a/repository.sqlite").string().c_str(), &raw) == SQLITE_OK) >> fatal);
            std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db{raw, sqlite3_close};
            auto sql = missing ? "DELETE FROM events" : "UPDATE file_effects SET payload=x'00'";
            expect((sqlite3_exec(raw, sql, nullptr, nullptr, nullptr) == SQLITE_OK) >> fatal);
            db.reset();
            if (missing) {
                // The snapshot's event coverage is the gate: a missing causal log is refused at open.
                expect(throws<nodes::error>([&] { nodes::local_node damaged{tmp.dir / "a"}; }));
            } else {
                nodes::local_node damaged{tmp.dir / "a"};
                auto rejected = attempt(damaged, {.action = "apply",
                                                  .operation = op("demand-damaged-edit"),
                                                  .expected = head,
                                                  .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "z", .offset = 1}}});
                expect(rejected.code == "invalid_record" || rejected.code == "missing_objects" || rejected.code == "storage_failure" ||
                       rejected.code == "outcome_unknown")
                    << rejected.code;
                expect(good(damaged, {.action = "tree"}).frontier == head);
            }
            nodes::local_node audit{tmp.dir / "a", true};
            expect(text(inspect(audit), "x") == "a😀bc");
            expect(good(audit, {.action = "receipt", .target = receipt}).receipt == receipt);
            nodes::local_node repaired{tmp.dir / "a"};
            auto edited = change(repaired, "demand-repaired-edit", head, {.kind = nodes::edit_kind::edit, .path = "x", .text = "z", .offset = 1});
            expect(!edited.receipt.empty());
            expect(text(inspect(repaired), "x") == "az😀bc");
        }
    };
    "demand caches release reconstruction state between unrelated file edits"_test = [] {
        test::scratch tmp{"demand-cache"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        std::vector<nodes::edit> files;
        for (int i = 0; i < 24; ++i)
            files.push_back({.kind = nodes::edit_kind::create, .path = std::to_string(i), .text = "a😀bc"});
        auto current = good(node, {.action = "apply", .operation = op("demand-cache-seed"), .edits = std::move(files)});
        auto before = node.statistics();
        for (int i = 0; i < 24; ++i)
            current = change(node, "demand-cache-" + std::to_string(i), current.frontier,
                             {.kind = nodes::edit_kind::edit, .path = std::to_string(i), .text = "z", .offset = 1});
        expect(node.statistics().cache_evictions > before.cache_evictions);
        nodes::local_node complete{tmp.dir / "a", true};
        expect(inspect(node).source_digest == inspect(complete).source_digest);
        expect(good(node, {.action = "receipt", .target = current.receipt}).receipt == current.receipt);
    };
    "incremental edits and cold point reads avoid unrelated file work"_test = [] {
        test::scratch tmp{"node-incremental"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        std::vector<nodes::edit> files;
        for (int i = 0; i < 512; ++i)
            files.push_back({.kind = nodes::edit_kind::create, .path = std::format("files/{:03}.txt", i), .text = std::string(1024, 'x')});
        auto seeded = good(node, {.action = "apply", .operation = op("incremental-seed"), .edits = std::move(files)});
        auto before = node.statistics();
        auto changed = change(node, "incremental-one", seeded.frontier, {.kind = nodes::edit_kind::edit, .path = "files/001.txt", .text = "z"});
        auto after = node.statistics();
        expect(after.projected_files - before.projected_files == 1u);
        // One changed file writes one manifest row and one path row, never the whole manifest.
        expect(after.manifest_rows_written - before.manifest_rows_written < 32u);

        // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
        expect(after.state_bytes_written - before.state_bytes_written < 512u * 1024u);
        std::vector<nodes::edit> batch;
        for (int i = 3; i < 19; ++i)
            batch.push_back({.kind = nodes::edit_kind::edit, .path = std::format("files/{:03}.txt", i), .text = "batch"});
        batch.push_back({.kind = nodes::edit_kind::remove, .path = "files/000.txt"});
        batch.push_back({.kind = nodes::edit_kind::remove, .path = "files/002.txt"});
        for (int i = 0; i < 8; ++i)
            batch.push_back({.kind = nodes::edit_kind::create, .path = std::format("new/{:03}.txt", i), .text = "new"});
        changed = good(node, {.action = "apply", .operation = op("incremental-batch"), .expected = changed.frontier, .edits = std::move(batch)});
        nodes::local_node cold{tmp.dir / "a"};
        auto opened = cold.statistics();
        auto selected = good(cold, {.action = "read", .target = "files/001.txt"});
        auto read = cold.statistics();
        expect(!read.causal_loaded);
        expect(read.projected_files == 0u);
        expect(read.manifest_rows_read - opened.manifest_rows_read < 16u);
        expect(read.blob_reads - opened.blob_reads <= 8u);
        expect(text(selected, "files/001.txt") == "z" + std::string(1024, 'x'));
        expect(selected.source_digest == changed.source_digest);
        nodes::local_node audited{tmp.dir / "a", true};
        expect(inspect(audited).source_digest == changed.source_digest);
        expect(inspect(audited).files.size() == 518u);
    };
    "manifest deltas keep a publication proportional to changed files"_test = [] {
        test::scratch tmp{"manifest-chain"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        std::vector<nodes::edit> files;
        for (int i = 0; i < 128; ++i)
            files.push_back({.kind = nodes::edit_kind::create, .path = std::format("files/{:03}.txt", i), .text = std::format("v0-{}", i)});
        auto current = good(node, {.action = "apply", .operation = op("chain-seed"), .edits = std::move(files)});
        std::string old_version;
        std::uint64_t written_total = 0;
        for (int i = 0; i < 40; ++i) {
            auto before = node.statistics();
            auto path = std::format("files/{:03}.txt", i % 128);
            current =
                change(node, "chain-" + std::to_string(i), current.frontier, {.kind = nodes::edit_kind::write, .path = path, .text = std::format("v1-{}", i)});
            auto after = node.statistics();
            auto written = after.manifest_rows_written - before.manifest_rows_written;
            written_total += written;
            // Every 32 revisions a complete snapshot anchors the chain; all other writes are deltas.
            expect(written < 32u || written >= 128u) << "revision " << i << " wrote " << written << " manifest rows";
            // The retained projection answers the next publication without refetching the manifest.
            expect(after.manifest_rows_read - before.manifest_rows_read < 32u) << "revision " << i << " read the manifest";
            if (i == 4)
                old_version = current.version;
        }
        expect(written_total < 128u + 40u * 8u) << written_total;
        // An old revision resolves through its delta chain and answers a point read without the whole manifest.
        auto before = node.statistics();
        auto old = good(node, {.action = "read", .revision = old_version, .target = "files/004.txt"});
        expect(text(old, "files/004.txt") == "v1-4");
        expect(node.statistics().manifest_rows_read - before.manifest_rows_read < 16u);
        expect(good(node, {.action = "tree"}).files.size() == 128u);
        nodes::local_node audit{tmp.dir / "a", true};
        expect(inspect(audit).source_digest == current.source_digest);
    };
    "point reads follow a move and later content edits"_test = [] {
        test::scratch tmp{"manifest-move"};
        nodes::local_node node{tmp.dir / "a"};
        good(node, {.action = "initialize"});
        auto seed = change(node, "move-seed", {}, {.kind = nodes::edit_kind::create, .path = "x", .text = "a"});
        auto moved = change(node, "move-move", seed.frontier, {.kind = nodes::edit_kind::move, .path = "x", .target = "y"});
        auto edited = change(node, "move-edit", moved.frontier, {.kind = nodes::edit_kind::write, .path = "y", .text = "bb"});
        expect(text(good(node, {.action = "read", .revision = edited.version, .target = "y"}), "y") == "bb");
        expect(text(good(node, {.action = "read", .revision = moved.version, .target = "y"}), "y") == "a");
        expect(good(node, {.action = "read", .revision = edited.version, .target = "x"}).files.empty());
        nodes::local_node audit{tmp.dir / "a", true};
        expect(inspect(audit).source_digest == edited.source_digest);
    };
    "conflicted versions keep the manifest fast path"_test = [] {
        peers p;
        auto seed = change(p.a, "seed", {}, {.kind = nodes::edit_kind::binary_create, .path = "x", .text = "00"});
        change(p.a, "conflict-a", seed.frontier, {.kind = nodes::edit_kind::binary, .path = "x", .text = "01"});
        change(*p.b, "conflict-b", seed.frontier, {.kind = nodes::edit_kind::binary, .path = "x", .text = "02"});
        auto merged = inspect(p.a);
        expect(!merged.conflicts.empty());
        auto before = p.a.statistics();
        auto again = inspect(p.a);
        auto after = p.a.statistics();
        expect(again.source_digest == merged.source_digest);
        expect(again.conflicts == merged.conflicts);
        expect(after.projected_files == before.projected_files);
        expect(after.manifest_rows_read - before.manifest_rows_read < 16u);
    };
#if !defined(_WIN32)
    "a killed publication leaves no manifest or event rows"_test = [] {
        test::scratch tmp{"kill-mid-commit"};
        std::vector<std::string> head;
        {
            nodes::local_node node{tmp.dir / "a"};
            good(node, {.action = "initialize"});
            head = change(node, "kill-seed", {}, {.kind = nodes::edit_kind::create, .path = "x", .text = "before"}).frontier;
        }
        for (const std::string boundary : {"before_commit", "after_commit"}) {
            auto child = fork();
            if (child == 0) {
                setenv("NODE_FAULT", boundary.c_str(), 1);
                nodes::local_node node{tmp.dir / "a"};
                (void)node.call({.action = "apply",
                                 .operation = op("kill-" + boundary),
                                 .owner = node.node_id(),
                                 .expected = head,
                                 .edits = {{.kind = nodes::edit_kind::write, .path = "x", .text = "after"}}});
                _Exit(2);
            }
            int status = 0;
            expect(waitpid(child, &status, 0) == child);
            expect(WIFEXITED(status) && WEXITSTATUS(status) == 86);
            nodes::local_node reopened{tmp.dir / "a"};
            auto state = good(reopened, {.action = "inspect"});
            sqlite3* raw = nullptr;
            expect((sqlite3_open_v2((tmp.dir / "a/repository.sqlite").string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) >> fatal);
            std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database{raw, sqlite3_close};
            auto count = [&](const char* sql) {
                sqlite3_stmt* query = nullptr;
                expect((sqlite3_prepare_v2(raw, sql, -1, &query, nullptr) == SQLITE_OK) >> fatal);
                expect(sqlite3_step(query) == SQLITE_ROW);
                auto value = sqlite3_column_int64(query, 0);
                sqlite3_finalize(query);
                return static_cast<long long>(value);
            };
            if (boundary == "before_commit") {
                expect(state.frontier == head);
                expect(text(state, "x") == "before");
                expect(count("SELECT COUNT(*) FROM events") == 1);
                expect(count("SELECT COUNT(*) FROM revisions") == 2);
                expect(count("SELECT COUNT(*) FROM manifest_files") == 1);
            } else {
                expect(text(state, "x") == "after");
                expect(count("SELECT COUNT(*) FROM events") == 2);
                expect(count("SELECT COUNT(*) FROM revisions") == 3);
                expect(count("SELECT COUNT(*) FROM manifest_files") == 2);
            }
        }
    };
#endif
    "a corrupted manifest size is refused and a rebuild repairs it"_test = [] {
        test::scratch tmp{"manifest-size"};
        std::string digest;
        {
            nodes::local_node node{tmp.dir / "a"};
            good(node, {.action = "initialize"});
            digest = change(node, "size-seed", {}, {.kind = nodes::edit_kind::create, .path = "x", .text = "abc"}).source_digest;
        }
        {
            sqlite3* raw = nullptr;
            expect((sqlite3_open_v2((tmp.dir / "a/repository.sqlite").string().c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK) >> fatal);
            std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database{raw, sqlite3_close};
            expect(sqlite3_exec(raw, "UPDATE manifest_files SET size=size+1", nullptr, nullptr, nullptr) == SQLITE_OK);
        }
        {
            nodes::local_node damaged{tmp.dir / "a"};
            expect(attempt(damaged, {.action = "stat", .target = "x"}).code == "missing_objects");
            expect(attempt(damaged, {.action = "tree"}).code == "missing_objects");
        }
        {
            nodes::local_node audited{tmp.dir / "a", true};
            expect(text(inspect(audited), "x") == "abc");
        }
        nodes::local_node reopened{tmp.dir / "a"};
        expect(inspect(reopened).source_digest == digest);
    };
    "corrupted content cache is refused and a rebuild repairs it"_test = [] {
        test::scratch tmp{"node-state-integrity"};
        std::string digest, receipt;
        {
            nodes::local_node node{tmp.dir / "a"};
            good(node, {.action = "initialize"});
            auto seeded = change(node, "integrity-seed", {}, {.kind = nodes::edit_kind::create, .path = "x", .text = "verified"});
            digest = seeded.source_digest;
            receipt = seeded.receipt;
        }
        {
            sqlite3* raw = nullptr;
            if (sqlite3_open_v2((tmp.dir / "a/repository.sqlite").string().c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK)
                throw std::runtime_error("open state fixture");
            std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database{raw, sqlite3_close};
            expect(sqlite3_exec(raw, "UPDATE blobs SET data=x'00'", nullptr, nullptr, nullptr) == SQLITE_OK);
        }
        {
            nodes::local_node corrupted{tmp.dir / "a"};
            auto rejected = attempt(corrupted, {.action = "read", .target = "x"});
            expect(rejected.code == "storage_failure" || rejected.code == "invalid_record") << rejected.code;
        }
        {
            nodes::local_node audited{tmp.dir / "a", true};
            expect(text(inspect(audited), "x") == "verified");
        }
        nodes::local_node reopened{tmp.dir / "a"};
        auto restored = inspect(reopened);
        expect(restored.source_digest == digest);
        expect(text(restored, "x") == "verified");
        expect(good(reopened, {.action = "receipt", .target = receipt}).receipt == receipt);
    };
    "incremental state retains offline CRDT anchors"_test = [] {
        peers p;
        auto seed = p.seed();
        auto a = change(p.a, "snapshot-a", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "A", .offset = 1});
        auto saved = good(p.a, {.action = "identity"});
        expect(saved.snapshot_events == 2u);
        expect(!saved.state_snapshot.empty());
        auto tail = change(p.a, "snapshot-tail", a.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "T", .offset = 4});
        nodes::local_node reopened{p.tmp.dir / "a"};
        auto restored = good(reopened, {.action = "identity"});
        expect(restored.snapshot_events == 3u);
        expect(restored.replayed_events == 0u);
        expect(restored.loaded_records < 30u);
        expect(text(inspect(reopened), "x") == "aAbcTd");
        expect(inspect(reopened).frontier == tail.frontier);
        expect(text(good(reopened, {.action = "read", .revision = a.version, .target = "x"}), "x") == "aAbcd");
        expect(attempt(reopened, {.action = "tree", .revision = "not-a-version"}).code == "invalid_record");
        auto tree = good(reopened, {.action = "tree", .revision = a.version});
        expect(tree.files.size() == 1u);
        expect(tree.files.front().text.empty());

        change(*p.b, "snapshot-offline", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "B", .offset = 2});
        auto merged = inspect(reopened);
        expect(merged.conflicts.empty());
        auto reversed = good(reopened, {.action = "reverse", .operation = op("snapshot-reverse"), .expected = merged.frontier, .target = a.frontier.front()});
        auto expected = text(inspect(reopened), "x");
        expect(expected.find('A') == std::string::npos);
        expect(expected.find('B') != std::string::npos);
        expect(expected.find('T') != std::string::npos);
        nodes::local_node resumed{p.tmp.dir / "a"};
        auto identity = good(resumed, {.action = "identity"});
        expect(identity.replayed_events == 0u);
        expect(text(inspect(resumed), "x") == expected);
        auto receipt = good(resumed, {.action = "receipt", .target = reversed.receipt});
        expect(receipt.receipt == reversed.receipt);
        nodes::local_node audited{p.tmp.dir / "a", true};
        expect(text(inspect(audited), "x") == expected);
    };
    "local record bounds preserve the prior durable source"_test = [] {
        {
            value::array items(nodes::codec::collection_limit + 1);
            value::map body;
            body.emplace("items", std::move(items));
            try {
                (void)nodes::codec::encode(std::move(body));
                expect(false);
            } catch (const nodes::error& e) {
                expect(e.code == "resource_limit");
            }
        }
        peers p;
        auto seed = p.seed();
        auto rejected = attempt(p.a, {.action = "apply",
                                      .operation = op("oversized-result"),
                                      .expected = seed.frontier,
                                      .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "never accepted"}},
                                      .result = std::string(nodes::codec::record_limit, 'x')});
        expect(rejected.code == "resource_limit");
        expect(inspect(p.a).frontier == seed.frontier);
        nodes::local_node reopened{p.tmp.dir / "a"};
        expect(inspect(reopened).frontier == seed.frontier);
        expect(text(inspect(reopened), "x") == "abcd");
    };
    "R01-R03 independent insertion deletion and replacement reverse selectively"_test = [] {
        for (auto count : {0u, 1u})
            for (const auto& inserted : {std::string{}, std::string{"AA"}}) {
                if (count == 0 && inserted.empty())
                    continue;
                peers p;
                auto seed = p.seed();
                auto a = change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = inserted, .offset = 1, .count = count});
                change(*p.b, "b", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "BB", .offset = 3});
                auto merged = inspect(p.a);
                auto expected = "a" + inserted + (count ? "cBBd" : "bcBBd");
                expect(text(merged, "x") == expected);
                expect(merged.conflicts.empty());
                auto reversed = good(p.a, {.action = "reverse", .operation = op("reverse"), .expected = merged.frontier, .target = a.frontier.front()});
                expect(text(inspect(p.a), "x") == "abcBBd");
                good(p.a, {.action = "redo", .operation = op("redo"), .expected = reversed.frontier, .target = a.frontier.front()});
                expect(text(inspect(p.a), "x") == expected);
            }
    };
    "Unicode scalar deletion and complete run replacement preserve independent effects"_test = [] {
        {
            peers p;
            auto seed = p.seed("x", "a😀éb");
            auto a = change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .offset = 1, .count = 1});
            change(*p.b, "b", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "Ω", .offset = 3});
            auto merged = inspect(p.a);
            expect(text(merged, "x") == "aéΩb");
            auto reversed = good(p.a, {.action = "reverse", .operation = op("reverse"), .expected = merged.frontier, .target = a.frontier.front()});
            expect(text(inspect(p.a), "x") == "a😀éΩb");
            good(p.a, {.action = "redo", .operation = op("redo"), .expected = reversed.frontier, .target = a.frontier.front()});
            expect(text(inspect(p.a), "x") == "aéΩb");
        }
        {
            peers p;
            auto seed = p.seed("x", "😀é");
            auto a = change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::write, .path = "x", .text = "替换"});
            change(*p.b, "b", seed.frontier, {.kind = nodes::edit_kind::mode, .path = "x", .executable = true});
            auto merged = inspect(p.a);
            expect(text(merged, "x") == "替换");
            auto reversed = good(p.a, {.action = "reverse", .operation = op("reverse"), .expected = merged.frontier, .target = a.frontier.front()});
            expect(text(inspect(p.a), "x") == "😀é");
            expect(inspect(p.a).files.front().executable);
            good(p.a, {.action = "redo", .operation = op("redo"), .expected = reversed.frontier, .target = a.frontier.front()});
            expect(text(inspect(p.a), "x") == "替换");
            expect(inspect(p.a).files.front().executable);
        }
    };
    "K03 evidence-only batches leave source digests unchanged"_test = [] {
        peers p;
        auto seed = p.seed();
        auto before = inspect(p.a);
        expect(before.files.size() == 1u);
        auto evidence =
            good(p.a, {.action = "apply", .operation = op("evidence"), .expected = seed.frontier, .intent = "Review only", .result = "Actual observation"});
        auto after = inspect(p.a);
        expect(before.source_digest == after.source_digest);
        expect(before.version != after.version);
        expect(evidence.result == "Actual observation");
        change(*p.b, "unrelated", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "B", .offset = 3});
        auto fixed = good(p.a, {.action = "inspect", .source = seed.frontier});
        expect(fixed.version == before.version);
        expect(fixed.source_digest == before.source_digest);
        expect(text(fixed, "x") == "abcd");
    };
    "fixed-version comparison and history retain exact source and tool evidence"_test = [] {
        peers p;
        auto seed = p.seed();
        auto changed = good(p.a, {.action = "apply",
                                  .operation = op("observed"),
                                  .expected = seed.frontier,
                                  .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "AA", .offset = 1}},
                                  .intent = "Add the selected contribution",
                                  .result = "Retained actual result",
                                  .tool = "editor.replace/7"});
        auto difference = good(p.a, {.action = "compare", .expected = seed.frontier, .source = changed.frontier});
        expect(difference.changes.size() == 1u);
        expect(difference.base_version == seed.version);
        expect(difference.version == changed.version);
        expect(difference.changes[0].before->text == "abcd");
        expect(difference.changes[0].after->text == "aAAbcd");
        expect(difference.changes[0].before->id == difference.changes[0].after->id);
        auto history = good(p.a, {.action = "history", .source = changed.frontier});
        expect(history.history.size() == 2u);
        auto found = std::ranges::find(history.history, op("observed"), &nodes::history_entry::operation);
        expect(found != history.history.end());
        expect(found->intent == "Add the selected contribution");
        expect(found->result == "Retained actual result");
        expect(found->tool == "editor.replace/7");
        expect(found->event == changed.receipt) << "a history entry is named by the batch its receipt answers for";
        auto contribution = good(p.a, {.action = "contribution", .target = changed.frontier.front()});
        expect(contribution.changes.size() == 1u);
        expect(contribution.changes.front().after->text == "aAAbcd");
        expect(good(p.a, {.action = "receipt", .target = changed.receipt}).result == "Retained actual result");
    };
    "K05 accepted retries return the original receipt after later head changes"_test = [] {
        peers p;
        auto seed = p.seed();
        nodes::node_request request{.action = "apply",
                                    .operation = op("first"),
                                    .expected = seed.frontier,
                                    .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "A", .offset = 1}},
                                    .result = "original result"};
        auto first = good(p.a, request);
        change(p.a, "later", first.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "B", .offset = 4});
        auto retry = good(p.a, request);
        expect(retry.replayed);
        expect(retry.receipt == first.receipt);
        expect(retry.version == first.version);
        expect(retry.result == "original result");
        request.tool = "another.tool/1";
        expect(attempt(p.a, request).code == "identity_conflict");
        request.tool.clear();
        request.result = "different";
        expect(attempt(p.a, request).code == "identity_conflict");
    };
    "failed request identities survive changes to the attempted input"_test = [] {
        peers p;
        auto seed = p.seed();
        nodes::node_request in{
            .action = "apply", .operation = op("invalid"), .expected = seed.frontier, .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .offset = 50}}};
        expect(attempt(p.a, in).code == "invalid_record");
        in.edits.front().offset = 1;
        in.edits.front().text = "changed";
        expect(attempt(p.a, in).code == "identity_conflict");
        expect(inspect(p.a).frontier == seed.frontier);
    };
    "an abandoned operation never runs, and one that ran answers abandon with its receipt"_test = [] {
        peers p;
        auto seed = p.seed();
        nodes::node_request lost{.action = "apply",
                                 .operation = op("lost"),
                                 .expected = seed.frontier,
                                 .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "A", .offset = 1}}};
        expect(good(p.a, {.action = "abandon", .operation = lost.operation}).receipt.empty());
        expect(attempt(p.a, lost).code == "identity_conflict");
        expect(good(p.a, {.action = "abandon", .operation = lost.operation}).receipt.empty());
        expect(attempt(p.a, {.action = "receipt", .operation = lost.operation}).code == "identity_conflict");
        expect(inspect(p.a).frontier == seed.frontier);
        auto ran = change(p.a, "ran", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "B", .offset = 1});
        expect(good(p.a, {.action = "abandon", .operation = op("ran")}).receipt == ran.receipt);
        expect(good(p.a, {.action = "apply",
                          .operation = op("ran"),
                          .expected = seed.frontier,
                          .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "B", .offset = 1}}})
                   .replayed);
    };
    "R04-R05 file and directory moves preserve another author's text"_test = [] {
        for (bool directory : {false, true}) {
            peers p;
            auto seed = good(p.a, {.action = "apply",
                                   .operation = op("seed"),
                                   .edits = {{.kind = nodes::edit_kind::create, .path = "src/a", .text = "abcd"},
                                             {.kind = nodes::edit_kind::create, .path = "src/b", .text = "second"}}});
            auto a = change(p.a, "move", seed.frontier,
                            {.kind = directory ? nodes::edit_kind::directory_move : nodes::edit_kind::move,
                             .path = directory ? "src" : "src/a",
                             .target = directory ? "lib" : "lib/a"});
            change(*p.b, "edit", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "src/a", .text = "BB", .offset = 3});
            auto merged = inspect(p.a);
            expect(text(merged, "lib/a") == "abcBBd");
            auto reversed = good(p.a, {.action = "reverse", .operation = op("reverse"), .expected = merged.frontier, .target = a.frontier.front()});
            expect(text(inspect(p.a), "src/a") == "abcBBd");
            expect(text(inspect(p.a), "src/b") == "second");
            good(p.a, {.action = "redo", .operation = op("redo"), .expected = reversed.frontier, .target = a.frontier.front()});
            expect(text(inspect(p.a), "lib/a") == "abcBBd");
        }
    };
    "R06 later independent text changes survive reversal and redo"_test = [] {
        for (auto count : {0u, 1u})
            for (const auto& inserted : {std::string{}, std::string{"AA"}}) {
                if (count == 0 && inserted.empty())
                    continue;
                peers p;
                auto seed = p.seed();
                auto a = change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = inserted, .offset = 1, .count = count});
                change(*p.b, "b", a.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "BB", .offset = 3 + inserted.size() - count});
                auto merged = inspect(p.a);
                auto before = text(merged, "x");
                auto reversed = good(p.a, {.action = "reverse", .operation = op("reverse"), .expected = merged.frontier, .target = a.frontier.front()});
                expect(text(inspect(p.a), "x") == "abcBBd");
                good(p.a, {.action = "redo", .operation = op("redo"), .expected = reversed.frontier, .target = a.frontier.front()});
                expect(text(inspect(p.a), "x") == before);
            }
    };
    "R07 sibling removals reverse independently while one shared claim stays a conflict"_test = [] {
        peers p;
        auto seed = p.seed();
        // One writer identity stands in for three callers: each reads before the other publishes, so each removal is a
        // contribution of its own over the seed. Two removals of *different* characters reverse independently.
        auto a = change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .offset = 1, .count = 1});
        auto b = change(*p.b, "b", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .offset = 2, .count = 1});
        expect(a.receipt != b.receipt) << "each removal is its own contribution";
        auto merged = good(p.a, {.action = "inspect"});
        expect(merged.frontier.size() == 2u) << "both removals are the current frontier";
        expect(text(merged, "x") == "ad") << "sibling removals leave the ends";
        expect(merged.conflicts.empty()) << "removals of different characters do not conflict";
        auto reversed = good(p.a, {.action = "reverse", .operation = op("reverse-a"), .expected = merged.frontier, .target = a.receipt});
        expect(text(inspect(p.a), "x") == "abd") << "the other removal remains";
        good(p.a, {.action = "reverse", .operation = op("reverse-b"), .expected = reversed.frontier, .target = b.receipt});
        expect(text(inspect(p.a), "x") == "abcd");
    };
    "R07b removing a character twice refuses the second writer"_test = [] {
        peers p;
        auto seed = p.seed();
        change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .offset = 1, .count = 1});
        auto second = attempt(*p.b, {.action = "apply",
                                     .operation = op("b"),
                                     .expected = seed.frontier,
                                     .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .offset = 1, .count = 1}}});
        expect(second.code == "stale_scope") << second.code;
        auto merged = inspect(p.a);
        expect(text(merged, "x") == "acd");
        expect(merged.frontier.size() == 1u && merged.conflicts.empty()) << "the refused write leaves no conflict to resolve";
    };
    "R08 hidden insertion anchors still retain another author's descendants"_test = [] {
        peers p;
        auto seed = p.seed();
        auto a = change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "AA", .offset = 1});
        change(*p.b, "b", a.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "BB", .offset = 2});
        auto merged = inspect(p.a);
        good(p.a, {.action = "reverse", .operation = op("reverse"), .expected = merged.frontier, .target = a.frontier.front()});
        expect(text(inspect(p.a), "x") == "aBBbcd");
    };
    "R09 recorded source dependencies block an unreviewed reversal"_test = [] {
        peers p;
        auto seed = p.seed();
        auto a = change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "AA", .offset = 1});
        const auto dependent = good(*p.b, {.action = "apply",
                                           .operation = op("b"),
                                           .expected = a.frontier,
                                           .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "dependent", .offset = 2, .count = 1}}});
        auto merged = inspect(p.a);
        auto reversal = attempt(p.a, {.action = "reverse", .operation = op("reverse"), .expected = merged.frontier, .target = a.frontier.front()});
        expect(reversal.code == "dependency_conflict");
        expect(inspect(p.a).frontier == merged.frontier);
        expect(!reversal.conflicts.empty());
        const auto& dependency = reversal.coordination.get().conflict_source;
        expect(dependency && dependency->ranges.size() == 1u && dependency->ranges.front().range.path == "x" &&
               dependency->ranges.front().contribution == dependent.labels.get().revision_name);
        auto combined = good(p.a, {.action = "reverse",
                                   .operation = op("include-dependent"),
                                   .expected = merged.frontier,
                                   .target = a.frontier.front(),
                                   .contributions = {.include_dependents = true}});
        expect(combined.conflicts.empty() && text(inspect(p.a), "x") == "abcd");
        auto restored =
            good(p.a, {.action = "redo", .operation = op("restore-combined"), .expected = combined.frontier, .target = combined.labels.get().contribution});
        expect(text(inspect(p.a), "x") == text(merged, "x"));
        auto reviewed = good(p.a, {.action = "reverse",
                                   .operation = op("reviewed-reverse"),
                                   .expected = restored.frontier,
                                   .target = a.frontier.front(),
                                   .decisions = reversal.conflicts});
        expect(reviewed.conflicts.empty());
        expect(text(inspect(p.a), "x") == "adependentbcd");
    };
    "R10 concurrent activation choices require an explicit fixed-frontier choice"_test = [] {
        peers p;
        auto seed = p.seed();
        auto a = change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "AA", .offset = 1});
        auto x = good(p.a, {.action = "reverse", .operation = op("x-reverse"), .expected = a.frontier, .target = a.frontier.front()});
        auto y = good(*p.b, {.action = "reverse", .operation = op("y-reverse"), .expected = a.frontier, .target = a.frontier.front()});
        // The second caller redoes from the state it published, before it saw the other caller's reversal.
        good(*p.b, {.action = "redo", .operation = op("y-redo"), .expected = {y.receipt}, .target = a.frontier.front()});
        auto merged = inspect(p.a);
        expect(!merged.conflicts.empty());
        auto resolved = good(p.a, {.action = "resolve",
                                   .operation = op("choose-active"),
                                   .expected = merged.frontier,
                                   .target = a.frontier.front(),
                                   .activation = true,
                                   .decisions = merged.conflicts});
        expect(resolved.conflicts.empty());
        expect(text(inspect(p.a), "x") == "aAAbcd");
    };
    "K09 overlapping writes from one base refuse the later writer and leave no conflict"_test = [] {
        for (auto scenario : {"replace_replace", "replace_delete"}) {
            peers p;
            auto seed = p.seed();
            change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "A", .offset = 1, .count = 1});
            auto second = attempt(*p.b, {.action = "apply",
                                         .operation = op("b"),
                                         .expected = seed.frontier,
                                         .edits = {{.kind = nodes::edit_kind::edit,
                                                    .path = "x",
                                                    .text = std::string_view{scenario} == "replace_delete" ? "" : "B",
                                                    .offset = 1,
                                                    .count = 1}}});
            expect(second.code == "stale_scope") << scenario << ": " << second.code;
            auto merged = inspect(p.a);
            expect(merged.conflicts.empty() && text(merged, "x") == "aAcd") << scenario;
        }
    };
    "file modes and removal reverse while retaining another author's text"_test = [] {
        for (auto kind : {nodes::edit_kind::mode, nodes::edit_kind::remove}) {
            peers p;
            auto seed = p.seed();
            auto a = change(p.a, "a", seed.frontier, {.kind = kind, .path = "x", .executable = true});
            if (kind == nodes::edit_kind::remove) {
                auto refused = attempt(*p.b, {.action = "apply",
                                              .operation = op("b"),
                                              .expected = seed.frontier,
                                              .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "BB", .offset = 3}}});
                expect(refused.code == "stale_scope") << "an edit of a file another writer removed is refused: " << refused.code;
                auto removed = inspect(p.a);
                auto reversed = good(p.a, {.action = "reverse", .operation = op("reverse"), .expected = removed.frontier, .target = a.frontier.front()});
                expect(text(inspect(p.a), "x") == "abcd");
                good(p.a, {.action = "redo", .operation = op("redo"), .expected = reversed.frontier, .target = a.frontier.front()});
                expect(inspect(p.a).files.empty());
                continue;
            }
            change(*p.b, "b", seed.frontier, {.kind = nodes::edit_kind::edit, .path = "x", .text = "BB", .offset = 3});
            auto merged = inspect(p.a);
            if (kind == nodes::edit_kind::mode)
                expect(merged.files.front().executable);
            else
                expect(!merged.conflicts.empty());
            auto reversed = good(p.a, {.action = "reverse", .operation = op("reverse"), .expected = merged.frontier, .target = a.frontier.front()});
            expect(reversed.conflicts.empty());
            expect(text(inspect(p.a), "x") == "abcBBd");
            expect(!inspect(p.a).files.front().executable);
            auto redone = good(p.a, {.action = "redo", .operation = op("redo"), .expected = reversed.frontier, .target = a.frontier.front()});
            if (kind == nodes::edit_kind::mode) {
                expect(inspect(p.a).files.front().executable);
                expect(text(inspect(p.a), "x") == "abcBBd");
            } else {
                expect(!redone.conflicts.empty());
                good(p.a, {.action = "reverse", .operation = op("restore-again"), .expected = redone.frontier, .target = a.frontier.front()});
                expect(text(inspect(p.a), "x") == "abcBBd");
            }
        }
    };
    "K09 rename-delete duplicate paths directory collisions and binary alternatives"_test = [] {
        for (auto scenario : {"rename_delete", "duplicate", "directory", "binary"}) {
            peers p;
            nodes::node_reply seed;
            if (std::string_view{scenario} == "binary")
                seed =
                    good(p.a, {.action = "apply", .operation = op("seed"), .edits = {{.kind = nodes::edit_kind::binary_create, .path = "x", .text = "0102"}}});
            else
                seed = p.seed();
            auto second = [&](nodes::edit edit) {
                return attempt(*p.b, {.action = "apply", .operation = op("b"), .expected = seed.frontier, .edits = {edit}});
            };
            if (std::string_view{scenario} == "rename_delete") {
                const auto moved = change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::move, .path = "x", .target = "moved"});
                const auto refused = second({.kind = nodes::edit_kind::remove, .path = "x"});
                expect(refused.code == nodes::code::source_conflict) << refused.code;
                expect(inspect(p.a).frontier == moved.frontier && text(inspect(p.a), "moved") == "abcd");
            } else if (std::string_view{scenario} == "binary") {
                change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::binary, .path = "x", .text = "0001"});
                expect(second({.kind = nodes::edit_kind::binary, .path = "x", .text = "ff00"}).code == "ok");
                expect(!inspect(p.a).conflicts.empty()) << "two binary alternatives stay a recorded conflict";
            } else {
                change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::create, .path = "new", .text = "A"});
                auto path = std::string_view{scenario} == "duplicate" ? "new" : "new/child";
                auto refused = second({.kind = nodes::edit_kind::create, .path = std::string{path}, .text = "B"});
                expect(refused.code == nodes::code::source_conflict) << scenario << ": " << refused.code;
            }
        }
    };
    "K10 a new overlapping candidate is outside a prior conflict decision"_test = [] {
        peers p;
        auto seed = change(p.a, "seed", {}, {.kind = nodes::edit_kind::binary_create, .path = "x", .text = "00"});
        change(p.a, "a", seed.frontier, {.kind = nodes::edit_kind::binary, .path = "x", .text = "01"});
        change(*p.b, "b", seed.frontier, {.kind = nodes::edit_kind::binary, .path = "x", .text = "02"});
        auto merged = inspect(p.a);
        auto resolved = good(p.a, {.action = "resolve", .operation = op("resolve"), .expected = merged.frontier, .decisions = merged.conflicts});
        expect(resolved.conflicts.empty());
        change(*p.c, "c", seed.frontier, {.kind = nodes::edit_kind::binary, .path = "x", .text = "03"});
        expect(!inspect(p.a).conflicts.empty()) << "a later overlapping contribution is outside the prior decision";
    };
    "native source reads remain available while the writer entry is occupied"_test = [] {
        test::scratch tmp{"native-reader"};
        storage::native_nodes registry;
        auto seed = registry.with(tmp.dir / "node", [](nodes::local_node& node) {
            node.initialize();
            return node.call({.action = "apply",
                              .operation = content::hash_of("reader-seed").str(),
                              .owner = node.node_id(),
                              .edits = {{.kind = nodes::edit_kind::create, .path = "x", .text = "retained"},
                                        {.kind = nodes::edit_kind::create, .path = "y", .text = "retained"}}});
        });
        expect((seed.code == "ok") >> fatal);
        std::promise<void> entered, finish;
        auto release = finish.get_future();
        auto occupied = entered.get_future();
        std::jthread writer([&] {
            registry.with(tmp.dir / "node", [&](nodes::local_node&) {
                entered.set_value();
                release.wait();
            });
        });
        occupied.wait();
        auto read = std::async(std::launch::async, [&] {
            return registry.with(tmp.dir / "node", [](nodes::local_node& node) { return node.call({.action = "read", .target = "x"}); }, true);
        });
        auto available = read.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        finish.set_value();
        auto result = read.get();
        expect(available);
        expect(result.version == seed.version);
        expect((result.files.size() == 1u) >> fatal);
        expect(result.files.front().text == "retained");
        writer.join();
        std::atomic<bool> done = false, consistent = true;
        std::barrier start{2};
        std::jthread publications([&] {
            try {
                auto frontier = seed.frontier;
                start.arrive_and_wait();
                for (int i = 0; i < 32; ++i) {
                    auto accepted = registry.with(tmp.dir / "node", [&](nodes::local_node& node) {
                        return node.call({.action = "apply",
                                          .operation = content::hash_of("reader-publication-" + std::to_string(i)).str(),
                                          .owner = node.node_id(),
                                          .expected = frontier,
                                          .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = std::to_string(i) + ":"},
                                                    {.kind = nodes::edit_kind::edit, .path = "y", .text = std::to_string(i) + ":"}}});
                    });
                    if (accepted.code != "ok")
                        consistent = false;
                    frontier = accepted.frontier;
                }
            } catch (...) {
                consistent = false;
            }
            done = true;
        });
        start.arrive_and_wait();
        int observations = 0;
        do {
            auto observed = registry.with(tmp.dir / "node", [](nodes::local_node& node) { return node.call({.action = "inspect"}); }, true);
            if (observed.code != "ok" || observed.files.size() != 2 || observed.files[0].text != observed.files[1].text)
                consistent = false;
            ++observations;
        } while (!done || observations < 8);
        publications.join();
        expect(consistent.load());
        expect(observations >= 8);
    };
};
} // namespace

auto main(int argc, const char** argv) -> int {
    boost::ut::suite<"node">{cases};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
