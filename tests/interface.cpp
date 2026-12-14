import boost.ut;
import std;
import async;
import coroutine;
import native;
import http;
import languages;
import rustc;
import lean;
import json;
import mcp;
import configuration;
import tools;
import metrics;
import front;
import principal;
import content;
import workspace;
import storage;
import syntax;
import difference;
import kernel;
import durability;
import constants;
import archive;
import sodium;
import gateway;
import host;
import spdlog;
import number;

#include "gateway_fixture.hpp"

auto main() -> int {
    using namespace boost::ut;

    "MCP cancellation targets only the issuing session when request IDs coincide"_test = [] {
        struct waiting_tools {
            native::scheduler io;
            std::stop_token release;

            auto list(mcp::call_context) -> std::vector<mcp::tool> { return {}; }
            auto call(std::string_view, json::value, mcp::notifier&, const principals::actor&, mcp::call_context) -> coroutine::task<mcp::tool_outcome> {
                co_await coroutine::when_signalled(io, release);
                co_return mcp::tool_outcome{.text = "done"};
            }
        };
        native::context context;
        std::stop_source release;
        mcp::inflight active;
        waiting_tools tools{context.get_scheduler(), release.get_token()};
        mcp::server rpc{active, "test", "0", tools};
        mcp::server peer{active, "test", "0", tools};
        const auto actor = principals::service_actor("test");
        const mcp::request call{.jsonrpc = "2.0", .method = "tools/call", .id = mcp::key{1}, .params = json::object{{"name", "wait"}}};
        const mcp::request cancel{.jsonrpc = "2.0", .method = "notifications/cancelled", .params = json::object{{"requestId", 1}}};
        std::optional<mcp::response> first, second, closed;
        auto invoke = [&](std::string_view session, std::optional<mcp::response>& result) -> coroutine::task<> {
            mcp::notifier note;
            result = co_await rpc.handle(call, note, actor, session);
        };
        cores::run(context, coroutine::with_scope([&](coroutine::scope& calls) -> coroutine::task<> {
                       calls.spawn(invoke("first", first));
                       calls.spawn(invoke("second", second));
                       calls.spawn(invoke("closed", closed));
                       peer.close({principals::identity_key(actor), {}, "closed"});
                       mcp::notifier note;
                       co_await peer.handle(cancel, note, actor, "first");
                       release.request_stop();
                       co_await calls.join();
                   }));
        expect(first && first->error.value && first->error.value->code.value == mcp::code::request_cancelled);
        expect(second && second->result.value.has_value());
        expect(closed && closed->error.value && closed->error.value->code.value == mcp::code::request_cancelled);
    };

    const auto dsn = host::environment_value("FUGHETTA_TEST_POSTGRES_DSN");
    if (storage::database::dialect() == sql::dialect::postgres && !dsn) {
        spdlog::info("skipped: set FUGHETTA_TEST_POSTGRES_DSN to test a PostgreSQL build");
        return 0;
    }
    const storage::options journals{.path = {}, .dsn = dsn.value_or(""), .pool_size = 2};

    "archive publishes complete chunked replacements on the service scheduler"_test = [&] {
        native::context context;
        auto io = context.get_scheduler();
        execution::thread_pool disk{1};
        nodes::archive::files archive{io, disk};
        const auto target = std::filesystem::temp_directory_path() / std::format("fughetta-archive-{}", std::random_device{}());
        auto roundtrip = [&]() -> coroutine::task<> {
            std::string bytes((2u << 20) + 7, 'a');
            bytes.back() = 'z';
            co_await archive.write(target, bytes);
            expect((co_await archive.read(target)) == bytes);
            auto stream = co_await nodes::archive::file_buffer::open(io, disk, target, true);
            co_await stream.write(std::as_bytes(std::span{bytes}.first(7)));
            co_await stream.finish();
            expect((co_await archive.read(target)) == bytes.substr(0, 7));
            co_await archive.write(target, "");
            expect((co_await archive.read(target)).empty());
        };
        cores::run(context, roundtrip());
        std::filesystem::remove(target);
    };

    "a suspended project resumes with its agents, subscriptions, write-through, and idle expiry"_test = [&] {
        const auto root = std::filesystem::temp_directory_path() / std::format("fughetta-lifecycle-{}", std::random_device{}());
        std::filesystem::create_directories(root / "proj/src");
        std::filesystem::create_directory(root / "state");
        std::ofstream{root / "proj/src/other.cpp"} << "int other() { return 0; }\n";
        config::document doc{};
        doc.projects["demo"].root = (root / "proj").string();
        config::store store{std::move(doc), root / "config.json"};
        std::mutex store_mutex;
        execution::thread_pool disk_pool{2};
        cores::io_context<native::context> ctx{1};
        ctx.run([&](native::scheduler& io, std::size_t core) -> coroutine::task<> {
            tools::workspace_registry registry;
            registry.workspaces.keep_in(journals);
            tools::services svc{
                .config = {.store = store, .store_mutex = store_mutex, .rt = ctx, .core = core},
                .io = io,
                .disk_pool = disk_pool,
                .registry = registry,
                .storage_root = root / "state",
            };
            tools::standard::bound toolbox{svc};
            principals::actor owner{.issuer = "local", .user = "tester", .caller = "tester", .role = principals::role::owner};
            mcp::notifier note{};
            const auto shared = svc.create_worldlines("demo", {}, 1).front();
            auto call = [&](std::string handle, std::string_view tool, json::object args) {
                args["project"] = "demo";
                args["handle"] = std::move(handle);
                args["worldline"] = shared;
                return toolbox.call(tool, std::move(args), note, owner, mcp::call_context{});
            };
            auto rev_of = [](const mcp::tool_outcome& res) {
                return util::parse_number<std::int64_t>(json::from_value<tools::surface::files::change_output>(*res.data).value().revision).value();
            };
            auto handles = [&] {
                return svc.present("demo") | std::views::transform([](const auto& entry) { return entry.handle; }) | std::ranges::to<std::set>();
            };

            const auto made = co_await call("writer", "write",
                                            json::object{{"path", "src/kept.cpp"},
                                                         {"operation_id", "create-kept"},
                                                         {"content", "int kept(int v) { return v; }\nint twice(int v) { return kept(v) * 2; }\n"}});
            expect(!made.error) << made.text;
            const auto quiet = co_await call(
                "writer", "edit",
                json::object{{"path", "src/kept.cpp"}, {"old_string", "return v;"}, {"new_string", "return v + 0;"}, {"base_revision", rev_of(made)}});
            expect(!quiet.error) << quiet.text;
            svc.registry.write_through(true);
            const auto before = co_await call("watcher", "read", json::object{{"path", "src/kept.cpp"}});
            expect(!before.error && before.text.contains("return v + 0;"));
            expect(handles() == std::set<std::string>{"watcher", "writer"});
            const auto persisted = co_await io::blocking(io, disk_pool, [&] {
                auto& values = svc.registry.graph(disk_pool, svc.storage_root);
                return values.records().select<tools::stored_agents>(sql::eq<&tools::stored_agent::project>(std::string{"demo"})) |
                       std::views::transform(&tools::stored_agent::handle) | std::ranges::to<std::set>();
            });
            expect(persisted == std::set<std::string>{"watcher", "writer"});

            expect(co_await io::blocking(io, disk_pool, [&] { return svc.suspend("demo"); }));
            expect(svc.registry.agents.in("demo").empty());
            expect(handles() == std::set<std::string>{"watcher", "writer"});

            const auto loud = co_await call(
                "writer", "edit",
                json::object{
                    {"path", "src/kept.cpp"}, {"old_string", "int kept(int v)"}, {"new_string", "int kept(long v)"}, {"base_revision", rev_of(quiet)}});
            expect(!loud.error && loud.text.contains("contract conflict") && loud.text.contains("watcher") && loud.text.contains("kept")) << loud.text;

            svc.agent_idle = std::chrono::seconds{-1};
            const auto expired = co_await call(
                "writer", "edit",
                json::object{
                    {"path", "src/kept.cpp"}, {"old_string", "int kept(long v)"}, {"new_string", "int kept(short v)"}, {"base_revision", rev_of(loud)}});
            svc.agent_idle = constants::agent_idle;
            expect(!expired.error && !expired.text.contains("contract conflict")) << expired.text;
            ctx.stop();
        });
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    };

    "attribution traces a byte range to the writes behind it and what blocks undoing them"_test = [&] {
        const auto temp = std::filesystem::temp_directory_path() / std::format("fughetta-blame-{}", std::random_device{}());
        const auto origin = temp / "origin", state = temp / "state";
        std::filesystem::create_directories(origin);
        std::ofstream{origin / "a.txt"} << "one two three";
        {
            workspaces::workspace w{origin, state / "world", state, journals};
            const auto edit = [&](std::size_t begin, std::size_t end, std::string_view text, std::string handle) {
                const syntax::replacement r{begin, end, text};
                w.hold().write("a.txt", std::span{&r, 1}, workspaces::author{handle, "prompt of " + handle});
            };
            const auto revisions = [](const std::vector<workspaces::blame_entry>& found) {
                std::vector<std::int64_t> out;
                for (const auto& e : found)
                    out.push_back(e.revision);
                return out;
            };
            edit(0, 3, "ONE", "alice");
            edit(8, 13, "THREE", "bob");
            edit(3, 7, "", "carol");
            expect(std::string{w.parsed(w.snapshot(), "a.txt")->text()} == "ONE THREE");
            auto found = w.attribute("a.txt", 0, 3);
            expect(revisions(found) == std::vector<std::int64_t>{1, 3});
            expect(found[0].handle == "alice" && found[0].prompt == "prompt of alice" && found[0].inserted && found[0].deleted);
            expect(found[1].handle == "carol" && !found[1].inserted && found[1].deleted && found[0].at > 0);
            found = w.attribute("a.txt", 4, 9);
            expect(revisions(found) == std::vector<std::int64_t>{2} && found[0].handle == "bob");
            expect(revisions(w.attribute("a.txt", 3, 4)) == std::vector<std::int64_t>{1, 3});
            expect(throws<std::out_of_range>([&] { (void)w.attribute("a.txt", 4, 3); }));
            expect(throws<std::out_of_range>([&] { (void)w.attribute("a.txt", 0, 10); }));

            edit(3, 3, "x", "alice");
            expect(std::string{w.parsed(w.snapshot(), "a.txt")->text()} == "ONEx THREE");
            found = w.attribute("a.txt", 0, 4);
            expect(revisions(found) == std::vector<std::int64_t>{1, 3, 4});
            expect(found[2].inserted && !found[2].deleted);
            expect(found[0].blocked_by == std::vector<std::int64_t>{3, 4} && found[1].blocked_by.empty() && found[2].blocked_by.empty());
            std::vector<std::int64_t> refused;
            try {
                w.hold().toggle(1, false);
            } catch (const workspaces::dependency_conflict& e) {
                refused = e.revisions;
            }
            expect(refused == found[0].blocked_by);
            w.hold().toggle(found[1].revision, false);
            expect(std::string{w.parsed(w.snapshot(), "a.txt")->text()} == "ONEx two THREE");
            expect(revisions(w.attribute("a.txt", 0, 4)) == std::vector<std::int64_t>{1, 4});
            w.hold().toggle(3, true);
            expect(revisions(w.attribute("a.txt", 0, 4)) == std::vector<std::int64_t>{1, 3, 4});

            found = w.attribute("a.txt", 0, 3, 1);
            expect(revisions(found) == std::vector<std::int64_t>{1} && found[0].inserted && found[0].deleted);
            expect(found[0].blocked_by == std::vector<std::int64_t>{3, 4});
            found = w.attribute("a.txt", 8, 13, 2);
            expect(revisions(found) == std::vector<std::int64_t>{2} && found[0].inserted);
            expect(w.attribute("a.txt", 0, 13, 0).empty());
            expect(throws<std::out_of_range>([&] { (void)w.attribute("a.txt", 0, 14, 0); }));

            durability::durable_write(origin / "a.txt", "short");
            expect(w.attribute("a.txt", 8, 13, 0).empty());
            expect(throws<std::out_of_range>([&] { (void)w.attribute("a.txt", 0, 14, 0); }));
            std::filesystem::remove(origin / "a.txt");
            expect(w.attribute("a.txt", 8, 13, 0).empty());
            expect(std::string{w.parsed(w.snapshot(0), "a.txt")->text()} == "one two three");
            expect(throws<std::out_of_range>([&] { (void)w.attribute("a.txt", 0, 14, 0); }));
            w.hold().write("created.txt", "hi", 0, 0, 2);
            expect(throws<std::invalid_argument>([&] { (void)w.attribute("created.txt", 0, 0, 0); }));
            w.hold().remove("a.txt");
            expect(throws<std::invalid_argument>([&] { (void)w.attribute("a.txt", 0, 1, w.revision()); }));

            std::ofstream{origin / "orig.txt"} << "original-bytes";
            const auto before_move = w.revision();
            w.hold().move("orig.txt", "moved.txt");
            const auto after_move = w.revision();
            w.hold().write("orig.txt", "brand-new", 0, 0, 9);
            const auto after_reuse = w.revision();
            w.hold().write("moved.txt", "ORIGINAL-bytes", 0, 8, 8);
            std::filesystem::remove(origin / "orig.txt");
            expect(throws<std::invalid_argument>([&] { (void)w.attribute("moved.txt", 0, 4, before_move); }));
            expect(w.attribute("orig.txt", 0, 14, before_move).empty());
            expect(std::string{w.parsed(w.snapshot(before_move), "orig.txt")->text()} == "original-bytes");
            expect(w.attribute("moved.txt", 0, 14, after_move).empty());
            expect(std::string{w.parsed(w.snapshot(after_move), "moved.txt")->text()} == "original-bytes");
            expect(std::string{w.parsed(w.snapshot(after_reuse), "orig.txt")->text()} == "brand-new");
            expect(std::string{w.parsed(w.snapshot(after_reuse), "moved.txt")->text()} == "original-bytes");
            expect(std::string{w.parsed(w.snapshot(), "orig.txt")->text()} == "brand-new");
            expect(std::string{w.parsed(w.snapshot(), "moved.txt")->text()} == "ORIGINAL-bytes");
        }
        {
            workspaces::workspace w{origin, state / "world", state, journals};
            expect(std::string{w.parsed(w.snapshot(0), "a.txt")->text()} == "one two three");
            expect(std::string{w.parsed(w.snapshot(), "orig.txt")->text()} == "brand-new");
            expect(std::string{w.parsed(w.snapshot(), "moved.txt")->text()} == "ORIGINAL-bytes");
        }
        std::error_code ec;
        std::filesystem::remove_all(temp, ec);
    };

    "incremental syntax handles disjoint UTF-8 replacements and preserves the previous tree"_test = [&] {
        const std::string old = "int café() { return 41; }\nint b() { return 41; }\n";
        const std::string updated = "int café() { return 42; }\nint b() { return (42; }\n";
        const syntax::parsed_file initial{"x.cpp", old};
        const auto a = old.find("41"), b = old.rfind("41");
        const std::array edits{syntax::replacement{b, b + 2, "(42"}, syntax::replacement{a, a + 2, "42"}};
        const auto next = initial.changed(updated, edits);
        expect(initial.error_lines().empty());
        expect(!next.error_lines().empty());
        expect(next.error_lines() == syntax::parsed_file{"x.cpp", updated}.error_lines());
    };

    "CRDT pieces drive incremental CST across UTF-8, line breaks and recovery"_test = [&] {
        const std::string base = "int café() {\r\n  return 1;\r\n}\n";
        crdt::text_buffer<std::uint32_t> runs;
        runs.insert(1, {}, base);
        auto first = runs.visible();
        syntax::parsed_file original{"a.cpp", base};
        const syntax::replacement broken{base.find("1"), base.find("1") + 1, "(2\n"};
        runs.apply(runs.replacement(2, broken.start, broken.end, std::string{broken.text}));
        auto second = runs.visible();
        auto invalid = original.changed(*second, std::span{&broken, 1});
        const syntax::replacement repair{broken.start + 2, broken.start + 2, ")"};
        runs.apply(runs.replacement(3, repair.start, repair.end, ")"));
        auto third = runs.visible();
        auto fixed = invalid.changed(*third, std::span{&repair, 1});
        expect(first->text() == base && !invalid.clean() && fixed.clean());
        expect(invalid.error_lines() == syntax::parsed_file{"a.cpp", second->text()}.error_lines());
        expect(fixed.analyze(true).scopes.front().name == "café");
    };

    "incremental CST over CRDT pieces matches a fresh parse after every random edit batch"_test = [&] {
        const std::array<std::pair<std::string_view, std::string_view>, 5> sources{{
            {"a.cpp", "int café(int x) {\r\n  if (x) { return 1; }\r\n  return g(x, 2);\r\n}\nstruct S { int v; };\n"},
            {"a.rs", "fn main() {\n    let s = \"日本\";\n    if s.len() > 1 { println!(\"{}\", s); }\n}\n"},
            {"a.py", "def f(x):\r\n    if x:\r\n        return [1, 2]\r\n    return {'é': x}\n"},
            {"a.ts", "class A {\n  m(x: number) { return x + 1; }\n  n() { return `t${1}`; }\n}\n"},
            {"a.java", "class B {\n  int m() { return 1; }\n  void n() { m(); }\n}\n"},
        }};
        constexpr std::array<std::string_view, 12> pieces{"{", "}", "(", ")", ";", "\r\n", "\n", " x ", "é", "return ", "\"", "1"};
        std::mt19937 random{20261211};
        std::size_t compared = 0;
        for (const auto& [path, text] : sources) {
            crdt::text_buffer<std::uint32_t> runs;
            runs.insert(1, {}, std::string{text});
            std::string current{text};
            syntax::parsed_file tree{path, text};
            decltype(runs.visible()) alive;
            std::uint32_t id = 2;
            for (int round = 0; round < 40; ++round) {
                std::vector<std::size_t> cuts;
                const auto count = 1 + random() % 3;
                for (std::size_t i = 0; i < count * 2; ++i) {
                    auto at = random() % (current.size() + 1);
                    while (at < current.size() && (static_cast<unsigned char>(current[at]) & 0xC0) == 0x80)
                        ++at;
                    cuts.push_back(at);
                }
                std::ranges::sort(cuts);
                std::vector<std::string> inserted;
                inserted.reserve(count);
                std::vector<syntax::replacement> edits;
                for (const auto [start, stop] : cuts | std::views::adjacent<2> | std::views::stride(2) | std::views::reverse) {
                    const auto end = std::min(stop, start + random() % 6);
                    inserted.push_back(random() % 3 == 0 ? std::string{} : std::string{pieces[random() % pieces.size()]});
                    edits.push_back({start, end, inserted.back()});
                }
                for (const auto& e : edits) {
                    runs.apply(runs.replacement(id++, e.start, e.end, std::string{e.text}));
                    current.replace(e.start, e.end - e.start, e.text);
                }
                auto pieces_now = runs.visible();
                expect(pieces_now->text() == current);
                tree = tree.changed(*pieces_now, edits);
                alive = std::move(pieces_now);
                const syntax::parsed_file fresh{path, current};
                expect(tree.shape() == fresh.shape()) << path << " round " << round;
                expect(tree.error_lines() == fresh.error_lines()) << path << " round " << round;
                ++compared;
            }
        }
        expect(compared == 200u);
    };

    "incremental CST refuses edits that do not turn the previous source into the next"_test = [&] {
        const std::string before = "int a() { return 1; }\n";
        const syntax::parsed_file tree{"a.cpp", before};
        const auto one = before.find('1');
        const syntax::replacement wrong_text{one, one + 1, "2"};
        expect(throws<std::logic_error>([&] { (void)tree.changed("int a() { return 3; }\n", std::span{&wrong_text, 1}); }));
        expect(throws<std::logic_error>([&] { (void)tree.changed("int a() { return 2; }\n ", std::span{&wrong_text, 1}); }));
        const std::array ascending{syntax::replacement{0, 1, "I"}, syntax::replacement{one, one + 1, "2"}};
        expect(throws([&] { (void)tree.changed("Int a() { return 2; }\n", ascending); }));
        const syntax::replacement beyond{before.size(), before.size() + 1, ""};
        expect(throws<std::out_of_range>([&] { (void)tree.changed(before, std::span{&beyond, 1}); }));
        const syntax::replacement right{one, one + 1, "2"};
        expect(tree.changed("int a() { return 2; }\n", std::span{&right, 1}).clean());
    };

    "a build accepts access tokens or gateway sign-ins, never both"_test = [&] {
        using front::signin::oauth, front::signin::tokens;
        static_assert(front::signin::policy<tokens> && front::signin::policy<oauth>);
        static_assert(tokens::mints && !oauth::mints);
        const std::string raw = "caller-token", issuer = "https://gateway.example.com";
        config::auth minted{
            .workspace = {}, .gateway = {}, .tokens = {{.name = "laptop", .hash = content::hash_of(raw).str(), .role = config::token_role::member}}};
        config::auth hosted{.workspace = "acme", .gateway = issuer, .tokens = {}};
        config::validate(minted);
        config::validate(hosted);
        auto both = hosted;
        both.tokens = minted.tokens;
        expect(throws([&] { config::validate(both); }));
        auto pathful = hosted;
        pathful.gateway = issuer + "/api";
        expect(throws([&] { config::validate(pathful); }));
        auto plain = hosted;
        plain.gateway = "http://gateway.example.com";
        expect(throws([&] { config::validate(plain); }));
        tokens::accept(minted);
        oauth::accept(hosted);
        expect(throws([&] { tokens::accept(hosted); }));
        expect(throws([&] { oauth::accept(minted); }));

        const fixture::signer key{"interface", 13};
        oauth::keys().replace(gateway::parse_keys(key.published()));
        auto request = [](std::string_view bearer, http::method method = http::method::POST) {
            http::request head;
            head.method = method;
            head.fields.push_back({"authorization", std::format("Bearer {}", bearer)});
            return head;
        };
        const auto now = fixture::now_seconds();
        const auto signed_in = key.sign(fixture::claims_for("acme", issuer, now, "sign-in-1"));
        std::optional<principals::actor> who;
        expect(!tokens::authenticate(minted, request(raw), who));
        expect(who && who->issuer == "local" && who->caller == "laptop" && who->role == principals::role::member);
        who.reset();
        expect(tokens::authenticate(minted, request(signed_in), who).has_value() && !who);
        expect(!oauth::authenticate(hosted, request(signed_in), who));
        expect(who && who->issuer == issuer && who->caller == "Claude Code" && who->user == "user-1" && who->email == "a@example.com" &&
               who->role == principals::role::member);
        who.reset();
        expect(oauth::authenticate(hosted, request(signed_in), who).has_value() && !who);
        expect(!oauth::authenticate(hosted, request(signed_in, http::method::GET), who));
        who.reset();
        expect(oauth::authenticate(hosted, request(key.sign(fixture::claims_for("other", issuer, now, "sign-in-2"))), who).has_value() && !who);
        expect(oauth::authenticate(both, request(raw), who).has_value() && !who);
        (void)oauth::keys().take_refresh();
        const fixture::signer rotated{"rotated", 17};
        expect(oauth::authenticate(hosted, request(rotated.sign(fixture::claims_for("acme", issuer, now, "sign-in-3"))), who).has_value() && !who);
        expect(oauth::keys().take_refresh());
    };

    "snapshot readers retain complete configurations during publication"_test = [&] {
        config::store store{config::document{}, {}};
        std::atomic<bool> start{}, consistent{true};
        std::jthread reader{[&] {
            start.wait(false);
            for (int i = 0; i < 500; ++i) {
                const auto doc = store.current();
                if (doc->limits.list_max_entries && *doc->limits.list_max_entries != doc->revisions.limits)
                    consistent = false;
            }
        }};
        start.store(true);
        start.notify_one();
        for (std::uint32_t revision = 0; revision < 50; ++revision)
            store.put_limits({.list_max_entries = revision + 1}, revision);
        reader.join();
        expect(consistent.load());
    };

    "syntax classification separates no-op, private body, imports, declarations and opaque edits"_test = [&] {
        const auto classify = [](std::string_view path, std::string before, std::string after) {
            const auto edits = difference::byte_edits(before, after);
            const syntax::parsed_file old_tree{path, before};
            const auto new_tree = old_tree.changed(after, edits);
            return old_tree.classify(new_tree, edits);
        };
        using kind = syntax::change_kind;

        const std::string cpp =
            "export module demo;\nimport std;\n// 中文注释\nint add(int a, int b) {\n    return a + b;\n}\nauto mul(int a) -> int {\n    return a * 2;\n}\n";
        {
            auto next = cpp;
            next.replace(next.find("中文注释"), std::string_view{"中文注释"}.size(), "更新注释");
            expect(classify("demo.cppm", cpp, next).kind == kind::no_op);
        }
        {
            auto next = cpp;
            next.replace(next.find("a + b"), 5, "a + b + 1");
            const auto res = classify("demo.cppm", cpp, next);
            expect(res.kind == kind::private_body);
            expect(res.scopes.size() == 1 && res.scopes[0].name == "add" && res.scopes[0].body_only);
        }
        {
            auto next = cpp;
            next.replace(next.find("a * 2"), 5, "a * 3");
            const auto res = classify("demo.cppm", cpp, next);
            expect(res.kind == kind::private_body);
            expect(res.scopes.size() == 1 && res.scopes[0].name == "mul" && res.scopes[0].body_only);
        }
        {
            auto next = cpp;
            next.replace(next.find("中文注释"), std::string_view{"中文注释"}.size(), "新注释");
            next.replace(next.find("a + b"), 5, "a - b");
            const auto res = classify("demo.cppm", cpp, next);
            expect(res.kind == kind::private_body);
            expect(res.scopes.size() == 1 && res.scopes[0].name == "add");
        }
        {
            auto next = cpp;
            next.replace(next.find("import std;"), 11, "import std;\nimport core;");
            expect(classify("demo.cppm", cpp, next).kind == kind::imports);
        }
        {
            auto next = cpp;
            next.replace(next.find("import std;"), 11, "import std;\nimport core;");
            next.replace(next.find("a + b"), 5, "a - b");
            expect(classify("demo.cppm", cpp, next).kind == kind::declaration);
        }
        {
            auto next = cpp;
            next.replace(next.find("int add(int a, int b)"), 21, "long add(int a, int b)");
            const auto res = classify("demo.cppm", cpp, next);
            expect(res.kind == kind::declaration);
            expect(res.scopes.size() == 1 && res.scopes[0].name == "add" && !res.scopes[0].body_only);
            expect(res.scopes[0].before_bytes.second > res.scopes[0].before_bytes.first);
            expect(res.scopes[0].after_bytes.second > res.scopes[0].after_bytes.first);
        }

        for (const std::string src : {
                 "inline int f() { return 1; }\n",
                 "constexpr int f() { return 1; }\n",
                 "consteval int f() { return 1; }\n",
                 "template <class T> T f(T x) { return 1; }\n",
                 "struct S { int f() { return 1; } };\n",
                 "auto f() { return 1; }\n",
                 "auto f() -> auto { return 1; }\n",
                 "int f(auto x) { return 1; }\n",
                 "inline int f();\nint f() { return 1; }\n",
                 "struct S { inline int f(); };\nint S::f() { return 1; }\n",
             }) {
            auto next = src;
            next.replace(next.find("1"), 1, "2");
            const auto res = classify("a.cppm", src, next);
            expect(res.kind == kind::declaration);
        }

        expect(classify("a.hpp", "int f() { return 1; }\n", "int f() { return 2; }\n").kind == kind::declaration);

        expect(classify("demo.cppm", "module;\n#include <vector>\nexport module demo;\nint f() { return 1; }\n",
                        "module;\n#include <vector>\nexport module demo;\nint f() { return 2; }\n")
                   .kind == kind::private_body);
        expect(classify("demo.cppm", "module;\n#include \"decls.hpp\"\nexport module demo;\nextern \"C++\" int f() { return 1; }\n",
                        "module;\n#include \"decls.hpp\"\nexport module demo;\nextern \"C++\" int f() { return 2; }\n")
                   .kind == kind::declaration);
        expect(classify("demo.cppm", "export module demo;\n#include \"decls.inc\"\nint f() { return 1; }\n",
                        "export module demo;\n#include \"decls.inc\"\nint f() { return 2; }\n")
                   .kind == kind::declaration);
        expect(classify("demo.cppm", "#include \"decls.hpp\"\nint f() { return 1; }\n", "#include \"decls.hpp\"\nint f() { return 2; }\n").kind ==
               kind::declaration);

        expect(classify("a.cpp", "#define STR(x) #x\nconst char* s = STR(a+b);\n", "#define STR(x) #x\nconst char* s = STR(a + b);\n").kind != kind::no_op);

        {
            const std::string overloads = "int f(int x) { return x; }\nint gap() { return 0; }\ndouble f(double x) { return x; }\n";
            auto next = overloads;
            next.replace(next.find("return x;"), 9, "return x + 1;");
            next.replace(next.rfind("return x;"), 9, "return x + 2;");
            const auto res = classify("overloads.cpp", overloads, next);
            expect(res.kind == kind::private_body);
            expect(res.scopes.size() == 2 && res.scopes[0].name == "f" && res.scopes[1].name == "f");
            expect(res.scopes[0].before_bytes.second < res.scopes[1].before_bytes.first);
        }

        {
            const std::string line_src = "// hi\nint f() { return __LINE__; }\n";
            const std::string line_next = "// hi\n\nint f() { return __LINE__; }\n";
            expect(classify("a.cpp", line_src, line_next).kind != kind::no_op);
        }

        expect(classify("a.cpp", "#define X 1\nint f() { return X; }\n", "#define X 2\nint f() { return X; }\n").kind == kind::opaque);
        expect(classify("a.cpp", "#include <vector>\nint f() { return 1; }\n", "#include <string>\nint f() { return 1; }\n").kind == kind::opaque);
        expect(classify("a.cpp", "int f() { return 1; }\n", "int f() { return 1;\n").kind == kind::opaque);
        expect(classify("notes.txt", "hello\n", "world\n").kind == kind::opaque);

        expect(classify("a.ts", "import {a} from './a';\nfunction f(): number { return 1; }\n", "import {a} from './a';\nfunction f(): number { return 2; }\n")
                   .kind == kind::private_body);
        expect(classify("a.ts", "function f() { return 1; }\n", "function f() { return 'x'; }\n").kind == kind::declaration);
        expect(classify("a.ts", "class C { value; constructor() { this.value = 1; } }\n", "class C { value; constructor() { this.value = 'x'; } }\n").kind ==
               kind::declaration);
        expect(
            classify("a.ts", "class C { value: number; constructor() { this.value = 1; } }\n", "class C { value: number; constructor() { this.value = 2; } }\n")
                .kind == kind::private_body);
        expect(classify("a.ts", "// note\nfunction f() { return 1; }\n", "// @ts-ignore\nfunction f() { return 1; }\n").kind != kind::no_op);
        expect(classify("a.rs", "use std::fmt;\nfn f() -> i32 { 1 }\n", "use std::fmt;\nfn f() -> i32 { 2 }\n").kind == kind::private_body);
        expect(classify("a.rs", "const fn f() -> i32 { 1 }\n", "const fn f() -> i32 { 2 }\n").kind == kind::declaration);
        expect(classify("a.rs", "async fn f() -> i32 { 1 }\n", "async fn f() -> i32 { 2 }\n").kind == kind::declaration);
        expect(classify("a.rs", "fn f() -> impl Copy { 1 }\n", "fn f() -> impl Copy { 2 }\n").kind == kind::declaration);
        expect(classify("a.rs", "/// doc\nfn f() -> i32 { 1 }\n", "/// doc2\nfn f() -> i32 { 1 }\n").kind != kind::no_op);
        expect(classify("a.py", "import os\ndef f():\n    return 1\n", "import os\ndef f():\n    return 2\n").kind == kind::private_body);
        expect(classify("a.py", "def f():\n    return 1\n", "def f():\n    yield 1\n").kind == kind::declaration);
        expect(classify("a.py", "import os\ndef f():\n    return 1\n", "import sys\ndef f():\n    return 1\n").kind == kind::imports);

        const std::string before = "int f() { return 1; }\nint g() { return f(); }\n";
        const std::string after = "int f() { return 42; }\nint g() { return f(); }\n";
        const auto edits = difference::byte_edits(before, after);
        const syntax::parsed_file original{"a.cpp", before};
        std::optional<syntax::affected_scope> scope;
        const auto changed = original.changed(after, edits, scope);
        expect(scope && scope->name == "f" && std::ranges::equal(changed.slices(original.slices(), *scope), changed.slices()));
        workspaces::document doc_before{"a.cpp", before};
        const auto previous = doc_before.slices();
        workspaces::document doc_after{doc_before, std::make_unique<crdt::visible_text>(std::make_shared<crdt::run_text>(after)), edits};
        const auto current = doc_after.slices();
        expect(current == syntax::parsed_file{"a.cpp", after}.slices());
        expect(current.at(1).contract == previous.at(1).contract && current.at(1).body != previous.at(1).body);
    };

    return 0;
}
