import std;
import boost.ut;
import coroutine;
import native;
import protocol;
import codec;
import configuration;
import registry;
import usage;
import server;
import client;
import tools;
import fleet;
import mcp;
import support;
import fixture;
import content;

namespace {
using namespace boost::ut;
using namespace std::chrono_literals;
using ctx = native::scheduler;

static constexpr auto cases = [] {
    "business tools work on the main worldline and language preparation errors are explicit"_test = [] {
        test::scratch tmp{"source-tools"};
        config::document document;
        auto native = fixture::cmake("build/native");
        fixture::options<"cmake">(native.builders.at("main")).export_compile_commands = true;
        document.projects["app"].configurations["native"] =
            fixture::graph(std::move(native), {.server = fixture::clice("clice"),
                                               .build_configuration = "native",
                                               .inputs = {{"compilation_database", {language::build_input{"configure", "compilation_database"}}}}});
        config::validate(document);
        config::slots config{1, std::make_shared<const config::document>(std::move(document))};
        cores::io_context<native::context> rt{1};
        routing::router router{rt};
        execution::thread_pool gateway_disk{2}, source_disk{2};
        source_server::service source{rt, tmp.dir / "source", source_disk};
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            auto listener = native::listener{io, {net::ip::address_v4::loopback(), 0}};
            storage::registry files{rt, tmp.dir / "state", config, gateway_disk,
                                    net::ip::tcp::endpoint{net::ip::address_v4{{127, 0, 0, 1}}, listener.local_endpoint().port()}};
            tools::services services{config.slot(0), router, files, 0};
            tools::backlog queue{rt, services};
            services.queue = queue;
            mcp::notifier note;
            const worlds::actor tester{.issuer = "token", .user = "tester", .caller = "suite", .role = "owner"};
            auto run_tasks = [&](coroutine::scope& tasks) -> coroutine::task<> {
                tasks.spawn(queue.serve(io));
                static constexpr auto run_child = [](ctx& io, auto& listener, auto& service, auto& tasks) -> coroutine::task<> {
                    for (;;) {
                        auto [connection, peer] = co_await net::async_accept(listener);
                        tasks.spawn(service.serve(io, std::move(connection), 0));
                    }
                };
                tasks.spawn(run_child(io, listener, source, tasks));
                tools::standard::bound toolbox{services};
                expect(std::ranges::none_of(toolbox.list(), [](const auto& tool) { return tool.name == "jobs"; }));
                co_await fixture::write_file(services, {.project = "app", .path = "a.cpp", .content = "int a;\n", .operation_id = "write"}, note, tester);
                fixture::edit_input edit{.project = "app", .path = "a.cpp", .old_string = "a", .new_string = "alpha", .operation_id = "edit"};
                auto first = co_await fixture::edit_text(services, edit, note, tester);
                auto repeated = co_await fixture::edit_text(services, edit, note, tester);
                expect(!first.replayed && repeated.replayed && repeated.replacements == 1u);
                const auto cold = co_await tools::language_query::query(
                    services, {.project = "app", .configuration = "native", .action = semantic::tool_action::make<"diagnostics">()}, tester);
                expect((cold.code == "analysis_pending" || cold.code == "analysis_in_progress") && cold.version == first.version && !cold.view.value());
                bool failed = false;
                try {
                    co_await tools::language_query::prepare_view(services, {}, {.project = "app", .configuration = "native"}, note, tester);
                } catch (const tools::tool_error& error) {
                    failed = error.code == "no_worker";
                }
                expect(failed) << "analysis without workers never falls back to source execution";
                auto receipt = co_await tools::source_operations::run(
                    services, {}, {.project = "app", .action = "receipt", .operation_id = std::string{"edit"}}, note, tester);
                const auto original = co_await tools::selected(services, "app", "main", first.version, tester);
                expect(receipt.version == original.labels.get().revision_name && receipt.files->at(0).digest == content::hash_of("int alpha;\n"));
                auto history = co_await tools::source_operations::run(services, {}, {.project = "app", .action = "history"}, note, tester);
                auto authored = std::ranges::find(*history.entries, std::string{"edit"}, &tools::source_operations::history_entry::operation_id);
                expect(authored != history.entries->end()) << "history keeps the caller's operation ID";
                co_await fixture::move_file(services, {.project = "app", .from = "a.cpp", .to = "src/a.cpp", .operation_id = "move-26"}, note, tester);
                auto read = co_await fixture::read_file(services, {.project = "app", .path = "src/a.cpp"}, note, tester);
                expect(read.content == "int alpha;\n");
                expect(!std::filesystem::exists(tmp.dir / "state/app"));
            };
            co_await coroutine::with_scope(std::move(run_tasks));
        };
        rt.run(std::move(run_core));
    };

    "node RPCs refuse callers without a role and retain capture results in source storage"_test = [] {
        test::scratch tmp{"source-node"};
        test::source_service server{tmp.dir / "source"};
        const worlds::actor tester{.issuer = "token", .user = "tester", .caller = "suite", .role = "owner"};
        auto endpoint = server.endpoint();
        // A capture takes the files of the project's directory into its node.
        test::spit(tmp.dir / "source/app/x", "captured");
        jobs::node_capture capture{.project = "app",
                                   .ignore = {},
                                   .principal = jobs::source_identity(tester),
                                   .operation = content::hash_of("source-node-capture").str(),
                                   .expected = {},
                                   .intent = "Capture files"};
        auto first = source::call(endpoint, capture);
        expect(first.code == "ok" && !first.replayed);
        auto replay = source::call(endpoint, capture);
        expect(replay.code == "ok" && replay.replayed && replay.version == first.version);
        auto read = source::call(
            endpoint,
            jobs::node_call{.project = "app", .principal = jobs::source_identity(tester), .request = {.action = "read", .target = "x"}, .reading = true});
        expect((read.code == "ok" && read.files.size() == 1u) >> fatal);
        expect(read.files[0].text == "captured");
        expect(std::filesystem::exists(tmp.dir / "source/.nodes/app"));
        auto stranger = tester;
        stranger.role = "visitor";
        auto denied = [&](auto request) {
            try {
                source::call(endpoint, request);
                expect(false) << "node request accepted from a caller that is neither owner nor member";
            } catch (const transport::remote_error& error) {
                expect(error.code == "permission_denied");
            }
        };
        denied(jobs::node_call{.project = "app", .principal = jobs::source_identity(stranger), .request = {.action = "inspect"}, .reading = true});
        auto unauthorized_capture = capture;
        unauthorized_capture.principal = jobs::source_identity(stranger);
        denied(std::move(unauthorized_capture));
        coroutine::stop_source stop;
        stop.request_stop();
        expect(throws<source::stopped>([&] { source::call(endpoint, capture, stop.get_token()); }));
        expect(source::call(endpoint, capture).replayed);
    };

    "directory import and export keep the mainline and the directory equal"_test = [] {
        test::scratch tmp{"source-exchange"};
        test::source_service server{tmp.dir / "source"};
        const worlds::actor tester{.issuer = "token", .user = "tester", .caller = "suite", .role = "owner"};
        auto endpoint = server.endpoint();
        const auto dir = tmp.dir / "checkout";
        const auto executable = [](const std::filesystem::path& p, bool on) {
            std::filesystem::permissions(p, std::filesystem::perms::owner_exec,
                                         on ? std::filesystem::perm_options::add : std::filesystem::perm_options::remove);
        };
        const auto runs = [](const std::filesystem::path& p) {
            return (std::filesystem::status(p).permissions() & std::filesystem::perms::owner_exec) != std::filesystem::perms::none;
        };
        test::spit(dir / "a.txt", "one\n");
        test::spit(dir / "bin/run.sh", "#!/bin/sh\n");
        executable(dir / "bin/run.sh", true);
        test::spit(dir / "data.bin", std::string{"\0\1\2", 3});
        test::spit(dir / ".git/HEAD", "ref: refs/heads/main\n");
        test::spit(dir / "build/out.o", "object");
        auto exchange = [&](jobs::exchange_action action) {
            return source::call(
                endpoint, jobs::node_exchange{
                              .project = "app", .ignore = {"build/"}, .principal = jobs::source_identity(tester), .action = action, .directory = dir.string()});
        };
        auto call = [&](nodes::node_request request) {
            return source::call(endpoint, jobs::node_call{.project = "app", .principal = jobs::source_identity(tester), .request = std::move(request)});
        };
        auto read = [&](std::string path) {
            auto out = call({.action = "read", .target = std::move(path)});
            return out.code == "ok" && out.files.size() == 1u ? std::optional{out.files[0]} : std::nullopt;
        };
        auto apply = [&](std::string op, std::vector<nodes::edit> edits) {
            auto head = call({.action = "head"});
            return call(
                {.action = "apply", .operation = content::hash_of(op).str(), .caller_operation = op, .expected = head.frontier, .edits = std::move(edits)});
        };

        auto first = exchange(jobs::exchange_action::bind);
        expect((first.code == "ok") >> fatal) << first.reason;
        expect(first.files == 3u && first.received == 3u && first.revision.starts_with('@') && first.directory == dir.string());
        auto tree = call({.action = "tree"});
        expect(tree.files.size() == 3u);
        expect(read("a.txt") && read("a.txt")->text == "one\n");
        expect(read("bin/run.sh") && read("bin/run.sh")->executable);
        expect(!read(".git/HEAD") && !read("build/out.o"));
        expect(exchange(jobs::exchange_action::bind).code == nodes::code::already_exists) << "a project is imported once";
        auto idle = exchange(jobs::exchange_action::sync);
        expect(idle.code == "ok" && idle.received == 0u && idle.written == 0u && idle.removed == 0u) << "an unchanged directory syncs nothing";

        // Content and mode of one file change together; a file appears and one disappears.
        test::spit(dir / "bin/run.sh", "#!/bin/sh\nexit 0\n");
        executable(dir / "bin/run.sh", false);
        test::spit(dir / "b.txt", "two\n");
        std::filesystem::remove(dir / "data.bin");
        auto second = exchange(jobs::exchange_action::sync);
        expect((second.code == "ok") >> fatal) << second.reason;
        expect(second.received == 4u && second.written == 0u);
        expect(read("bin/run.sh") && read("bin/run.sh")->text == "#!/bin/sh\nexit 0\n" && !read("bin/run.sh")->executable);
        expect(read("b.txt") && !read("data.bin"));

        // The mainline moves on while the directory gains a file; one sync goes both ways.
        expect(apply("edit-a", {{.kind = nodes::edit_kind::edit, .path = "a.txt", .text = "more\n", .offset = 4}}).code == "ok");
        expect(apply("remove-b", {{.kind = nodes::edit_kind::remove, .path = "b.txt"}}).code == "ok");
        expect(apply("create-c", {{.kind = nodes::edit_kind::create, .path = "src/c.txt", .text = "three\n"}}).code == "ok");
        test::spit(dir / "local.txt", "mine");
        auto out = exchange(jobs::exchange_action::sync);
        expect((out.code == "ok") >> fatal) << out.reason;
        expect(out.received == 1u && out.written == 2u && out.removed == 1u);
        expect(test::slurp(dir / "a.txt") == "one\nmore\n" && test::slurp(dir / "src/c.txt") == "three\n");
        expect(!std::filesystem::exists(dir / "b.txt") && read("local.txt") && read("local.txt")->text == "mine");
        expect(!runs(dir / "bin/run.sh"));
        const auto stamp = std::filesystem::last_write_time(dir / "a.txt");
        auto again = exchange(jobs::exchange_action::sync);
        expect(again.code == "ok" && again.received == 0u && again.written == 0u && again.removed == 0u);
        expect(std::filesystem::last_write_time(dir / "a.txt") == stamp);

        // A hand edit and an agent write to the same file merge, and the directory receives the merged mainline.
        expect(apply("edit-a-again", {{.kind = nodes::edit_kind::edit, .path = "a.txt", .text = "x", .offset = 0}}).code == "ok");
        expect(apply("create-d", {{.kind = nodes::edit_kind::create, .path = "d.txt", .text = "four\n"}}).code == "ok");
        test::spit(dir / "a.txt", "one\nmore\nby hand\n");
        auto merged = exchange(jobs::exchange_action::sync);
        expect((merged.code == "ok") >> fatal) << merged.reason;
        expect(read("a.txt") && read("a.txt")->text == "xone\nmore\nby hand\n");
        expect(test::slurp(dir / "a.txt") == "xone\nmore\nby hand\n" && test::slurp(dir / "d.txt") == "four\n");
        // History marks what a sync already put in the directory.
        expect(apply("create-e", {{.kind = nodes::edit_kind::create, .path = "e.txt", .text = "five\n"}}).code == "ok");
        auto synced = [&](std::string_view operation) {
            for (const auto& entry : call({.action = "history", .max_bytes = 1 << 20, .limit = 100}).history)
                if (entry.operation == operation)
                    return entry.synced.value_or(false);
            throw std::runtime_error("no contribution " + std::string{operation});
        };
        expect(synced("create-d") && !synced("create-e"));

        std::filesystem::create_symlink("a.txt", dir / "link");
        auto special = exchange(jobs::exchange_action::sync);
        expect(special.code == nodes::code::unsupported_content);
        expect(special.paths == std::vector<std::string>{"link"});
        std::filesystem::remove(dir / "link");

        // Deleting keeps a mainline the directory has not received unless it is discarded, and never touches the directory.
        auto remove = [&](bool discard) {
            return source::call(endpoint, jobs::node_remove{.project = "app", .principal = jobs::source_identity(tester), .discard = discard});
        };
        auto kept = remove(false);
        expect(kept.code == nodes::code::unsynced && kept.paths == std::vector<std::string>{"e.txt"} && !kept.removed);
        auto gone = remove(true);
        expect((gone.code == "ok") >> fatal) << gone.reason;
        expect(gone.removed && gone.directory == dir.string());
        expect(test::slurp(dir / "a.txt") == "xone\nmore\nby hand\n");
        expect(exchange(jobs::exchange_action::sync).code == nodes::code::not_found);
        expect(exchange(jobs::exchange_action::bind).code == "ok") << "a deleted project can be imported again";
    };

    "node operation receipts use the project key across workspace callers"_test = [] {
        test::scratch tmp{"source-node-writers"};
        test::source_service server{tmp.dir / "source"};
        const worlds::actor alice{.issuer = "token", .user = "alice", .caller = "suite", .role = "owner"};
        const worlds::actor bob{.issuer = "token", .user = "bob", .caller = "suite", .role = "member"};
        auto endpoint = server.endpoint();
        auto call = [&](const worlds::actor& who, nodes::node_request request) {
            return source::call(endpoint, jobs::node_call{.project = "app", .principal = jobs::source_identity(who), .request = std::move(request)});
        };
        expect(call(alice, {.action = "initialize"}).code == "ok");
        const auto operation = content::hash_of("first-session-operation-1").str();
        const auto second_operation = content::hash_of("second-session-operation-1").str();
        const nodes::node_request initial{
            .action = "apply", .operation = operation, .caller_operation = "1", .edits = {{.kind = nodes::edit_kind::create, .path = "x", .text = "ab"}}};
        auto seed = call(alice, initial);
        expect((seed.code == "ok") >> fatal) << seed.reason;
        expect(seed.operation == "1");
        auto again = call(bob, initial);
        expect(again.replayed && again.receipt == seed.receipt);
        nodes::node_request append{.action = "apply",
                                   .operation = operation,
                                   .caller_operation = "1",
                                   .expected = seed.frontier,
                                   .edits = {{.kind = nodes::edit_kind::edit, .path = "x", .text = "c", .offset = 2}}};
        expect(call(bob, append).code == nodes::code::identity_conflict);
        append.operation = second_operation;
        auto other = call(bob, append);
        expect((other.code == "ok") >> fatal) << other.reason;
        expect(!other.replayed && other.receipt != seed.receipt && other.operation == "1");
        auto history = call(alice, {.action = "history"});
        expect(history.history.size() == 2u);
        for (const auto& entry : history.history) {
            expect(entry.operation == "1");
            const auto fields = json::to_value(entry).to_object().value();
            expect(!fields.get("actor") && !fields.get("author"));
        }
        auto by_receipt = call(bob, {.action = "receipt", .operation = operation});
        expect(by_receipt.operation == "1" && by_receipt.receipt == seed.receipt);
    };
};
} // namespace

auto main(int argc, const char** argv) -> int {
    boost::ut::suite<"source">{cases};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
