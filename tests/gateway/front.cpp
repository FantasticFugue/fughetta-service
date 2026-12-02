import std;
import mnemonic;
import boost.ut;
import coroutine;
import native;
import host;
import http;
import constants;
import configuration;
import content;
import json;
import nodes;
import registry;
import tools;
import mcp;
import fixture;
import commands;
import fleet;
import front;
import world;
import keyring;
import usage;
import support;
import enrollment;
import protocol;
import projectmodel;
import durability;

namespace {
using namespace boost::ut;
using ctx = io::scheduler_of_t<native::context>;
using socket = native::socket;

auto local_platform() -> jobs::platform { return {std::string{host::os}, std::string{host::arch}}; }

struct answer {
    http::status status = 0;
    std::string body;
    std::string content_type;
    std::string allow_origin;
    std::string session;
};

// NOLINTBEGIN(readability-identifier-naming): RFC 9110 method names
constexpr auto PUT = http::method::PUT;
constexpr auto GET = http::method::GET;
constexpr auto DELETE = http::method::DELETE_;
// NOLINTEND(readability-identifier-naming)

struct harness {
    std::string mode;
    // What the harness accepts in one request: a test that seeds a large file raises it.
    std::size_t max_request_bytes = 4096;
    test::scratch tmp{"front"};
    cores::io_context<native::context> rt{1};
    routing::router router{rt};
    execution::thread_pool pool{2};
    front::config_hub hub{rt,
                          config::store{config::parse(std::format(R"({{
      "server": {{ "allowed_origins": ["http://ok.example"], "max_request_bytes": {}, "storage": "{}",
                   "auth": {{ "mode": "{}", "workspace": "{}", "front_token": "sk_front", "tokens": [{{ "name": "tester", "hash": "{}" }}] }} }}
    }})",
                                                                  max_request_bytes, (tmp.dir / "storage").generic_string(), mode,
                                                                  mode == "trusted" ? "acme-id" : "", keyring::hash("sk_test"))),
                                        tmp.dir / "gateway.json"},
                          pool};
    test::source_service source{tmp.dir / "source"};
    storage::registry files{rt, tmp.dir / "storage", hub, pool, source.endpoint()};
    tools::services services{hub.slot(0), router, files, 0};
    tools::backlog queue{rt, services};
    std::chrono::milliseconds heartbeat;
    front::server server{front::context{hub, files, router, rt, 0, nullptr, nullptr, nullptr, services}, heartbeat};
    explicit harness(std::string mode = "token", std::chrono::milliseconds interval = std::chrono::seconds{15}, std::size_t max_request_bytes = 4096)
        : mode(std::move(mode)), max_request_bytes(max_request_bytes), heartbeat(interval) {
        services.queue = queue;
    }
    std::uint16_t port = 0;

    auto ask(ctx& io, http::method method, std::string target, std::string body = {}, std::vector<http::header> fields = {}, bool authenticated = true)
        -> coroutine::task<answer> {
        auto s = co_await io::connect(io, {net::ip::address_v4{{127, 0, 0, 1}}, port});
        test::http_stream transport{s};
        if (authenticated)
            fields.push_back({"authorization", mode == "trusted" ? "Bearer sk_front" : "Bearer sk_test"});
        http::request req{.method = method, .target = std::move(target), .scheme = "http", .authority = "localhost", .fields = std::move(fields)};
        http::v1::client client{transport};
        auto got = co_await http::coroutine::fetch(client, std::move(req), std::string_view{body});
        s.close();
        co_return answer{got.head.status, std::string{got.text()}, std::string{http::find_header(got.head.fields, "content-type").value_or("")},
                         std::string{http::find_header(got.head.fields, "access-control-allow-origin").value_or("")},
                         std::string{http::find_header(got.head.fields, "mcp-session-id").value_or("")}};
    }

    auto save(ctx& io, std::string path, std::string_view value, std::vector<http::header> fields = {}) -> coroutine::task<answer> {
        auto current = co_await ask(io, GET, std::string{path}, {}, std::move(fields));
        // A project that does not exist yet is created from revision 0.
        auto at = current.status == 200 ? current.body.find(R"("revision":)") : std::string::npos;
        auto revision = at == std::string::npos ? std::uint64_t{0} : std::stoull(current.body.substr(at + 11));
        co_return co_await ask(io, PUT, std::move(path), std::format(R"({{"revision":{},"value":{}}})", revision, value));
    }

    auto mcp(ctx& io, std::string_view json, std::vector<http::header> fields = {}) -> coroutine::task<answer> {
        fields.push_back({"content-type", "application/json"});
        co_return co_await ask(io, http::method::POST, "/mcp", std::string{json}, std::move(fields));
    }
};

// A tools/call as the agent plugin sends it: the project, agent and operation number move from the arguments to `_meta`, which also
// asks for the structured value.
auto call(std::string_view tool, std::string_view args, std::string_view meta = "") -> std::string {
    auto arguments = json::read<json::value>(args).value();
    auto supplied = meta.empty() ? json::object{} : json::read<json::value>(meta).value().to_object().value();
    supplied["fughetta/structured"] = true;
    if (auto* fields = std::get_if<json::object>(&arguments.data))
        for (auto [key, name] :
             {std::pair{"project", "fughetta/project"}, std::pair{"agent", "fughetta/agent"}, std::pair{"parent", "fughetta/parent"},
              std::pair{"direction", "fughetta/direction"}, std::pair{"operation_id", "fughetta/operation"}, std::pair{"prompt", "fughetta/prompt"}})
            if (auto found = fields->find(key); found != fields->end()) {
                supplied[name] = found->second;
                fields->erase(found);
            }
    return std::format(R"({{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{{"name":"{}","arguments":{},"_meta":{}}}}})", tool, json::write(arguments),
                       json::write(supplied));
}

auto tool_result(std::string_view body) -> mcp::tool_result {
    struct reply {
        mcp::tool_result result;
    };
    auto parsed = json::read<reply>(body);
    if (!parsed)
        throw std::runtime_error(std::string{parsed.error().what()} + ": " + std::string{body});
    return std::move(parsed->result);
}

template <class T> auto mcp_data(const mcp::tool_result& result) -> T {
    if (!result.structuredContent)
        throw std::runtime_error("Missing MCP structured result");
    const auto body = json::write(*result.structuredContent);
    auto parsed = json::read<T>(body);
    if (!parsed)
        throw std::runtime_error(std::string{parsed.error().what()} + ": " + body);
    return std::move(*parsed);
}

auto exercise_project_mcp(harness& h, ctx& io, const std::string& endpoint) -> coroutine::task<> {
    auto invoke = [&](std::string_view tool, std::string args) -> coroutine::task<mcp::tool_result> {
        auto reply = co_await h.ask(io, http::method::POST, endpoint, call(tool, args));
        expect(fatal(reply.status == 200)) << reply.body;
        co_return tool_result(reply.body);
    };
    // The author's writes hold their files until its handle ends, as a sub-agent's do when it finishes.
    auto finish_author = [&]() -> coroutine::task<> {
        const auto closed = co_await h.ask(io, http::method::POST, "/api/v1/projects/app/handles/close", R"({"agent":"author"})");
        expect(closed.status == 200) << closed.body;
    };
    using change = tools::surface::files::change_output;
    using reading = tools::surface::read::output;
    const auto seed_args =
        R"({"agent":"author","operation_id":"seed-with-two-matches","path":"src/a.cpp","content":"int f() {\n  return 1;\n  return 1;\n}\n"})";
    auto seed = co_await invoke("write", seed_args);
    expect(!seed.isError >> fatal) << seed.content.front().text;
    const auto seeded = mcp_data<change>(seed);
    const auto locks_on_seed = [&]() -> coroutine::task<std::size_t> {
        const auto held = co_await invoke("query", R"({"path":"src/a.cpp"})");
        expect(fatal(!held.isError)) << held.content.front().text;
        co_return mcp_data<tools::surface::query::output>(held).locks.size();
    };
    expect(co_await locks_on_seed() > 0u) << "the author's write holds the file it created";
    co_await finish_author();
    // Closing the handle releases every lock it held and leaves its contribution in history.
    expect(co_await locks_on_seed() == 0u);
    // The plugin's retry of the same write after its handle closed returns the first outcome instead of writing again.
    const auto retried = co_await invoke("write", seed_args);
    expect(!retried.isError) << retried.content.front().text;
    if (retried.isError)
        co_return;
    const auto replay = mcp_data<change>(retried);
    expect(replay.revision == seeded.revision && replay.replayed.value_or(false)) << retried.content.front().text;
    expect(co_await locks_on_seed() == 0u);
    const auto after_close = co_await invoke("history", "{}");
    expect(fatal(!after_close.isError)) << after_close.content.front().text;
    const auto recorded = mcp_data<tools::surface::history::output>(after_close).contributions;
    expect(std::ranges::any_of(recorded, [](const auto& entry) { return entry.tool == "write/1"; })) << after_close.content.front().text;
    {
        // A handle looks at, undoes and redoes its own contribution by the revision its write returned.
        auto note = co_await invoke("write", R"({"agent":"undoer","operation_id":"note","path":"note.txt","content":"kept\n"})");
        expect(!note.isError >> fatal) << note.content.front().text;
        const auto written = mcp_data<change>(note).revision;
        const auto shown = co_await invoke("diff", std::format(R"({{"agent":"undoer","select":"{}"}})", written));
        expect(!shown.isError && shown.content.front().text.contains("+kept")) << shown.content.front().text;
        const auto listed = co_await invoke("history", std::format(R"({{"select":"{}"}})", written));
        expect(!listed.isError >> fatal) << listed.content.front().text;
        const auto entries = mcp_data<tools::surface::history::output>(listed).contributions;
        expect(entries.size() == 1u && entries.front().revision == written && entries.front().handle.has_value() && !entries.front().prompt)
            << listed.content.front().text;
        const auto undone = co_await invoke("undo", std::format(R"({{"agent":"undoer","operation_id":"undo-note","select":"{}"}})", written));
        expect(!undone.isError >> fatal) << undone.content.front().text;
        expect((co_await invoke("read", R"({"path":"note.txt"})")).isError);
        const auto redone = co_await invoke("redo", std::format(R"({{"agent":"undoer","operation_id":"redo-note","select":"{}"}})", written));
        expect(!redone.isError >> fatal) << redone.content.front().text;
        const auto restored = co_await invoke("read", R"({"path":"note.txt"})");
        expect(!restored.isError && mcp_data<reading>(restored).text == "1\tkept\n") << restored.content.front().text;
        const auto closed = co_await h.ask(io, http::method::POST, "/api/v1/projects/app/handles/close", R"({"agent":"undoer"})");
        expect(closed.status == 200) << closed.body;
    }
    {
        // The main agent opens a direction; its sub-agent writes there off the main line, and redo with the name adopts it.
        // The plugin sends the person's prompt with the main agent's next call; the contributions below it refer to it.
        const auto opened =
            co_await invoke("fork", R"({"agent":"lead","operation_id":"fork-try","in":"try","prompt":"Try the other approach.\nKeep it small."})");
        expect(!opened.isError >> fatal) << opened.content.front().text;
        expect(opened.content.front().text.contains("Fughetta direction: try")) << opened.content.front().text;
        const auto again = co_await invoke("fork", R"({"agent":"lead","operation_id":"fork-try-again","in":"try"})");
        expect(again.isError && again.content.front().text.contains("name_conflict")) << again.content.front().text;
        // Three listed words name a handle, so a direction may not take such a name.
        const auto shaped = co_await invoke("fork", R"({"agent":"lead","operation_id":"fork-shaped","in":"abandon-ability-able"})");
        expect(shaped.isError && shaped.content.front().text.contains("name a handle")) << shaped.content.front().text;
        const auto tried = co_await invoke(
            "write", R"({"agent":"helper","parent":"lead","direction":"try","operation_id":"try-note","path":"tried.txt","content":"tried\n"})");
        expect(!tried.isError >> fatal) << tried.content.front().text;
        const auto traced = co_await invoke("history", R"({"agent":"lead","select":"try"})");
        expect(!traced.isError >> fatal) << traced.content.front().text;
        const auto traced_entries = mcp_data<tools::surface::history::output>(traced).contributions;
        expect(traced_entries.size() == 1u && traced_entries.front().prompt == "Try the other approach.\nKeep it small." &&
               traced_entries.front().direction == "try")
            << traced.content.front().text;
        expect(traced.content.front().text.contains("prompt: Try the other approach. …")) << traced.content.front().text;
        expect((co_await invoke("read", R"({"path":"tried.txt"})")).isError);
        // Another sub-agent sent to the direction reads it there.
        const auto seen = co_await invoke("read", R"({"agent":"reviewer","parent":"lead","direction":"try","path":"tried.txt"})");
        expect(!seen.isError && mcp_data<reading>(seen).text == "1\ttried\n") << seen.content.front().text;
        const auto refused = co_await invoke("fork", R"({"agent":"helper","parent":"lead","operation_id":"fork-nested","in":"nested"})");
        expect(refused.isError) << refused.content.front().text;
        // A path narrows the selection: adopting the direction's contributions to tried.txt leaves the other one there.
        const auto skipped = co_await invoke(
            "write", R"({"agent":"helper","parent":"lead","direction":"try","operation_id":"try-skip","path":"extra/skip.txt","content":"skip\n"})");
        expect(!skipped.isError >> fatal) << skipped.content.front().text;
        const auto nowhere = co_await invoke("redo", R"({"agent":"lead","operation_id":"adopt-nowhere","select":"try","path":"docs/"})");
        expect(nowhere.isError && nowhere.content.front().text.contains("touches docs/")) << nowhere.content.front().text;
        const auto adopted = co_await invoke("redo", R"({"agent":"lead","operation_id":"adopt-try","select":"try","path":"tried.txt"})");
        expect(!adopted.isError >> fatal) << adopted.content.front().text;
        const auto landed = co_await invoke("read", R"({"path":"tried.txt"})");
        expect(!landed.isError && mcp_data<reading>(landed).text == "1\ttried\n") << landed.content.front().text;
        expect((co_await invoke("read", R"({"path":"extra/skip.txt"})")).isError);
        const auto withdrawn = co_await invoke("undo", R"({"agent":"lead","operation_id":"withdraw-try","select":"try","path":"tried.txt"})");
        expect(!withdrawn.isError >> fatal) << withdrawn.content.front().text;
        expect((co_await invoke("read", R"({"path":"tried.txt"})")).isError);
        for (const auto* agent : {"helper", "reviewer", "lead"}) {
            const auto closed = co_await h.ask(io, http::method::POST, "/api/v1/projects/app/handles/close", std::format(R"({{"agent":"{}"}})", agent));
            expect(closed.status == 200) << closed.body;
        }
    }
    const auto matches = co_await invoke("grep", R"({"pattern":"return [0-9]+;","path":"src/a.cpp"})");
    expect(!matches.isError && matches.content.front().text.contains("2 matches")) << matches.content.front().text;
    auto read_source = co_await invoke("read", R"({"agent":"reader","path":"src/a.cpp:2-3"})");
    expect(!read_source.isError >> fatal) << read_source.content.front().text;
    expect(mcp_data<reading>(read_source).text == "2\t  return 1;\n3\t  return 1;\n") << read_source.content.front().text;
    auto conflict = co_await invoke("edit", R"({"agent":"reader","operation_id":"1","path":"src/a.cpp","old_string":"return 1;","new_string":"return 2;"})");
    // A retry under the same operation number answers the same.
    auto receipt = co_await invoke("edit", R"({"agent":"reader","operation_id":"1","path":"src/a.cpp","old_string":"return 1;","new_string":"return 2;"})");
    expect(conflict.isError && receipt.isError && conflict.structuredContent == receipt.structuredContent)
        << conflict.content.front().text << " / " << receipt.content.front().text;
    expect(conflict.content.front().text.contains("src/a.cpp:2") && conflict.content.front().text.contains("src/a.cpp:3")) << conflict.content.front().text;

    const auto whole = co_await invoke("read", R"({"path":"src/a.cpp","agent":"reader"})");
    expect(!whole.isError >> fatal) << whole.content.front().text;
    auto rename = co_await invoke("move", R"({"agent":"author","operation_id":"rename-a","path":"src/a.cpp","to":"src/b.cpp"})");
    expect(!rename.isError >> fatal) << rename.content.front().text;
    auto create = co_await invoke("write", R"({"agent":"author","operation_id":"recreate-a","path":"src/a.cpp","content":"int f() { return 9; }\n"})");
    expect(!create.isError >> fatal) << create.content.front().text;
    co_await finish_author();
    // A move keeps the file's identity: what the reader read as src/a.cpp it may now change as src/b.cpp.
    auto edit =
        co_await invoke("edit", R"json({"agent":"reader","operation_id":"2","path":"src/b.cpp#f","old_string":"int f()","new_string":"int renamed()"})json");
    expect(!edit.isError >> fatal) << edit.content.front().text;
    const auto original_path = co_await invoke("read", R"({"path":"src/a.cpp"})");
    const auto moved_path = co_await invoke("read", R"({"agent":"reader","path":"src/b.cpp"})");
    const auto shared_path = co_await invoke("read", R"({"path":"src/b.cpp"})");
    expect(mcp_data<reading>(original_path).text == "1\tint f() { return 9; }\n");
    // The reader's own edit changed the file since its whole read, so reading it again shows the text.
    expect(mcp_data<reading>(moved_path).text.value_or("").starts_with("1\tint renamed()")) << moved_path.content.front().text;
    expect(mcp_data<reading>(shared_path).text.value_or("").starts_with("1\tint renamed()")) << shared_path.content.front().text;
}

static constexpr auto front_suite = [] {
    "export downloads require project grants including shared build cache hits"_test = [] {
        using namespace std::chrono_literals;
        harness h;
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            auto listener = native::listener{io, {net::ip::address_v4::loopback(), 0}};
            h.port = listener.local_endpoint().port();
            auto workers = native::listener{io, {net::ip::address_v4::loopback(), 0}};
            auto connection = co_await io::connect(io, workers.local_endpoint());
            auto [peer, endpoint] = co_await net::async_accept(workers);
            transport::channel<socket> channel{connection};
            transport::dispatcher<socket> dispatch;
            const std::string data = "verified artifact";
            const auto digest = content::hash_of(data);
            projectmodel::document model{
                .producer = "test",
                .producer_version = "current",
                .units = {{.id = "main",
                           .project = "app",
                           .language = "kotlin",
                           .directory = ".",
                           .references = {projectmodel::artifact_reference{.object = {digest.str(), "library.jar"}, .role = "classpath"}}}}};
            const auto model_text = json::write(model);
            const auto model_digest = content::hash_of(model_text);
            builds::exported_file model_file{
                .name = "compile/model", .path = "model.json", .digest = model_digest, .size = model_text.size(), .objects = {{digest, data.size()}}};
            const std::string log = "complete compiler log";
            const auto log_digest = content::hash_of(log);
            int builds = 0, downloads = 0;
            bool fail_download = false;
            bool remove_project = false;
            static constexpr auto handle_sync_offer = [](jobs::sync_offer offer, auto&) -> coroutine::task<jobs::sync_plan> {
                if (offer.retained)
                    co_return jobs::sync_plan{.snapshot = *offer.retained, .needs_tree = true};
                co_return jobs::sync_plan{.snapshot = offer.tree.id()};
            };
            dispatch.on<jobs::sync_offer>(handle_sync_offer);
            auto handle_build_request = [&](jobs::build_request request, auto&) -> coroutine::task<jobs::build_report> {
                ++builds;
                expect(request.exports.at("binary") == "out/app");
                if (remove_project)
                    expect((co_await h.ask(io, DELETE, "/api/v1/projects/app")).status == 200);
                co_return jobs::build_report{.steps = {{.name = "compile",
                                                        .exit_code = 0,
                                                        .output = "log",
                                                        .truncated = true,
                                                        .log = builds::exported_file{"step-0.log", "0.log", log_digest, log.size(), false}}},
                                             .exports = {{"binary", "app", digest, data.size(), true}},
                                             .models = {model_file}};
            };
            dispatch.on<jobs::build_request>(std::move(handle_build_request));
            auto handle_export_read = [&](jobs::export_read request, auto&) -> coroutine::task<jobs::source_bytes> {
                ++downloads;
                if (fail_download)
                    throw std::runtime_error("artifact transport unavailable");
                const auto& value = request.digest == log_digest ? log : request.digest == model_digest ? model_text : data;
                auto part = std::as_bytes(std::span{value}).subspan(request.offset, request.length);
                co_return jobs::source_bytes{{{request.digest, request.offset, value.size(), {part.begin(), part.end()}}}};
            };
            dispatch.on<jobs::export_read>(std::move(handle_export_read));
            co_await channel.post(jobs::hello{.name = "export-builder",
                                              .platform = local_platform(),
                                              .protocol = jobs::protocol_version,
                                              .tools = {"true"},
                                              .toolchain_id = "export-toolchain",
                                              .capabilities = test::capabilities({"true"})});
            auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                static constexpr auto run_child_2 = [](harness& h, native::listener& listener, coroutine::scope& children) -> coroutine::task<> {
                    for (;;) {
                        auto [connection, peer] = co_await net::async_accept(listener);
                        children.spawn(h.server.serve(std::move(connection)));
                    }
                };
                children.spawn(run_child_2(h, listener, children));
                children.spawn(h.router.workers(0).admit(io, std::move(peer)));
                static constexpr auto run_child = [](auto& channel, auto& dispatch, coroutine::scope& children) -> coroutine::task<> {
                    for (;;)
                        children.spawn(dispatch.handle(channel, co_await channel.recv()));
                };
                children.spawn(run_child(channel, dispatch, children));
                children.spawn(h.queue.serve(io));
                while (h.router.workers(0).describe(0).empty())
                    co_await execution::schedule_after(io, 1ms);
                config::settings project;
                project.configurations["native"] = fixture::graph(fixture::commands({"true"}));
                fixture::options<"command">(project.configurations["native"].builders.at("main")).operations.at("build").outputs = {
                    {"model", {"project_model", "out/model.json"}}};
                // Only an operation delivers exports, and it shares no name with a task: the task compiles, the operation `build` delivers.
                auto& native = project.configurations["native"];
                native.tasks["compile"] = native.tasks.at("build");
                native.tasks.erase("build");
                native.operations["build"] = {.tasks = {"compile"}, .exports = {{"binary", "out/app"}}};
                project.default_configurations = {"native"};
                for (auto name : {"app", "other"}) {
                    const auto saved = co_await h.save(io, std::string{"/api/v1/projects/"} + name, config::write(project));
                    expect(saved.status == 200) << saved.body;
                }
                const auto path = "/api/v1/projects/app/exports/" + digest.str();
                expect((co_await h.ask(io, GET, path)).status != 200);
                const auto first = co_await h.mcp(io, call("run", R"({"project":"app","target":"build"})"));
                expect(first.status == 200 && first.body.contains(digest.str())) << first.body;
                expect(builds == 1);
                auto model_object = co_await h.files.read_model(0, "app", {.model = model_digest, .object = {digest}});
                expect(model_object.parts.at(0).total == data.size());
                bool denied = false;
                try {
                    co_await h.files.read_model(0, "other", {.model = model_digest, .object = {digest}});
                } catch (const std::invalid_argument&) {
                    denied = true;
                }
                expect(denied) << "model references require the requesting project's grant";
                const auto log_reply = co_await h.ask(io, GET, "/api/v1/projects/app/exports/" + log_digest.str());
                expect(log_reply.status == 200 && log_reply.body.contains(tools::lines::base64(log)));
                const auto part = co_await h.ask(io, GET, path + "?offset=9&length=8");
                expect(part.status == 200 && part.body.contains(tools::lines::base64("artifact"))) << part.body;
                expect((co_await h.ask(io, GET, path, {}, {}, false)).status == 401);
                const auto other = "/api/v1/projects/other/exports/" + digest.str();
                expect((co_await h.ask(io, GET, other)).status != 200) << "knowing a digest grants no access";
                const auto cached = co_await h.mcp(io, call("run", R"({"project":"other","target":"build"})"));
                expect(cached.status == 200 && cached.body.contains(digest.str())) << cached.body;
                expect(builds == 1) << "identical inputs reuse the existing result";
                model_object = co_await h.files.read_model(0, "other", {.model = model_digest, .object = {digest}});
                expect(model_object.parts.at(0).total == data.size()) << "cached models grant their objects to the new project";
                expect((co_await h.ask(io, GET, other)).status == 200) << "cache recipients gain download access";
                expect((co_await h.ask(io, GET, "/api/v1/projects/missing/exports/" + digest.str())).status != 200);
                expect((co_await h.ask(io, GET, path + "?offset=99")).status != 200);
                fail_download = true;
                const auto previous_downloads = downloads;
                // A source change runs the build again; its outputs match stored bytes, so nothing is downloaded.
                const auto touch = [&](int n) -> coroutine::task<> {
                    const auto written = co_await h.mcp(
                        io, call("write", std::format(R"({{"project":"app","operation_id":"touch-{}","path":"touch.txt","content":"{}\n"}})", n, n)));
                    expect(written.status == 200 && !tool_result(written.body).isError) << written.body;
                };
                co_await touch(1);
                const auto reused = co_await h.mcp(io, call("run", R"({"project":"app","target":"build"})"));
                expect(reused.status == 200 && !reused.body.contains("artifact transport unavailable")) << reused.body;
                expect(builds == 2 && downloads == previous_downloads) << "a rebuild reuses stored artifact and log bytes";
                durability::remove_file(h.tmp.dir / "storage/.exports/blobs" / digest.view());
                co_await touch(2);
                const auto failed = co_await h.mcp(io, call("run", R"({"project":"app","target":"build"})"));
                expect(failed.status == 200 && failed.body.contains("output binary was not delivered: artifact transport unavailable")) << failed.body;
                expect(!failed.body.contains("outcome_unknown")) << "execution results survive delivery failures";
                expect(builds == 3);
                fail_download = false;
                const auto rebuilt = co_await h.mcp(io, call("run", R"({"project":"app","target":"build"})"));
                expect(rebuilt.status == 200 && builds == 4) << "failed delivery invalidates the result cache";
                durability::remove_file(h.tmp.dir / "storage/.exports/blobs" / digest.view());
                const auto stale = co_await h.mcp(io, call("run", R"({"project":"app","target":"build"})"));
                const auto stale_result = mcp_data<tools::surface::start_run::output>(tool_result(stale.body));
                expect(stale.status == 200 && builds == 5 && !stale_result.error && stale_result.conclusion && !stale_result.conclusion->cached)
                    << "a missing model dependency makes this call rebuild instead of returning stale cache";
                const auto repaired = co_await h.mcp(io, call("run", R"({"project":"app","target":"build"})"));
                expect(repaired.status == 200 && builds == 5) << "missing objects do not trap later calls in a stale cache";
                durability::remove_file(h.tmp.dir / "storage/.exports/blobs" / model_digest.view());
                const auto model_miss = co_await h.mcp(io, call("run", R"({"project":"app","target":"build"})"));
                expect(model_miss.status == 200 && builds == 6);
                model_object = co_await h.files.read_model(0, "app", {.model = model_digest, .object = {digest}});
                expect(model_object.parts.at(0).total == data.size()) << "an evicted model is republished on the same cache lookup";
                // run answers within its budget with the conclusion, the log tail and the outputs, first naming the revision it ran.
                const auto ran = co_await h.mcp(io, call("run", R"({"project":"app","target":"build"})"));
                const auto ran_result = tool_result(ran.body);
                expect(fatal(!ran_result.isError && !ran_result.content.empty())) << ran.body;
                const auto ran_view = mcp_data<tools::surface::start_run::output>(ran_result);
                expect(ran_view.revision.starts_with("@") && ran_view.target == "build" && !ran_view.job.empty()) << ran.body;
                expect(ran_view.conclusion && ran_view.conclusion->status == "passed") << ran.body;
                expect(std::ranges::any_of(ran_view.outputs, [](const auto& o) { return o.name == "binary" && o.path == "app"; })) << ran.body;
                const auto ran_text = json::write(ran_result.content.front());
                expect(ran_text.contains(ran_view.revision + " build passed in ") && ran_text.contains("output binary: app (")) << ran_text;
                // A failed step's excerpt starts just before its first error line, wherever that sits in the output.
                std::string noise;
                while (noise.size() < 6000)
                    noise += "[12/90] compiling unit\n";
                const auto excerpt = tools::surface::start_run::excerpt(noise + "[13/90] clang++ -c a.cpp\nFAILED: a.o\na.cpp:3:1: error: boom\n" + noise);
                expect(excerpt.starts_with("...\n") && excerpt.contains("clang++ -c a.cpp\nFAILED: a.o\na.cpp:3:1: error: boom") &&
                       excerpt.contains("more bytes in the step's log output") && excerpt.size() <= constants::run_log_tail + 64)
                    << excerpt;
                // Colors, redrawn progress lines and repeated lines are shown as a terminal would leave them.
                const auto drawn = tools::surface::start_run::terminal(
                    "\x1b[1m\x1b[31ma.cpp:3:1: error:\x1b[0m boom\r\n[1/3] cc a\r[2/3] cc b\r[3/3] link\n\x1b]8;;file:///a\x1b\\a\x1b]8;;\a\x1b(B\n"
                    "warn\nwarn\nwarn\nwarn\nok\nok\n");
                expect(drawn == "a.cpp:3:1: error: boom\n[3/3] link\na\nwarn\n... the line above 3 more times\nok\nok\n") << drawn;
                // History keeps the conclusion on the contribution that produced the revision.
                const auto recorded =
                    tool_result((co_await h.mcp(io, call("history", std::format(R"({{"project":"app","select":"{}"}})", ran_view.revision)))).body);
                expect(fatal(!recorded.isError)) << recorded.content.front().text;
                const auto runs = mcp_data<tools::surface::history::output>(recorded).contributions.at(0).runs.value_or(std::vector<nodes::run_conclusion>{});
                expect(runs.size() == 1u && runs.front().target == "build" && runs.front().status == "passed") << recorded.content.front().text;
                expect(recorded.content.front().text.contains("ran build: passed in ")) << recorded.content.front().text;
                // A handle sent to a direction runs main with that direction, and the conclusion stays on the direction's revision.
                const auto forked =
                    tool_result((co_await h.mcp(io, call("fork", R"({"project":"app","agent":"lead","operation_id":"fork-trial","in":"trial"})"))).body);
                expect(fatal(!forked.isError)) << forked.content.front().text;
                const auto trial = R"("project":"app","agent":"helper","parent":"lead","direction":"trial")";
                const auto trial_write = tool_result(
                    (co_await h.mcp(io, call("write", std::format(R"({{{},"operation_id":"trial-note","path":"trial.txt","content":"t\n"}})", trial)))).body);
                expect(fatal(!trial_write.isError)) << trial_write.content.front().text;
                const auto trial_ran = tool_result((co_await h.mcp(io, call("run", std::format(R"({{{},"target":"build"}})", trial)))).body);
                expect(fatal(!trial_ran.isError)) << trial_ran.content.front().text;
                const auto trial_view = mcp_data<tools::surface::start_run::output>(trial_ran);
                expect(trial_view.revision.starts_with("@") && trial_view.revision != ran_view.revision && trial_view.conclusion &&
                       trial_view.conclusion->status == "passed")
                    << trial_ran.content.front().text;
                // A short log shown whole is neither listed again nor reported as undelivered.
                expect(!trial_ran.content.front().text.contains("not delivered")) << trial_ran.content.front().text;
                const auto trial_history = tool_result((co_await h.mcp(io, call("history", R"({"project":"app","agent":"lead","select":"trial"})"))).body);
                expect(fatal(!trial_history.isError)) << trial_history.content.front().text;
                const auto trial_entries = mcp_data<tools::surface::history::output>(trial_history).contributions;
                expect(trial_entries.size() == 1u && trial_entries.front().revision == trial_view.revision && trial_entries.front().direction == "trial" &&
                       trial_entries.front().runs && trial_entries.front().runs->size() == 1u)
                    << trial_history.content.front().text;
                // query returns a text output inline and names the outputs when the one asked for is missing.
                const auto fetched = co_await h.mcp(io, call("query", std::format(R"({{"project":"app","job":"{}","output":"binary"}})", ran_view.job)));
                const auto fetched_view = mcp_data<tools::surface::query::output>(tool_result(fetched.body));
                expect(fetched_view.fetched && fetched_view.fetched->text == data && fetched_view.fetched->digest == digest.str()) << fetched.body;
                const auto fetched_log =
                    co_await h.mcp(io, call("query", std::format(R"({{"project":"app","job":"{}","output":"log/compile"}})", ran_view.job)));
                expect(mcp_data<tools::surface::query::output>(tool_result(fetched_log.body)).fetched->text == log) << fetched_log.body;
                // A line range picks lines of a text output; one past its end is refused with the line count.
                const auto ranged = tool_result(
                    (co_await h.mcp(io, call("query", std::format(R"({{"project":"app","job":"{}","output":"log/compile:1-3"}})", ran_view.job)))).body);
                const auto ranged_view = mcp_data<tools::surface::query::output>(ranged).fetched;
                expect(ranged_view && ranged_view->text == log && ranged_view->lines == std::optional<std::string>{"lines 1-1 of 1"} &&
                       ranged.content.front().text.contains("name other lines as log/compile:START-END"))
                    << ranged.content.front().text;
                const auto past = co_await h.mcp(io, call("query", std::format(R"({{"project":"app","job":"{}","output":"log/compile:2"}})", ran_view.job)));
                expect(tool_result(past.body).isError && past.body.contains("ends at line 1")) << past.body;
                // A long text is cut at a line end to the inline budget, and says which lines it shows.
                std::string numbered;
                for (int n = 1; n <= 5000; ++n)
                    numbered += std::format("line {}\n", n);
                const auto [cut, cut_lines] = tools::surface::query::slice(numbered, 10, 5000);
                expect(cut.starts_with("line 10\n") && cut.ends_with("\n") && cut.size() <= constants::output_inline_bytes &&
                       cut_lines == std::format("lines 10-{} of 5000", 9 + std::ranges::count(cut, '\n')))
                    << cut_lines;
                expect(tools::surface::query::parse_output("report/a:b.txt").name == "report/a:b.txt" &&
                       tools::surface::query::parse_output("log/build:7").lines == std::optional{std::pair<std::size_t, std::size_t>{7, 7}});
                const auto missing = co_await h.mcp(io, call("query", std::format(R"({{"project":"app","job":"{}","output":"nope"}})", ran_view.job)));
                expect(tool_result(missing.body).isError && missing.body.contains("unknown_output") && missing.body.contains("log/compile")) << missing.body;
                // A download link needs no bearer token; its signature binds the project, the digest and the expiry.
                const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
                const auto link = [&](std::string_view project, std::int64_t expires, std::string_view signed_for) {
                    return std::format("/downloads/{}/{}?expires={}&signature={}", project, digest.str(), expires,
                                       keyring::link_signature(signed_for, digest.str(), expires));
                };
                const auto downloaded = co_await h.ask(io, GET, link("app", now + 60, "app"), {}, {}, false);
                expect(downloaded.status == 200 && downloaded.body == data) << downloaded.body;
                expect((co_await h.ask(io, GET, link("other", now + 60, "app"), {}, {}, false)).status == 403) << "a signature is bound to its project";
                expect((co_await h.ask(io, GET, link("app", now - 1, "app"), {}, {}, false)).status == 403) << "an expired link is refused";
                const auto unknown = co_await h.mcp(io, call("run", R"({"project":"app","target":"nope"})"));
                expect(tool_result(unknown.body).isError && unknown.body.contains("unknown_target") && unknown.body.contains("compile") &&
                       unknown.body.contains("in configuration native"))
                    << unknown.body;
                co_await touch(3);
                remove_project = true;
                const auto removed = co_await h.mcp(io, call("run", R"({"project":"app","target":"build"})"));
                expect(removed.status == 200 && removed.body.contains("output binary was not delivered") &&
                       removed.body.contains("output log/compile was not delivered"))
                    << removed.body;
                expect((co_await h.ask(io, GET, path)).status != 200);
            };
            co_await coroutine::with_scope(std::move(run_children));
        };
        h.rt.run(std::move(run_core));
    };
    "Workspace event subscriptions reset, coalesce and bound slow consumers"_test = [] {
        cores::io_context<native::context> rt{1};
        front::workspace_events events{rt, "workspace-id"};
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            auto first = events.listen(0);
            expect(first->body.take().contains(R"("workspace_id":"workspace-id","changes":15)"));
            events.publish(1);
            events.publish(6);
            co_await execution::schedule_after(io, std::chrono::milliseconds{1});
            expect(first->body.take().contains(R"("changes":7)"));
            auto second = events.listen(0);
            expect(second->body.take().contains("event: reset")) << "every reconnect rereads current state";
            first->send(std::string(65537, 'x'));
            expect(first->closed && first->body.pending_bytes() == 0u) << "slow subscribers have bounded memory";
            std::vector<std::shared_ptr<front::workspace_events::subscription>> held{first, second};
            while (auto sub = events.listen(0))
                held.push_back(std::move(sub));
            expect(held.size() == 64u);
            held.clear();
            first.reset();
            second.reset();
            expect(static_cast<bool>(events.listen(0))) << "closed connections release their slots";
        };
        rt.run(std::move(run_core));
    };
    "Workspace SSE streams committed configuration changes before the response ends"_test = [] {
        harness h;
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            auto l = native::listener{io, {net::ip::address_v4::loopback(), 0}};
            h.port = l.local_endpoint().port();
            auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                static constexpr auto run_child = [](harness& h, native::listener& l, coroutine::scope& children) -> coroutine::task<> {
                    for (;;) {
                        auto [connection, peer] = co_await net::async_accept(l);
                        children.spawn(h.server.serve(std::move(connection)));
                    }
                };
                children.spawn(run_child(h, l, children));
                auto denied = co_await h.ask(io, GET, "/api/v1/events", {}, {}, false);
                expect(denied.status == 401);
                auto socket = co_await io::connect(io, l.local_endpoint());
                test::http_stream transport{socket};
                http::v1::client client{transport};
                http::request req{.method = GET,
                                  .target = "/api/v1/events",
                                  .scheme = "http",
                                  .authority = "localhost",
                                  .fields = {{"authorization", "Bearer sk_test"}, {"origin", "http://ok.example"}, {"last-event-id", "old-process"}}};
                req.fields.push_back({"host", "localhost"});
                http::span_body empty{std::span<const std::byte>{}};
                auto response = co_await http::coroutine::request(client, std::move(req), empty);
                expect(response.head.status == 200);
                expect(http::find_header(response.head.fields, "content-type") == std::optional<std::string_view>{"text/event-stream"});
                expect(http::find_header(response.head.fields, "x-accel-buffering") == std::optional<std::string_view>{"no"});
                expect(http::find_header(response.head.fields, "access-control-allow-origin") == std::optional<std::string_view>{"http://ok.example"});
                std::array<std::byte, 4096> buffer;
                auto n = co_await http::coroutine::read(response.body, buffer);
                std::string first{reinterpret_cast<const char*>(buffer.data()), n};
                expect(first.contains("event: reset"));
                auto saved = co_await h.save(io, "/api/v1/projects/sse", "{}");
                expect(saved.status == 200) << saved.body;
                std::string update;
                while (!update.contains("event: change")) {
                    auto count = co_await coroutine::deadline(io, std::chrono::seconds{2}, http::coroutine::read(response.body, buffer));
                    if (!count || !*count)
                        break;
                    update.append(reinterpret_cast<const char*>(buffer.data()), *count);
                }
                expect(update.contains(R"("changes":8)")) << update;
                socket.close();
            };
            co_await coroutine::with_scope(std::move(run_children));
        };
        h.rt.run(std::move(run_core));
    };
    static constexpr auto keepalive_case = [](std::string_view meta) {
        using namespace std::chrono_literals;
        harness h{"token", 10ms};
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            auto listener = native::listener{io, {net::ip::address_v4::loopback(), 0}};
            h.port = listener.local_endpoint().port();
            auto worker_listener = native::listener{io, {net::ip::address_v4::loopback(), 0}};
            auto worker_socket = co_await io::connect(io, worker_listener.local_endpoint());
            auto [worker_peer, endpoint] = co_await net::async_accept(worker_listener);
            transport::channel<socket> worker_channel{worker_socket};
            co_await worker_channel.post(jobs::hello{.name = "queued-builder",
                                                     .platform = local_platform(),
                                                     .protocol = jobs::protocol_version,
                                                     .tools = {"true"},
                                                     .toolchain_id = "test-toolchain",
                                                     .capabilities = test::capabilities({"true"})});
            auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                static constexpr auto run_child = [](harness& h, native::listener& listener, coroutine::scope& children) -> coroutine::task<> {
                    for (;;) {
                        auto [connection, peer] = co_await net::async_accept(listener);
                        children.spawn(h.server.serve(std::move(connection)));
                    }
                };
                children.spawn(run_child(h, listener, children));
                children.spawn(h.router.workers(0).admit(io, std::move(worker_peer)));
                while (h.router.workers(0).describe(0).empty())
                    co_await execution::schedule_after(io, 1ms);
                children.spawn(h.queue.serve(io));
                co_await h.save(io, "/api/v1/config/limits", R"({"concurrent_builds":1})");
                config::settings project;
                project.configurations["test"] = fixture::graph(fixture::commands({"true"}));
                project.default_configurations = {"test"};
                co_await h.save(io, "/api/v1/projects/app", config::write(project));
                co_await h.ask(
                    io, http::method::POST, "/api/v1/projects/app/source",
                    R"({"project":"app","action":"apply","observed":"@0","operation_id":"seed","changes":[{"kind":"create","path":"a.txt","text":"a"}]})");
                auto run_operation = [&io](tools::services&, jobs::progress_log&, std::map<std::string, std::string, std::less<>>,
                                           std::string) -> coroutine::task<std::optional<tools::backlog::outcome>> {
                    co_await execution::schedule_after(io, 30s);
                    co_return tools::config_result{.configuration = "blocker", .ok = true};
                };
                auto blocker = co_await h.queue.submit(
                    0, {.key = "blocker", .project = "app", .configuration = "blocker", .operation = "blocker", .actor = "blocker", .trees = {"blocker"}},
                    std::move(run_operation));
                struct release {
                    std::shared_ptr<tools::backlog::ticket> ticket;
                    ~release() { ticket->leave(); }
                } guard{blocker};
                auto socket = co_await io::connect(io, listener.local_endpoint());
                test::http_stream transport{socket};
                http::v1::client client{transport};
                http::request request{.method = http::method::POST,
                                      .target = "/mcp",
                                      .scheme = "http",
                                      .authority = "localhost",
                                      .fields = {{"authorization", "Bearer sk_test"}, {"accept", "text/event-stream"}, {"content-type", "application/json"}}};
                auto body = call("run", R"({"project":"app","target":"build"})", meta);
                request.fields.push_back({"content-length", std::to_string(body.size())});
                request.fields.push_back({"host", "localhost"});
                http::span_body payload{std::as_bytes(std::span{body.data(), body.size()})};
                auto response = co_await http::coroutine::request(client, std::move(request), payload);
                std::array<std::byte, 4096> buffer;
                std::string frames;
                while (!frames.contains(": keepalive\n\n") || (!meta.empty() && !frames.contains("queued, "))) {
                    auto count = co_await coroutine::deadline(io, 2s, http::coroutine::read(response.body, buffer));
                    if (!count || !*count)
                        break;
                    frames.append(reinterpret_cast<const char*>(buffer.data()), *count);
                }
                expect(frames.contains(": keepalive\n\n")) << frames;
                expect(meta.empty() != frames.contains("progressToken")) << frames;
                if (meta.empty()) {
                    socket.close();
                    std::optional<std::uint64_t> queued;
                    for (int attempt = 0; attempt < 100 && !queued; ++attempt) {
                        auto jobs = co_await h.queue.list(0);
                        if (const auto job = std::ranges::find(jobs, "test", &tools::backlog::view::configuration); job != jobs.end() && job->state == "queued")
                            queued = job->id;
                        else
                            co_await execution::schedule_after(io, 20ms);
                    }
                    expect(fatal(queued.has_value())) << "the scheduler still holds the execution after the stream disconnects";
                    const worlds::actor owner{.issuer = "token", .user = "tester", .caller = "tester", .role = "owner"};
                    co_await h.queue.cancel(0, *queued, owner);
                } else {
                    for (;;) {
                        auto count = co_await coroutine::deadline(io, 2s, http::coroutine::read(response.body, buffer));
                        expect(fatal(count.has_value()));
                        if (!*count)
                            break;
                        frames.append(reinterpret_cast<const char*>(buffer.data()), *count);
                    }
                    constexpr std::string_view marker{"event: message\ndata: "};
                    const auto last = frames.rfind(marker);
                    expect(fatal(last != std::string::npos));
                    const auto waiting = mcp_data<tools::surface::start_run::output>(tool_result(std::string_view{frames}.substr(last + marker.size())));
                    expect(fatal(!waiting.conclusion && !waiting.job.empty()));
                    expect(waiting.revision == "@1");
                    const auto stopped = co_await h.mcp(io, call("cancel", std::format(R"({{"project":"app","job":"{}"}})", waiting.job)));
                    const auto stopped_view = mcp_data<tools::surface::cancel::output>(tool_result(stopped.body));
                    expect(stopped_view.conclusion && stopped_view.conclusion->status == "cancelled") << stopped.body;
                }
                blocker->leave();
                while (!h.queue.idle())
                    co_await execution::schedule_after(io, 20ms);
            };
            co_await coroutine::with_scope(std::move(run_children));
        };
        h.rt.run(std::move(run_core));
    };
    "a queued execution outlives the MCP wait and can be cancelled with its job"_test = [] { keepalive_case(R"({"progressToken":"heartbeat"})"); };
    "an MCP call without a progress token still streams keepalives"_test = [] { keepalive_case(""); };
    "wait_for, query and cancel follow a job by the name run gave"_test = [] {
        using namespace std::chrono_literals;
        harness h;
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            auto listener = native::listener{io, {net::ip::address_v4::loopback(), 0}};
            h.port = listener.local_endpoint().port();
            auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                static constexpr auto run_child = [](harness& h, native::listener& listener, coroutine::scope& children) -> coroutine::task<> {
                    for (;;) {
                        auto [connection, peer] = co_await net::async_accept(listener);
                        children.spawn(h.server.serve(std::move(connection)));
                    }
                };
                children.spawn(run_child(h, listener, children));
                co_await h.save(io, "/api/v1/config/limits", R"({"wait_seconds":1})");
                config::settings project;
                project.configurations["test"] = fixture::graph(fixture::commands({"true"}));
                project.default_configurations = {"test"};
                co_await h.save(io, "/api/v1/projects/app", config::write(project));
                co_await h.ask(
                    io, http::method::POST, "/api/v1/projects/app/source",
                    R"({"project":"app","action":"apply","observed":"@0","operation_id":"seed","changes":[{"kind":"create","path":"a.txt","text":"a"}]})");
                const worlds::actor owner{.issuer = "token", .user = "tester", .caller = "tester", .role = "owner"};
                // The handle the service binds to agent runner, as the plugin's calls will find it.
                const auto bound = co_await h.files.node(0, "app", {.action = "session_bind", .agent = tools::agent_key(owner, "runner")}, owner, false);
                expect(fatal(bound.code == "ok")) << bound.reason;
                const auto handle = bound.coordination.get().session;
                auto slow = [&io](tools::services&, mcp::notifier& note) -> coroutine::task<tools::results> {
                    for (const auto* stage : {"Checking", "Building", "Checking", "Testing"})
                        note({.method = "notifications/progress", .params = json::object{{"message", stage}}});
                    co_await execution::schedule_after(io, 30s);
                    co_return tools::results{.ok = true};
                };
                const auto running = co_await h.queue.start_execution(
                    0, {.project = "app", .worldline = "main", .version = "@1", .actor = worlds::identity_key(owner), .handle = handle, .target = "test"},
                    std::move(slow));
                const auto name = mnemonic::numbered(running->id);
                const auto ask = [&](std::string_view tool, std::string args) -> coroutine::task<mcp::tool_result> {
                    const auto reply = co_await h.mcp(io, call(tool, args));
                    expect(fatal(reply.status == 200)) << reply.body;
                    co_return tool_result(reply.body);
                };
                // With no arguments, query lists the jobs this handle has running.
                const auto mine = co_await ask("query", R"({"project":"app","agent":"runner"})");
                expect(fatal(!mine.isError)) << mine.content.front().text;
                const auto listed = mcp_data<tools::surface::query::output>(mine).jobs;
                expect(listed.size() == 1u && listed.front().job == name && listed.front().stage == std::optional<std::string>{"Testing"})
                    << mine.content.front().text;
                expect(mine.content.front().text.contains(std::format("job {} runs test, now: Testing", name))) << mine.content.front().text;
                // Every stage entered is kept in order, a stage entered again included, so a follower passes each one on.
                std::size_t seen = 0;
                expect(running->stages_since(seen) == std::vector<std::string>{"Preparing execution inputs", "Checking", "Building", "Checking", "Testing"});
                expect(running->stages_since(seen).empty() && running->entered() == 5u);
                const auto others = co_await ask("query", R"({"project":"app","agent":"other"})");
                expect(mcp_data<tools::surface::query::output>(others).jobs.empty()) << others.content.front().text;
                const auto state = co_await ask("query", std::format(R"({{"project":"app","job":"{}"}})", name));
                const auto state_view = mcp_data<tools::surface::query::output>(state);
                expect(fatal(state_view.job.has_value())) << state.content.front().text;
                expect(!state_view.job->conclusion && state_view.job->target == "test" && state_view.revision == "@1") << state.content.front().text;
                // wait_for answers waiting when the service timeout passes first, with the job's stages.
                const auto waited = co_await ask("wait_for", std::format(R"({{"project":"app","job":"{}"}})", name));
                const auto waited_view = mcp_data<tools::surface::wait_for::output>(waited);
                expect(waited_view.state == tools::surface::wait_for::output::state_kind::waiting && waited_view.job && !waited_view.job->conclusion)
                    << waited.content.front().text;
                expect(waited.content.front().text.contains("test running for ") && waited.content.front().text.contains("Call wait_for with this job;"))
                    << waited.content.front().text;
                const auto cancelled = co_await ask("cancel", std::format(R"({{"project":"app","job":"{}"}})", name));
                const auto cancelled_view = mcp_data<tools::surface::cancel::output>(cancelled);
                expect(cancelled_view.conclusion && cancelled_view.conclusion->status == "cancelled") << cancelled.content.front().text;
                expect(cancelled.content.front().text.contains("cancelled, job " + name)) << cancelled.content.front().text;
                // A job that finishes within the wait returns what a finished run returns, with a short passing output inline.
                auto quick = [](tools::services&, mcp::notifier&) -> coroutine::task<tools::results> {
                    tools::results done{.ok = true};
                    done.results.push_back({.configuration = "test", .ok = true, .steps = {{.name = "test", .exit_code = 0, .output = "all passed\n"}}});
                    co_return done;
                };
                const auto finished = co_await h.queue.start_execution(
                    0, {.project = "app", .worldline = "main", .version = "@1", .actor = worlds::identity_key(owner), .handle = handle, .target = "test"},
                    std::move(quick));
                const auto result = co_await ask("wait_for", std::format(R"({{"project":"app","job":"{}"}})", mnemonic::numbered(finished->id)));
                const auto result_view = mcp_data<tools::surface::wait_for::output>(result);
                expect(result_view.state == tools::surface::wait_for::output::state_kind::finished && result_view.job && result_view.job->conclusion &&
                       result_view.job->conclusion->status == "passed" && result_view.job->log == "all passed\n")
                    << result.content.front().text;
                // A later run of the same target says how long the last passing one took.
                auto again = [&io](tools::services&, mcp::notifier&) -> coroutine::task<tools::results> {
                    co_await execution::schedule_after(io, 30s);
                    co_return tools::results{.ok = true};
                };
                const auto repeated = co_await h.queue.start_execution(
                    0, {.project = "app", .worldline = "main", .version = "@1", .actor = worlds::identity_key(owner), .handle = handle, .target = "test"},
                    std::move(again));
                expect(repeated->expected.has_value());
                const auto repeated_name = mnemonic::numbered(repeated->id);
                const auto repeated_state = co_await ask("query", std::format(R"({{"project":"app","job":"{}"}})", repeated_name));
                expect(repeated_state.content.front().text.contains("(the last passing run took ")) << repeated_state.content.front().text;
                co_await ask("cancel", std::format(R"({{"project":"app","job":"{}"}})", repeated_name));
                // A long passing output, such as a build's warnings, stays out of the answer.
                auto noisy = [](tools::services&, mcp::notifier&) -> coroutine::task<tools::results> {
                    tools::results done{.ok = true};
                    done.results.push_back(
                        {.configuration = "test", .ok = true, .steps = {{.name = "build", .exit_code = 0, .output = std::string(2000, 'w') + "\n"}}});
                    co_return done;
                };
                const auto built = co_await h.queue.start_execution(
                    0, {.project = "app", .worldline = "main", .version = "@1", .actor = worlds::identity_key(owner), .handle = handle, .target = "build"},
                    std::move(noisy));
                const auto built_result = co_await ask("wait_for", std::format(R"({{"project":"app","job":"{}"}})", mnemonic::numbered(built->id)));
                const auto built_view = mcp_data<tools::surface::wait_for::output>(built_result);
                expect(built_view.job && built_view.job->conclusion && built_view.job->log.empty()) << built_result.content.front().text;
                for (const auto* tool : {"wait_for", "query", "cancel"}) {
                    const auto unknown = co_await ask(tool, R"({"project":"app","job":"not-a-job"})");
                    expect(unknown.isError && json::write(*unknown.structuredContent).contains("unknown_job")) << tool << unknown.content.front().text;
                }
                while (!h.queue.idle())
                    co_await execution::schedule_after(io, 20ms);
            };
            co_await coroutine::with_scope(std::move(run_children));
        };
        h.rt.run(std::move(run_core));
    };
    "an MCP answer larger than the progress buffer reaches an SSE reader"_test = [] {
        // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
        harness h{"token", std::chrono::seconds{15}, 96 * 1024};
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            auto listener = native::listener{io, {net::ip::address_v4::loopback(), 0}};
            h.port = listener.local_endpoint().port();
            auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                static constexpr auto run_child = [](harness& h, native::listener& l, coroutine::scope& children) -> coroutine::task<> {
                    for (;;) {
                        auto [connection, peer] = co_await net::async_accept(l);
                        children.spawn(h.server.serve(std::move(connection)));
                    }
                };
                children.spawn(run_child(h, listener, children));
                config::settings project;
                project.configurations["test"] = fixture::graph(fixture::commands({"true"}));
                project.default_configurations = {"test"};
                co_await h.save(io, "/api/v1/projects/app", config::write(project));
                auto limited = co_await h.save(io, "/api/v1/config/limits", R"({"read_max_lines":1})");
                expect((limited.status == 200) >> fatal) << limited.body;
                // A file whose read result is larger than the buffer that bounds what the stream queues ahead of it.
                // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
                const std::string content(80 * 1024, 'x');
                auto seeded = co_await h.ask(
                    io, http::method::POST, "/api/v1/projects/app/source",
                    std::format(
                        R"({{"project":"app","action":"apply","observed":"@0","operation_id":"seed","changes":[{{"kind":"create","path":"a.txt","text":"{}\nsecond line"}}]}})",
                        content));
                expect(seeded.status == 200) << seeded.body.substr(0, 300);
                auto socket = co_await io::connect(io, listener.local_endpoint());
                test::http_stream transport{socket};
                http::v1::client client{transport};
                http::request request{.method = http::method::POST,
                                      .target = "/mcp",
                                      .scheme = "http",
                                      .authority = "localhost",
                                      .fields = {{"authorization", "Bearer sk_test"}, {"accept", "text/event-stream"}, {"content-type", "application/json"}}};
                auto body = call("read", R"({"project":"app","path":"a.txt:1"})", R"({"progressToken":"large"})");
                request.fields.push_back({"content-length", std::to_string(body.size())});
                request.fields.push_back({"host", "localhost"});
                http::span_body payload{std::as_bytes(std::span{body.data(), body.size()})};
                auto response = co_await http::coroutine::request(client, std::move(request), payload);
                std::array<std::byte, 4096> buffer;
                std::string frames;
                for (;;) {
                    auto count = co_await coroutine::deadline(io, std::chrono::seconds{5}, http::coroutine::read(response.body, buffer));
                    expect(static_cast<bool>(count)) << "the stream ends by itself";
                    if (!count || !*count)
                        break;
                    frames.append(reinterpret_cast<const char*>(buffer.data()), *count);
                }
                expect(frames.size() > constants::event_stream_buffer_bytes) << "the answer is larger than the buffer that bounds progress";
                const std::string_view open_marker{"event: message\ndata: "};
                auto open = frames.rfind(open_marker);
                expect(fatal(open != std::string::npos));
                auto final_event = frames.substr(open + open_marker.size());
                expect(final_event.ends_with("\n\n")) << "the response event is complete";
                auto reply = json::read<json::value>(final_event.substr(0, final_event.size() - 2));
                expect(fatal(reply.has_value()));
                auto outer = reply->to_object();
                expect(fatal(outer.has_value()));
                auto id = outer->get("id");
                auto result = outer->get("result");
                auto error = outer->get("error");
                expect(fatal(id.has_value() && result.has_value()));
                expect(id->to_int64().value_or(0) == 1) << "the answer belongs to the request";
                expect(!error.has_value()) << "the request did not fail";
                auto read = json::from_value<mcp::tool_result>(*result).value();
                expect(fatal(read.content.size() == 1u && !read.isError && read.structuredContent.has_value()));
                auto file = json::from_value<tools::surface::read::output>(*read.structuredContent).value();
                expect(file.text == "1\t" + content + '\n' && !file.unchanged_since && file.total_lines == 2u);
                expect(read.content.front().text.contains("1\t" + content));
            };
            co_await coroutine::with_scope(std::move(run_children));
        };
        h.rt.run(std::move(run_core));
    };
    "a trusted front names the caller and its role in headers"_test = [] {
        harness h{"trusted"};
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            static constexpr auto run_operation = [](harness& h, ctx& io) -> coroutine::task<> {
                auto l = native::listener{io, {net::ip::address_v4::loopback(), 0}};
                h.port = l.local_endpoint().port();
                auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                    static constexpr auto run_child = [](harness& h, native::listener& l, coroutine::scope& children) -> coroutine::task<> {
                        for (;;) {
                            auto [connection, peer] = co_await net::async_accept(l);
                            children.spawn(h.server.serve(std::move(connection)));
                        }
                    };
                    children.spawn(run_child(h, l, children));
                    auto anonymous = co_await h.ask(io, GET, "/api/v1/me");
                    expect(anonymous.status == 401) << anonymous.body;
                    std::vector<http::header> caller{{"x-fughetta-workspace", "acme-id"}, {"x-fughetta-user", "user-2"}, {"x-fughetta-role", "member"}};
                    auto missing_token = co_await h.ask(io, GET, "/api/v1/me", {}, caller, false);
                    expect(missing_token.status == 401) << missing_token.body;
                    caller.push_back({"authorization", "Bearer sk_wrong"});
                    auto wrong_token = co_await h.ask(io, GET, "/api/v1/me", {}, caller, false);
                    expect(wrong_token.status == 401) << wrong_token.body;
                    auto health = co_await h.ask(io, GET, "/healthz", {}, {}, false);
                    expect(health.status == 200) << health.body;
                    auto post_health = co_await h.ask(io, http::method::POST, "/healthz", {}, {}, false);
                    expect(post_health.status == 401) << post_health.body;
                    auto preflight = co_await h.ask(io, http::method::OPTIONS, "/api/v1/me", {}, {{"origin", "http://ok.example"}}, false);
                    expect(preflight.status == 401) << preflight.body;
                    for (const auto& role : {"member", "owner", "host"}) {
                        std::vector<http::header> identity{{"x-fughetta-user", "user-2"}, {"x-fughetta-role", role}};
                        auto missing = co_await h.ask(io, GET, "/api/v1/me", {}, identity);
                        expect(missing.status == 401) << role << " without a workspace identity: " << missing.body;
                        identity.push_back({"x-fughetta-workspace", "other-id"});
                        auto wrong = co_await h.ask(io, GET, "/api/v1/me", {}, identity);
                        expect(wrong.status == 401) << role << " with another workspace identity: " << wrong.body;
                        identity.back().value = "acme";
                        auto slug = co_await h.ask(io, GET, "/api/v1/me", {}, identity);
                        expect(slug.status == 401) << role << " with a slug instead of the immutable identity: " << slug.body;
                        identity.back().value = "acme-id";
                        auto matched = co_await h.ask(io, GET, "/api/v1/me", {}, identity);
                        expect(matched.status == 200 && matched.body.contains(std::format(R"("role":"{}")", role)))
                            << role << " with the configured workspace identity: " << matched.body;
                    }
                    std::vector<http::header> member{
                        {"x-fughetta-workspace", "acme-id"}, {"x-fughetta-user", "user-2"}, {"x-fughetta-role", "member"}, {"x-fughetta-issuer", "cloud"}};
                    auto me = co_await h.ask(io, GET, "/api/v1/me", {}, member);
                    expect(me.status == 200 && me.body.contains(R"("user":"user-2")") && me.body.contains(R"("role":"member")") &&
                           me.body.contains(R"("issuer":"cloud")"))
                        << me.body;
                    auto limited = co_await h.ask(io, PUT, "/api/v1/config/limits", R"({"revision":0,"value":{}})", member);
                    expect(limited.status == 403) << limited.body;
                    auto config = co_await h.ask(io, GET, "/api/v1/config", {}, member);
                    expect(config.status == 200 && !config.body.contains(keyring::hash("sk_test"))) << "a member sees no token hashes";
                    auto owner = co_await h.ask(io, PUT, "/api/v1/config/limits", R"({"revision":0,"value":{}})",
                                                {{"x-fughetta-workspace", "acme-id"}, {"x-fughetta-user", "user-1"}, {"x-fughetta-role", "owner"}});
                    expect(owner.status == 200) << owner.body;
                    auto unknown = co_await h.ask(io, GET, "/api/v1/me", {},
                                                  {{"x-fughetta-workspace", "acme-id"}, {"x-fughetta-user", "user-3"}, {"x-fughetta-role", "operator"}});
                    expect(unknown.status == 401) << unknown.body;
                    std::vector<http::header> owner_headers{{"x-fughetta-workspace", "acme-id"}, {"x-fughetta-user", "user-1"}, {"x-fughetta-role", "owner"}};
                    std::vector<http::header> host_headers{{"x-fughetta-workspace", "acme-id"}, {"x-fughetta-user", "cloud"}, {"x-fughetta-role", "host"}};
                    auto grant = R"({"revision":0,"value":{"max_projects":3}})";
                    auto by_owner = co_await h.ask(io, PUT, "/api/v1/config/granted", grant, owner_headers);
                    expect(by_owner.status == 403) << "an owner cannot raise what the host grants: " << by_owner.body;
                    auto by_member = co_await h.ask(io, PUT, "/api/v1/config/granted", grant, member);
                    expect(by_member.status == 403) << by_member.body;
                    auto by_host = co_await h.ask(io, PUT, "/api/v1/config/granted", grant, host_headers);
                    expect(by_host.status == 200 && by_host.body.contains(R"("max_projects":3)")) << by_host.body;
                    auto stale = co_await h.ask(io, PUT, "/api/v1/config/granted", R"({"revision":0,"value":{"max_projects":9}})", host_headers);
                    expect(stale.status == 409 && stale.body.contains(R"("max_projects":3)"))
                        << "a stale grant is refused with the current one: " << stale.body;
                    expect(config::load(h.tmp.dir / "gateway.json").granted->max_projects == std::optional<std::uint32_t>{3}) << "a grant is saved";
                    auto server = co_await h.ask(io, GET, "/api/v1/config/server", {}, owner_headers);
                    expect(server.status == 200 && !server.body.contains("sk_front")) << server.body;
                    auto owner_config = co_await h.ask(io, GET, "/api/v1/config", {}, owner_headers);
                    expect(owner_config.status == 200 && !owner_config.body.contains("sk_front")) << owner_config.body;
                    auto server_revision = std::stoull(server.body.substr(server.body.find(R"("revision":)") + 11));
                    auto to_tokens = co_await h.ask(io, PUT, "/api/v1/config/server",
                                                    std::format(R"({{"revision":{},"value":{{"storage":"{}","auth":{{"mode":"token"}}}}}})", server_revision,
                                                                (h.tmp.dir / "storage").generic_string()),
                                                    owner_headers);
                    expect(to_tokens.status == 403) << "no caller changes how callers are checked: " << to_tokens.body;
                    auto effective = co_await h.ask(io, PUT, "/api/v1/config/limits", R"({"revision":1,"value":{"max_projects":50}})", owner_headers);
                    expect(effective.status == 200) << effective.body;
                    expect(config::resolve_limits(*h.hub.current(0)).max_projects == 3u) << "the grant caps the owner's own limit";
                    auto events = co_await h.ask(io, GET, "/api/v1/usage/events?after=0", {}, member);
                    expect(events.status == 403) << "a member does not read the event log";
                    events = co_await h.ask(io, GET, "/api/v1/usage/events?after=0", {}, host_headers);
                    expect(events.status == 200 && events.body.contains(R"("oldest":)")) << events.body;
                    auto granted = co_await h.ask(io, GET, "/api/v1/config/granted", {}, member);
                    auto granted_revision = std::stoull(granted.body.substr(granted.body.find(R"("revision":)") + 11));
                    auto cleared =
                        co_await h.ask(io, PUT, "/api/v1/config/granted", std::format(R"({{"revision":{},"value":null}})", granted_revision), host_headers);
                    expect(cleared.status == 200 && !config::load(h.tmp.dir / "gateway.json").granted.has_value()) << cleared.body;
                    auto named = co_await h.ask(io, GET, "/api/v1/me", {},
                                                {{"x-fughetta-workspace", "acme-id"},
                                                 {"x-fughetta-user", "user-2"},
                                                 {"x-fughetta-role", "member"},
                                                 {"x-fughetta-caller", "agent-a"},
                                                 {"x-fughetta-email", "two@example.com"}});
                    expect(named.status == 200 && named.body.contains(R"("caller":"agent-a")") && named.body.contains(R"("email":"two@example.com")") &&
                           named.body.contains(R"("issuer":"front")"))
                        << named.body;
                    children.request_stop();
                };
                co_await coroutine::with_scope(std::move(run_children));
            };
            return run_operation(h, io);
        };
        h.rt.run(std::move(run_core));
    };
    "token mode ignores caller headers and takes any case of the bearer scheme"_test = [] {
        harness h;
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            static constexpr auto run_operation = [](harness& h, ctx& io) -> coroutine::task<> {
                auto l = native::listener{io, {net::ip::address_v4::loopback(), 0}};
                h.port = l.local_endpoint().port();
                auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                    static constexpr auto run_child = [](harness& h, native::listener& l, coroutine::scope& children) -> coroutine::task<> {
                        for (;;) {
                            auto [connection, peer] = co_await net::async_accept(l);
                            children.spawn(h.server.serve(std::move(connection)));
                        }
                    };
                    children.spawn(run_child(h, l, children));
                    auto forged = co_await h.ask(io, GET, "/api/v1/me", {}, {{"x-fughetta-user", "intruder"}, {"x-fughetta-role", "owner"}}, false);
                    expect(forged.status == 401) << forged.body;
                    auto own = co_await h.ask(io, GET, "/api/v1/me", {}, {{"x-fughetta-user", "intruder"}});
                    expect(own.status == 200 && own.body.contains(R"("user":"tester")") && !own.body.contains("intruder")) << own.body;
                    auto lower = co_await h.ask(io, GET, "/api/v1/me", {}, {{"authorization", "bearer sk_test"}}, false);
                    expect(lower.status == 200) << lower.body;
                    children.request_stop();
                };
                co_await coroutine::with_scope(std::move(run_children));
            };
            return run_operation(h, io);
        };
        h.rt.run(std::move(run_core));
    };
    "the admin API configures limits and projects"_test = [] {
        harness h;
        std::vector<answer> a;
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            static constexpr auto run_operation = [](harness& h, ctx& io, std::vector<answer>& a) -> coroutine::task<> {
                auto l = native::listener{io, {net::ip::address_v4::loopback(), 0}};
                h.port = l.local_endpoint().port();
                auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                    static constexpr auto run_child = [](harness& h, native::listener& l, coroutine::scope& children) -> coroutine::task<> {
                        for (;;) {
                            auto [connection, peer] = co_await net::async_accept(l);
                            children.spawn(h.server.serve(std::move(connection)));
                        }
                    };
                    children.spawn(run_child(h, l, children));
                    auto read = co_await h.ask(io, GET,
                                               "/api"
                                               "/v1/"
                                               "conf"
                                               "ig/"
                                               "limi"
                                               "ts");
                    auto at = std::stoull(read.body.substr(read.body.find(R"("revision":)") + 11));
                    a.push_back(co_await h.ask(io, PUT,
                                               "/api/v1/"
                                               "config/"
                                               "limits",
                                               std::format(R"({{"revision":{},"value":{{"max_file_bytes": 100}}}})", at)));
                    a.push_back(co_await h.ask(io, PUT,
                                               "/api/v1/"
                                               "projects"
                                               "/app",
                                               R"({"revision":0})"));
                    a.push_back(co_await h.ask(io, PUT,
                                               "/api/v1/"
                                               "projects"
                                               "/bad%"
                                               "20name",
                                               R"({"revision":0})"));
                    a.push_back(co_await h.ask(io, GET,
                                               "/api"
                                               "/v1/"
                                               "proj"
                                               "ect"
                                               "s"));
                    a.push_back(co_await h.ask(io, GET,
                                               "/api"
                                               "/v1/"
                                               "proj"
                                               "ects"
                                               "/app"
                                               "/eff"
                                               "ecti"
                                               "v"
                                               "e"));
                    const auto endpoint = "/mcp/p/"
                                          "app";
                    const auto listing = co_await h.ask(io, http::method::POST, endpoint, R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
                    auto catalog = json::read<mcp::response>(listing.body).value();
                    auto entries = catalog.result.value->to_object()
                                       ->get("tool"
                                             "s")
                                       ->to_array()
                                       .value();
                    expect(!entries.empty());
                    for (const auto& tool : entries) {
                        auto schema = tool.to_object()->get("inputSchema")->to_object().value();
                        // The plugin names the project and the caller; the service keeps one history.
                        for (auto field : {"project", "worldline", "handle", "parent"})
                            expect(!schema.get("properties")->to_object()->get(field)) << field;
                    }
                    auto bound = co_await h.ask(io, http::method::POST, endpoint, call("configurations", "{}"));
                    expect(bound.status == 200 && bound.body.contains(R"("isError":false)")) << bound.body;
                    auto redirected = co_await h.ask(io, http::method::POST, endpoint, call("configurations", R"({"project":"other"})"));
                    expect(redirected.body.contains(R"("isError":true)")) << redirected.body;
                    co_await exercise_project_mcp(h, io, endpoint);
                    a.push_back(co_await h.ask(io, GET,
                                               "/api"
                                               "/v1/"
                                               "proj"
                                               "ects"
                                               "/nop"
                                               "e"));
                    a.push_back(co_await h.ask(io, DELETE,
                                               "/api/v1/"
                                               "project"
                                               "s"));
                    a.push_back(co_await h.ask(io, GET,
                                               "/not"
                                               "hing"
                                               "/her"
                                               "e"));
                    a.push_back(co_await h.ask(io, PUT,
                                               "/api"
                                               "/v1/"
                                               "conf"
                                               "ig/"
                                               "limi"
                                               "ts",
                                               "{not"
                                               " jso"
                                               "n"));
                    a.push_back(co_await h.ask(io, GET,
                                               "/hea"
                                               "lth"
                                               "z"));
                    a.push_back(co_await h.ask(io, DELETE,
                                               "/api/v1/"
                                               "projects"
                                               "/app"));
                    a.push_back(co_await h.ask(io, GET,
                                               "/api"
                                               "/v1/"
                                               "proj"
                                               "ects"
                                               "/ap"
                                               "p"));
                    a.push_back(co_await h.ask(io, GET, "/"));
                    a.push_back(co_await h.ask(io, GET,
                                               "/met"
                                               "ric"
                                               "s"));
                    a.push_back(co_await h.ask(io, http::method::OPTIONS,
                                               "/api/v1/"
                                               "projects"
                                               "/app",
                                               "",
                                               {{"origi"
                                                 "n",
                                                 "http:/"
                                                 "/ok."
                                                 "exampl"
                                                 "e"},
                                                {"access"
                                                 "-contr"
                                                 "ol-"
                                                 "reques"
                                                 "t-"
                                                 "metho"
                                                 "d",
                                                 "PU"
                                                 "T"}}));
                    a.push_back(co_await h.ask(io, PUT,
                                               "/api/v1/"
                                               "projects"
                                               "/web",
                                               R"({"revision":0})",
                                               {{"origi"
                                                 "n",
                                                 "http:/"
                                                 "/ok."
                                                 "exampl"
                                                 "e"}}));
                    a.push_back(co_await h.ask(io, PUT,
                                               "/api/v1/"
                                               "projects"
                                               "/web",
                                               R"({"revision":0})",
                                               {{"origi"
                                                 "n",
                                                 "http:/"
                                                 "/local"
                                                 "host:"
                                                 "517"
                                                 "3"}}));
                };
                co_await coroutine::with_scope(std::move(run_children));
            };
            return run_operation(h, io, a);
        };
        h.rt.run(std::move(run_core));
        expect((a.size() == 17u) >> fatal);

        expect(a[14].status == 204 && a[14].allow_origin == "http://ok.example");
        expect(a[15].status == 200 && a[15].allow_origin == "http://ok.example") << a[15].body;
        expect(a[16].status == 403) << "an origin not in allowed_origins";
        expect(a[0].status == 200 && a[1].status == 200) << a[0].body << a[1].body;
        expect(a[2].status == 400) << a[2].body;
        expect(a[3].body == R"(["app"])") << a[3].body;
        expect(a[4].status == 200 && a[4].body.contains(R"("max_file_bytes":100)")) << a[4].body;
        expect(a[5].status == 404 && a[6].status == 405 && a[7].status == 404);
        expect(a[8].status == 400);
        expect(a[9].status == 200 && a[9].body.contains(R"("status":"ok")"));
        expect(a[10].status == 200 && a[11].status == 404);
        expect(a[12].status == 404 && a[12].content_type.starts_with("application/json")) << "only the API: the console is a separate app";
        expect(a[13].content_type.starts_with("text/plain") && a[13].body.contains("gateway_up 1\n") &&
               a[13].body.contains("# TYPE gateway_tool_calls_total counter"))
            << a[13].body;
        expect(config::load(h.tmp.dir / "gateway.json").limits.max_file_bytes == std::optional<std::uint64_t>{100}) << "edits are saved";
    };

    "same-name registered workers have distinct metric series"_test = [] {
        harness h;
        enrollment::store registry{h.tmp.dir / "identities", "workspace-a"};
        auto first = registry.add("same machine", "owner");
        auto second = registry.add("same machine", "owner");
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            auto listener = native::listener{io, {net::ip::address_v4::loopback(), 0}};
            std::vector<socket> clients;
            clients.reserve(2);
            auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                for (const auto& credential : {first, second}) {
                    clients.push_back(co_await io::connect(io, {net::ip::address_v4{{127, 0, 0, 1}}, listener.local_endpoint().port()}));
                    auto [peer, endpoint] = co_await net::async_accept(listener);
                    transport::channel<socket> channel{clients.back()};
                    co_await channel.post(jobs::hello{.name = "same machine",
                                                      .auth = credential.secret,
                                                      .platform = local_platform(),
                                                      .protocol = jobs::protocol_version,
                                                      .worker_id = credential.worker_id,
                                                      .workspace_id = credential.workspace_id,
                                                      .heartbeat_seconds = 15});
                    children.spawn(h.router.workers(0).admit(io, std::move(peer), &registry, &h.pool, [] { return true; }));
                    auto admitted = transport::decode<jobs::admission>(co_await channel.recv());
                    expect(admitted.accepted);
                }
                const worlds::actor actor{.issuer = "token", .user = "tester", .caller = "tester", .role = "owner"};
                front::context context{h.hub, h.files, h.router, h.rt, 0, nullptr, &actor, &h.pool, h.services};
                auto metrics = co_await front::route(context, "GET", web::target::parse("/metrics"), "");
                expect(metrics.head.status == 200);
                for (const auto& credential : {first, second})
                    expect(metrics.body.contains(std::format("gateway_worker_inflight{{worker=\"same machine\",worker_id=\"{}\"}} 0\n", credential.worker_id)))
                        << metrics.body;
            };
            co_await coroutine::with_scope(std::move(run_children));
        };
        h.rt.run(std::move(run_core));
    };

    "same-name managed workers report one summed inflight series"_test = [] {
        harness h;
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            auto listener = native::listener{io, {net::ip::address_v4::loopback(), 0}};
            std::vector<socket> clients;
            clients.reserve(2);
            auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                for (std::size_t n = 0; n < 2; ++n) {
                    clients.push_back(co_await io::connect(io, {net::ip::address_v4{{127, 0, 0, 1}}, listener.local_endpoint().port()}));
                    auto [peer, endpoint] = co_await net::async_accept(listener);
                    transport::channel<socket> channel{clients.back()};
                    co_await channel.post(jobs::hello{.name = "builder", .platform = local_platform(), .protocol = jobs::protocol_version});
                    children.spawn(h.router.workers(0).admit(io, std::move(peer)));
                    while (h.router.workers(0).describe(0).size() != n + 1)
                        co_await execution::schedule_after(io, std::chrono::milliseconds{1});
                }
                const worlds::actor actor{.issuer = "token", .user = "tester", .caller = "tester", .role = "owner"};
                front::context context{h.hub, h.files, h.router, h.rt, 0, nullptr, &actor, &h.pool, h.services};
                auto& fleet = h.router.workers(0);
                auto run_operation_2 = [&](auto&) -> coroutine::task<> {
                    auto run_operation = [&](auto&) -> coroutine::task<> {
                        auto metrics = co_await front::route(context, "GET", web::target::parse("/metrics"), "");
                        const std::string series = "gateway_worker_inflight{worker=\"builder\",worker_id=\"\"} 2\n";
                        auto at = metrics.body.find(series);
                        expect(at != std::string::npos) << metrics.body;
                        expect(metrics.body.find("gateway_worker_inflight{worker=\"builder\"", at == std::string::npos ? 0 : at + series.size()) ==
                               std::string::npos);
                        expect(metrics.body.contains("gateway_workers 2\n"));
                    };
                    co_await fleet.with({}, std::move(run_operation));
                };
                co_await fleet.with({}, std::move(run_operation_2));
            };
            co_await coroutine::with_scope(std::move(run_children));
        };
        h.rt.run(std::move(run_core));
    };

    "build plans and status remain available"_test = [] {
        harness h;
        auto run_core = [&](ctx&, std::size_t) -> coroutine::task<> {
            co_await h.hub.edit(0, [](config::store& store) {
                config::settings project;
                project.configurations["Debug"] = fixture::graph(fixture::commands({"python3", "-c", "print('built')"}));
                language::stage analysis{.server = language::with<"clice">{},
                                         .build_configuration = "Analysis",
                                         .inputs = {{"compilation_database", {language::build_input{"db", "db"}}}}};
                builds::configuration analysis_build;
                builds::config<"command"> command;
                command.operations["prepare"] = {.argv = {"python3", "-c",
                                                          "import json; "
                                                          "from pathlib import Path; "
                                                          "p=Path('commands.json'); p.write_text(json.dumps([{'directory':str(Path.cwd()),"
                                                          "'file':'main.c','arguments':['cc','-c','main.c']}]))"},
                                                 .outputs = {{"db", {"compilation_database", "commands.json"}}}};
                analysis_build.builders["main"] = builds::with<"command">{.options = command};
                analysis_build.tasks["db"] = {.builder = "main", .operation = "prepare"};
                analysis_build.operations["prepare"] = {.tasks = {"db"}};
                analysis_build.outputs["db"] = {.task = "db", .output = "db"};
                project.configurations["Analysis"] = fixture::graph(analysis_build, analysis);
                store.put_project("app", project, 0);
            });
            const worlds::actor principal{.issuer = "token", .user = "tester", .caller = "tester", .role = "owner"};
            front::context context{h.hub, h.files, h.router, h.rt, 0, nullptr, &principal, nullptr, h.services};
            const std::string base = "/api/v1/projects/app";
            auto request = [&](std::string method, std::string path, std::string body = "") -> coroutine::task<web::reply> {
                auto target = web::target::parse(path);
                co_return co_await front::route(context, method, target, body);
            };
            auto adapters = co_await request("GET", "/api/v1/build-adapters");
            expect(adapters.head.status == 200 && adapters.body.contains("command"));
            auto build = co_await request("POST", base + "/build-configurations/Debug/plan", R"({"target":"build"})");
            expect(build.head.status == 200 && build.body.contains("built")) << build.body;
            auto missing = co_await request("POST", base + "/build-configurations/Missing/plan", R"({"target":"build"})");
            expect(missing.head.status == 404);
            auto workers = co_await request("GET", "/api/v1/workers");
            expect(workers.head.status == 200 && workers.body == "[]");
            auto health = co_await request("GET", "/healthz");
            expect(health.body.contains(R"("workers":0)"));
            co_await h.files.with_ledger(0, [](usage::ledger& ledger, const config::document& doc) {
                auto id = ledger.admit_build("app", config::resolve(doc, "app").limits);
                ledger.record(id, {.project = "app", .target = "Debug", .worker = "test-worker", .ok = true, .exit_code = 0, .seconds = 2.0, .bytes_sent = 7});
            });
            auto history = co_await request("GET", "/api/v1/builds?project=app&limit=1");
            expect(history.head.status == 200 && history.body.contains("test-worker")) << history.body;
            auto used = co_await request("GET", "/api/v1/usage");
            expect(used.head.status == 200 && used.body.contains(R"("build_seconds_today":2)")) << used.body;
            auto metrics = co_await request("GET", "/metrics");
            expect(metrics.body.contains("gateway_builds_total") && metrics.body.contains("gateway_synced_bytes_total"));
            expect(metrics.body.contains(R"(result="unknown"} 0)") && metrics.body.contains(R"(result="cancelled"} 0)"));
        };
        h.rt.run(std::move(run_core));
    };

    "node source browsing pins files to a durable causal revision"_test = [] {
        harness h;
        std::vector<answer> replies;
        std::filesystem::create_directories(h.tmp.dir / "source/app");
        test::spit(h.tmp.dir / "source/app/captured.txt", "captured file\n");
        std::ofstream{h.tmp.dir / "source/app/captured.bin", std::ios::binary}.write("\0\xff\x01\x80", 4);
        std::ofstream{h.tmp.dir / "source/app/long.txt"} << std::string(1024 * 1024 - 2, 'x') << "😀tail";
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            static constexpr auto run_operation = [](harness& h, ctx& io, std::vector<answer>& replies) -> coroutine::task<> {
                auto listener = native::listener{io, {net::ip::address_v4::loopback(), 0}};
                h.port = listener.local_endpoint().port();
                auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                    static constexpr auto run_child = [](harness& h, native::listener& listener, coroutine::scope& children) -> coroutine::task<> {
                        for (;;) {
                            auto [connection, peer] = co_await net::async_accept(listener);
                            children.spawn(h.server.serve(std::move(connection)));
                        }
                    };
                    children.spawn(run_child(h, listener, children));
                    co_await h.save(io, "/api/v1/projects/app", "{}");
                    std::string base = "/api/v1/projects/app/node";
                    auto empty = co_await h.ask(io, GET, base + "/source");
                    expect(empty.status == 200) << "a project's node starts with an empty main" << empty.body;
                    auto capture_body = json::write(front::api::node_capture{content::hash_of("browser-capture").str(), {}, "Capture project files"});
                    auto captured = co_await h.ask(io, http::method::POST, base + "/capture", capture_body);
                    expect(captured.status == 200) << captured.body;
                    auto replay = co_await h.ask(io, http::method::POST, base + "/capture", capture_body);
                    auto first = json::read<nodes::node_reply>(captured.body), second = json::read<nodes::node_reply>(replay.body);
                    expect(bool(first) && bool(second) >> fatal);
                    expect(first->receipt == second->receipt);
                    expect(second->replayed);
                    auto changed_capture = json::write(front::api::node_capture{content::hash_of("browser-capture").str(), {}, "Changed capture intent"});
                    auto rejected = co_await h.ask(io, http::method::POST, base + "/capture", changed_capture);
                    expect(rejected.status == 409 && rejected.body.contains("identity_conflict")) << rejected.body;
                    auto original = co_await h.ask(io, GET, base + "/source/file?revision=" + first->version + "&path=captured.txt");
                    expect(original.status == 200 && original.body.contains(R"("content":"captured file\n")")) << original.body;
                    auto binary = co_await h.ask(io, GET, base + "/source/file?revision=" + first->version + "&path=captured.bin");
                    auto binary_view = json::read<front::api::node_source_file>(binary.body);
                    expect(binary.status == 200 && bool(binary_view) >> fatal) << binary.body;
                    expect(binary_view->binary && binary_view->content.empty());
                    auto recapture =
                        json::write(front::api::node_capture{content::hash_of("browser-recapture").str(), first->frontier, "Capture project files"});
                    auto occupied = co_await h.ask(io, http::method::POST, base + "/capture", recapture);
                    expect(occupied.status == 409 && occupied.body.contains("source_conflict")) << occupied.body;
                    auto large = co_await h.ask(io, GET, base + "/source/file?revision=" + first->version + "&path=long.txt");
                    auto bounded = json::read<front::api::node_source_file>(large.body);
                    expect(large.status == 200 && bool(bounded) >> fatal) << large.body.substr(0, 300);
                    expect(bounded->truncated && bounded->lines == 1u && bounded->total_lines == 1u && bounded->content.size() == 1024 * 1024 - 2u);

                    replies.push_back(std::move(captured));

                    nodes::node_request request{.action = "apply",
                                                .operation = content::hash_of("browser-seed").str(),
                                                .expected = first->frontier,
                                                .edits = {{.kind = nodes::edit_kind::create, .path = "src/hello.txt", .text = "one\ntwo\nthree\n"}}};
                    auto accepted = co_await h.ask(io, http::method::POST, base, json::write(request));
                    auto parsed = json::read<nodes::node_reply>(accepted.body);
                    expect(bool(parsed) >> fatal) << accepted.body;
                    auto head_reply = co_await h.ask(io, GET, base + "/source");
                    auto head = json::read<front::api::node_source_head>(head_reply.body);
                    expect(head_reply.status == 200 && bool(head) >> fatal);
                    expect(head->revision == parsed->version && head->frontier == parsed->frontier);
                    auto concurrent = request;
                    concurrent.operation = content::hash_of("browser-concurrent-save").str();
                    concurrent.expected = first->frontier;
                    concurrent.edits = {{.kind = nodes::edit_kind::create, .path = "src/other.txt", .text = "other\n"}};
                    auto joined = co_await h.ask(io, http::method::POST, base, json::write(concurrent));
                    auto both = json::read<nodes::node_reply>(joined.body);
                    expect(joined.status == 200 && bool(both) >> fatal) << joined.body;
                    expect(both->frontier.size() == 2u) << "a save from an older state of the worldline joins it";
                    auto outside = request;
                    outside.operation = content::hash_of("browser-outside-save").str();
                    outside.expected = {content::hash_of("unknown-event").str()};
                    auto refused = co_await h.ask(io, http::method::POST, base, json::write(outside));
                    expect(refused.status == 503 && refused.body.contains("missing_objects")) << refused.body;
                    auto revision = both->version;
                    request.operation = content::hash_of("browser-next").str();
                    request.expected = both->frontier;
                    request.edits = {{.kind = nodes::edit_kind::write, .path = "src/hello.txt", .text = "changed\n"}};
                    replies.push_back(co_await h.ask(io, http::method::POST, base, json::write(request)));
                    replies.push_back(co_await h.ask(io, GET, base + "/source?revision=" + revision));
                    replies.push_back(co_await h.ask(io, GET, base + "/source/file?revision=" + revision + "&path=src%2Fhello.txt&offset=2&limit=1"));
                    replies.push_back(co_await h.ask(io, GET, base + "/source/file?path=src%2Fhello.txt"));
                    replies.push_back(co_await h.ask(io, GET, base + "/source/file?revision=" + revision + "&path=missing"));
                };
                co_await coroutine::with_scope(std::move(run_children));
            };
            return run_operation(h, io, replies);
        };
        h.rt.run(std::move(run_core));
        expect((replies.size() == 6u) >> fatal);
        expect(replies[0].status == 200) << replies[0].body;
        expect(replies[1].status == 200) << replies[1].body;
        expect(replies[2].status == 200 && replies[2].body.contains("src/hello.txt")) << replies[2].body;
        expect(replies[3].status == 200 && replies[3].body.contains(R"("content":"two\n")") && replies[3].body.contains(R"("total_lines":3)"))
            << replies[3].body;
        expect(replies[4].status == 400);
        expect(replies[5].status == 404);
        expect(std::filesystem::exists(h.tmp.dir / "source/.nodes/app"));
        expect(!std::filesystem::exists(h.tmp.dir / "storage/.nodes"));
        expect(!std::filesystem::exists(h.tmp.dir / "storage/app"));
    };

    "saves name the revision they read"_test = [] {
        harness h;
        std::vector<answer> a;
        std::uint64_t first = 0;
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            static constexpr auto run_operation = [](harness& h, ctx& io, std::vector<answer>& a, std::uint64_t& first) -> coroutine::task<> {
                auto l = native::listener{io, {net::ip::address_v4::loopback(), 0}};
                h.port = l.local_endpoint().port();
                auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                    static constexpr auto run_child = [](harness& h, native::listener& l, coroutine::scope& children) -> coroutine::task<> {
                        for (;;) {
                            auto [connection, peer] = co_await net::async_accept(l);
                            children.spawn(h.server.serve(std::move(connection)));
                        }
                    };
                    children.spawn(run_child(h, l, children));
                    auto read = co_await h.ask(io, GET, "/api/v1/config/limits");
                    first = std::stoull(read.body.substr(read.body.find(R"("revision":)") + 11));
                    a.push_back(std::move(read));
                    a.push_back(co_await h.ask(io, PUT, "/api/v1/config/limits", "{}"));
                    a.push_back(co_await h.ask(io, PUT, "/api/v1/config/limits", std::format(R"({{"revision":{},"value":{{"max_file_bytes": 100}}}})", first)));
                    a.push_back(
                        co_await h.ask(io, PUT, "/api/v1/config/limits", std::format(R"({{"revision":{},"value":{{"search_max_matches": 9}}}})", first)));
                    a.push_back(
                        co_await h.ask(io, PUT, "/api/v1/config/limits", std::format(R"({{"revision":{},"value":{{"search_max_matches": 9}}}})", first + 1)));
                    a.push_back(co_await h.ask(io, GET, "/api/v1/config/limits"));
                };
                co_await coroutine::with_scope(std::move(run_children));
            };
            return run_operation(h, io, a, first);
        };
        h.rt.run(std::move(run_core));
        expect((a.size() == 6u) >> fatal);
        expect(a[0].status == 200) << "read the section before saving it";
        expect(a[1].status == 400 && a[1].body.contains(R"("code":"missing_revision")")) << "a save with no revision is refused: " << a[1].body;
        expect(a[2].status == 200);
        expect(a[3].status == 409 && a[3].body.contains(R"("code":"revision_conflict")") && a[3].body.contains(std::format(R"("revision":{})", first + 1)) &&
               a[3].body.contains(R"("max_file_bytes":100)"))
            << a[3].body;
        expect(a[4].status == 200 && a[4].body.contains(R"("search_max_matches":9)"));
        expect(a[5].status == 200 && a[5].body.contains(R"("search_max_matches":9)"));
    };

    "the MCP endpoint, over HTTP"_test = [] {
        harness h;
        std::vector<answer> a;
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            static constexpr auto run_operation = [](harness& h, ctx& io, std::vector<answer>& a) -> coroutine::task<> {
                auto l = native::listener{io, {net::ip::address_v4::loopback(), 0}};
                h.port = l.local_endpoint().port();
                auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
                    static constexpr auto run_child = [](harness& h, native::listener& l, coroutine::scope& children) -> coroutine::task<> {
                        for (;;) {
                            auto [connection, peer] = co_await net::async_accept(l);
                            children.spawn(h.server.serve(std::move(connection)));
                        }
                    };
                    children.spawn(run_child(h, l, children));
                    co_await h.save(io, "/api/v1/config/limits", R"({"max_file_bytes": 100})");
                    co_await h.save(io, "/api/v1/projects/app", "{}");
                    a.push_back(co_await h.mcp(io, R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})"));
                    a.push_back(co_await h.ask(io, GET, "/mcp"));
                    a.push_back(co_await h.mcp(io, "{not json"));
                    a.push_back(co_await h.mcp(io, R"({"jsonrpc":"2.0","id":1,"method":"ping"})", {{"mcp-protocol-version", "1999-01-01"}}));
                    a.push_back(co_await h.mcp(io, R"({"jsonrpc":"2.0","id":1,"method":"ping"})", {{"origin", "http://evil.example"}}));
                    a.push_back(co_await h.mcp(io, R"({"jsonrpc":"2.0","id":1,"method":"ping"})", {{"origin", "http://ok.example"}}));
                    a.push_back(co_await h.mcp(io, std::string(5000, ' ')));
                    a.push_back(co_await h.mcp(io, call("configurations", R"({"project":"app"})", R"({"progressToken":"p1"})"),
                                               {{"accept", "application/json, text/event-stream"}}));
                    const auto endpoint = "/api/v1/projects/app/source";
                    const auto inspected = co_await h.ask(io, http::method::POST, endpoint, R"({"project":"app","action":"inspect"})");
                    const auto initial = json::read<tools::source_operations::output>(inspected.body).value().version.value();
                    const auto apply = std::format(
                        R"({{"project":"app","action":"apply","observed":"{}","operation_id":"op-a","changes":[{{"kind":"create","path":"a.txt","text":"hi\n"}}]}})",
                        initial);
                    a.push_back(co_await h.ask(io, http::method::POST, endpoint, apply));
                    a.push_back(co_await h.ask(io, http::method::POST, endpoint, R"({"project":"app","action":"receipt","operation_id":"op-a"})"));
                    a.push_back(co_await h.ask(io, http::method::POST, endpoint, apply));
                    a.push_back(co_await h.ask(io, http::method::POST, endpoint, R"({"project":"app","action":"fork","operation_id":"op-fork"})"));
                    a.push_back(co_await h.ask(io, http::method::POST, endpoint, R"({"project":"app","action":"history"})"));
                    a.push_back(co_await h.ask(io, http::method::POST, endpoint, R"({"project":"app","action":"read","path":"a.txt"})"));
                    a.push_back(co_await h.ask(io, GET, "/api/v1/usage"));
                    a.push_back(co_await h.ask(io, GET, "/metrics"));
                    for (int i = 0; i < 2; ++i)
                        a.push_back(co_await h.mcp(io, R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26"}})"));
                    // A client that ends its session releases what its default handle holds, without waiting for the handle to go idle.
                    const std::vector<http::header> first{{"mcp-session-id", a[16].session}}, second{{"mcp-session-id", a[17].session}};
                    const auto change = call("edit", R"({"project":"app","path":"b.txt","old_string":"one","new_string":"two"})");
                    a.push_back(co_await h.mcp(io, call("write", R"({"project":"app","path":"b.txt","content":"one\n"})"), first));
                    a.push_back(co_await h.mcp(io, call("read", R"({"project":"app","path":"b.txt"})"), second));
                    a.push_back(co_await h.mcp(io, change, second));
                    a.push_back(co_await h.ask(io, DELETE, "/mcp", {}, first));
                    a.push_back(co_await h.ask(io, DELETE, "/mcp"));
                    a.push_back(co_await h.mcp(io, change, second));
                };
                co_await coroutine::with_scope(std::move(run_children));
            };
            return run_operation(h, io, a);
        };
        h.rt.run(std::move(run_core));
        expect((a.size() == 24u) >> fatal);
        expect(!tool_result(a[18].body).isError) << a[18].body;
        expect(tool_result(a[20].body).isError && a[20].body.contains("scope_conflict")) << a[20].body;
        expect(a[21].status == 204) << a[21].body;
        expect(a[22].status == 400) << a[22].body;
        expect(!tool_result(a[23].body).isError) << a[23].body;
        // Each initialized client is its own connection and gets its own default handle.
        expect(a[16].session.size() == 32u && a[17].session.size() == 32u && a[16].session != a[17].session);
        expect(a[0].session.empty());
        expect(a[0].status == 200 && !a[0].body.contains("outputSchema"));
        expect(!a[0].body.contains(R"("name":"task")"));
        for (auto name : {"read", "grep", "edit", "write",   "move", "remove",         "run",       "wait_for", "query",  "cancel",
                          "diff", "undo", "redo", "history", "fork", "configurations", "configure", "symbol",   "usages", "impact"})
            expect(a[0].body.contains(std::format(R"("name":"{}")", name)));
        // Surface tools that are not connected yet, and the interim tools, stay out of the list.
        for (auto name : {"symbol_inspect", "symbol_relations", "symbol_check", "project_info", "contributions", "source_diff"})
            expect(!a[0].body.contains(std::format(R"("name":"{}")", name))) << name;
        const auto catalog = json::read<json::value>(a[0].body)->to_object()->get("result")->to_object()->get("tools")->to_array().value();
        expect(catalog.size() == 20u);
        std::println("tools/list bytes: {}", a[0].body.size());
        for (auto name : {"source_read", "source_search", "source_edit"})
            expect(!a[0].body.contains(std::format(R"("name":"{}")", name)));
        std::map<std::string, json::object, std::less<>> annotations;
        for (const auto& item : catalog) {
            const auto tool = item.to_object().value();
            if (const auto hints = tool.get("annotations"))
                annotations.emplace(tool.get("name")->to_string().value(), hints->to_object().value());
        }
        for (const auto name : {"read", "grep", "query", "wait_for"}) {
            const auto& hints = annotations.at(name);
            expect(hints.get("readOnlyHint") == json::value{true}) << name;
            expect(hints.get("destructiveHint") == json::value{false}) << name;
            expect(hints.get("idempotentHint") == json::value{true}) << name;
        }
        for (const auto name : {"edit", "write", "move", "remove"}) {
            const auto& hints = annotations.at(name);
            expect(hints.get("readOnlyHint") == json::value{false}) << name;
            expect(hints.get("destructiveHint") == json::value{true}) << name;
        }
        // run executes project code: it changes nothing in the source, but its commands may reach anywhere.
        expect(annotations.at("run").get("openWorldHint") == json::value{true});
        expect(annotations.at("run").get("idempotentHint") == json::value{false});
        expect(a[1].status == 405);
        expect(a[2].status == 400 && a[2].body.contains("-32700"));
        expect(a[3].status == 400);
        expect(a[4].status == 403);
        expect(a[5].status == 200 && a[5].allow_origin == "http://ok.example");
        expect(a[6].status == 413);
        expect(a[7].content_type == "text/event-stream" && a[7].body.starts_with("event: message\ndata: {"));
        for (std::size_t i = 8; i < 18; ++i)
            expect(a[i].status == (i == 11 ? 400 : 200)) << a[i].body;
        expect(a[8].body.contains(R"("replayed":false)"));
        expect(a[9].body.contains(content::hash_of("hi\n")));
        expect(a[10].body.contains(R"("replayed":true)"));
        const auto history = json::read<tools::source_operations::output>(a[12].body).value();
        expect(history.entries && !history.entries->empty() && !a[12].body.contains(R"("actor":)"));
        auto file = json::read<tools::source_operations::output>(a[13].body).value();
        expect(file.text == "hi\n" && !file.data_base64);
        expect(a[15].body.contains("gateway_tool_calls_total"));
    };
};
} // namespace

auto main(int argc, const char** argv) -> int {
    boost::ut::suite<"front">{front_suite};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
