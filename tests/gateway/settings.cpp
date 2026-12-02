import std;
import boost.ut;
import coroutine;
import native;
import http;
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
import keyring;
import usage;
import support;

namespace {
using namespace boost::ut;
using ctx = io::scheduler_of_t<native::context>;
using socket = native::socket;

struct answer {
    http::status status = 0;
    std::string body;
    std::string content_type;
    std::string allow_origin;
};

// NOLINTBEGIN(readability-identifier-naming): RFC 9110 method names
constexpr auto PUT = http::method::PUT;
constexpr auto GET = http::method::GET;
constexpr auto DELETE = http::method::DELETE_;
// NOLINTEND(readability-identifier-naming)

struct harness {
    test::scratch tmp{"settings"};
    cores::io_context<native::context> rt{1};
    routing::router router{rt};
    execution::thread_pool pool{2};
    front::config_hub hub{rt,
                          config::store{config::parse(std::format(R"({{
      "server": {{ "allowed_origins": ["http://ok.example"], "max_request_bytes": 1048576, "storage": "{}",
                   "auth": {{ "tokens": [{{ "name": "tester", "hash": "{}" }}, {{ "name": "owner", "hash": "{}" }}, {{ "name": "member", "hash": "{}", "role": "member" }}] }} }}
    }})",
                                                                  (tmp.dir / "storage").generic_string(), keyring::hash("sk_test"), keyring::hash("sk_owner"),
                                                                  keyring::hash("sk_member"))),
                                        tmp.dir / "gateway.json"},
                          pool};
    test::source_service source{tmp.dir / "source"};
    storage::registry files{rt, tmp.dir / "storage", hub, pool, source.endpoint()};
    tools::services services{hub.slot(0), router, files, 0};
    tools::backlog queue{rt, services};
    front::server server{front::context{hub, files, router, rt, 0, nullptr, nullptr, nullptr, services}};
    harness() {
        services.queue = queue;
        services.edit_settings = [this](auto edit) { return hub.edit(0, std::move(edit)); };
    }
    std::uint16_t port = 0;

    auto ask(ctx& io, http::method method, std::string target, std::string body = {}, std::vector<http::header> fields = {}, bool authenticated = true)
        -> coroutine::task<answer> {
        auto s = co_await io::connect(io, {net::ip::address_v4{{127, 0, 0, 1}}, port});
        test::http_stream transport{s};
        if (authenticated)
            fields.push_back({"authorization", "Bearer sk_test"});
        http::request req{.method = method, .target = std::move(target), .scheme = "http", .authority = "localhost", .fields = std::move(fields)};
        http::v1::client client{transport};
        auto got = co_await http::coroutine::fetch(client, std::move(req), std::string_view{body});
        s.close();
        co_return answer{got.head.status, std::string{got.text()}, std::string{http::find_header(got.head.fields, "content-type").value_or("")},
                         std::string{http::find_header(got.head.fields, "access-control-allow-origin").value_or("")}};
    }

    auto save(ctx& io, std::string path, std::string_view value, std::vector<http::header> fields = {}) -> coroutine::task<answer> {
        auto current = co_await ask(io, GET, std::string{path}, {}, std::move(fields));
        auto at = current.status == 200 ? current.body.find(R"("revision":)") : std::string::npos;
        if (at == std::string::npos) {
            auto ws = std::string{path}.substr(0, std::string{path}.find("/projects/"));
            current = co_await ask(io, GET, ws);
            at = current.body.find(R"("revision":)");
        }
        auto revision = at == std::string::npos ? std::uint64_t{0} : std::stoull(current.body.substr(at + 11));
        co_return co_await ask(io, PUT, std::move(path), std::format(R"({{"revision":{},"value":{}}})", revision, value));
    }
};

struct rpc_result {
    json::value result;
};

auto result(const answer& response) -> mcp::tool_result {
    auto rpc = json::read<rpc_result>(response.body).value();
    return json::from_value<mcp::tool_result>(rpc.result).value();
}
auto invoke(harness& h, ctx& io, std::string project, std::string name, json::value args = json::object{}) -> coroutine::task<mcp::tool_result> {
    auto rpc = json::write(mcp::request{
        .jsonrpc = "2.0", .method = "tools/call", .id = 1, .params = json::to_value(mcp::call_params{.name = std::move(name), .arguments = std::move(args)})});
    co_return result(co_await h.ask(io, http::method::POST, "/mcp/p/" + project, std::move(rpc), {{"content-type", "application/json"}}));
}
auto text(const mcp::tool_result& r) -> std::string { return r.content.empty() ? std::string{} : r.content.front().text; }
auto value(std::string_view json) -> json::value { return json::read<json::value>(json).value(); }
auto define(std::string configuration, std::string target, std::optional<std::string_view> definition = std::nullopt) -> json::value {
    json::object args{{"configuration", std::move(configuration)}, {"target", std::move(target)}};
    if (definition)
        args.emplace_back("value", value(*definition));
    return args;
}

// An agent defines a buildable CMake configuration in an empty project from what each answer tells it, without reading a schema.
auto exercise(harness& h, ctx& io) -> coroutine::task<> {
    auto created = co_await h.save(io, "/api/v1/projects/app", "{}");
    expect(created.status == 200) << created.body;
    auto listed = co_await invoke(h, io, "app", "configurations");
    expect(!listed.isError && text(listed).contains("No build configurations")) << text(listed);

    auto builder = co_await invoke(h, io, "app", "configure", define("debug", "main", R"({"adapter":"cmake","options":{"build_dir":"build/debug"}})"));
    expect(!builder.isError) << text(builder);
    expect(text(builder).contains("Defined builder main in debug, a new configuration")) << text(builder);
    expect(text(builder).contains("operation configure") && text(builder).contains("operation build")) << text(builder);
    expect(text(builder).contains("options:")) << text(builder);

    auto configure = co_await invoke(h, io, "app", "configure", define("debug", "configure", R"({"builder":"main","operation":"configure"})"));
    expect(!configure.isError && text(configure).contains("Defined task configure in debug (settings")) << text(configure);
    auto build = co_await invoke(h, io, "app", "configure", define("debug", "build", R"({"builder":"main","operation":"build","after":["configure"]})"));
    expect(!build.isError && text(build).contains("outputs:")) << text(build);
    auto operation = co_await invoke(h, io, "app", "configure", define("debug", "prepare", R"({"tasks":["configure","build"]})"));
    expect(!operation.isError && text(operation).contains("Defined operation prepare")) << text(operation);
    // A definition sent as a JSON string is read as the object it spells.
    auto run = co_await invoke(h, io, "app", "configure",
                               json::object{{"configuration", "debug"}, {"target", "tests"}, {"value", std::string{R"({"target":"build"})"}}});
    auto spelled = co_await invoke(h, io, "app", "configure", json::object{{"configuration", "debug"}, {"target", "other"}, {"value", "build"}});
    expect(spelled.isError && text(spelled).contains("value must be a JSON object, not a string")) << text(spelled);
    expect(!run.isError && text(run).contains("Defined run configuration tests")) << text(run);

    auto graph = co_await invoke(h, io, "app", "configurations", json::object{{"configuration", "debug"}});
    expect(!graph.isError) << text(graph);
    expect(text(graph).contains("builder main: cmake") && text(graph).contains("task build: main.build; after configure")) << text(graph);
    expect(text(graph).contains("operation prepare: configure, build") && text(graph).contains("run tests: build")) << text(graph);
    auto described = co_await invoke(h, io, "app", "configurations", json::object{{"target", "build"}});
    expect(!described.isError && text(described).starts_with("task build in debug")) << text(described);
    // What a task runs is shown with it, so its meaning needs no second call.
    expect(text(graph).contains("\n  runs ") && text(graph).contains("--build")) << text(graph);
    expect(text(described).contains("runs configure: ") && text(described).contains("runs build: ")) << text(described);
    auto summary = co_await invoke(h, io, "app", "configurations");
    expect(text(summary).contains("debug: operations prepare; tasks build, configure; runs tests")) << text(summary);

    auto saved = co_await h.ask(io, GET, "/api/v1/projects/app");
    expect(saved.body.contains(R"("build_dir":"build/debug")") && saved.body.contains(R"("prepare")")) << saved.body;
    auto effective = co_await h.ask(io, GET, "/api/v1/projects/app/effective");
    expect(effective.status == 200 && effective.body.contains(R"("prepare")")) << effective.body;

    auto unknown_field = co_await invoke(h, io, "app", "configure", define("debug", "link", R"({"builder":"main","operation":"build","bogus":1})"));
    expect(unknown_field.isError && text(unknown_field).starts_with("error invalid:") && text(unknown_field).contains("Accepted fields") &&
           text(unknown_field).contains("after"))
        << text(unknown_field);
    auto unknown_adapter = co_await invoke(h, io, "app", "configure", define("debug", "other", R"({"adapter":"nope"})"));
    expect(unknown_adapter.isError && text(unknown_adapter).contains("Adapters:") && text(unknown_adapter).contains("cmake")) << text(unknown_adapter);
    auto shapeless = co_await invoke(h, io, "app", "configure", define("debug", "other", R"({"name":"x"})"));
    expect(shapeless.isError && text(shapeless).starts_with("error invalid:")) << text(shapeless);
    auto cycle = co_await invoke(h, io, "app", "configure", define("debug", "configure", R"({"builder":"main","operation":"configure","after":["build"]})"));
    expect(cycle.isError && text(cycle).starts_with("error cycle:")) << text(cycle);
    auto unknown = co_await invoke(h, io, "app", "configurations", json::object{{"configuration", "debug"}, {"target", "missing"}});
    expect(unknown.isError && text(unknown).starts_with("error unknown_target:") && text(unknown).contains("prepare")) << text(unknown);
    auto absent = co_await invoke(h, io, "app", "configure", define("debug", "missing"));
    expect(absent.isError && text(absent).starts_with("error unknown_target:")) << text(absent);

    auto deleted = co_await invoke(h, io, "app", "configure", define("debug", "prepare"));
    expect(!deleted.isError && text(deleted).starts_with("Deleted operation prepare in debug")) << text(deleted);
    saved = co_await h.ask(io, GET, "/api/v1/projects/app");
    expect(!saved.body.contains(R"("prepare")")) << saved.body;

    // A configuration a preset defines is written out in full the first time it is changed, keeping the default it gave.
    created = co_await h.save(io, "/api/v1/projects/lib", R"({"presets":{"debug":{"recipe":"cpp-cmake"}}})");
    expect(created.status == 200) << created.body;
    auto preset = co_await invoke(h, io, "lib", "configure", define("debug", "unit", R"({"target":"test","parameters":{"filter":"unit"}})"));
    expect(!preset.isError && !text(preset).contains("a new configuration")) << text(preset);
    saved = co_await h.ask(io, GET, "/api/v1/projects/lib");
    expect(!saved.body.contains(R"("presets")") && saved.body.contains(R"("default_configurations":["debug"])") && saved.body.contains(R"("unit")"))
        << saved.body;
}
const auto cases = [] {
    "project preset overlays named build fields and replaces arrays before appending CMake arguments"_test = [] {
        auto document = config::parse(R"({"projects":{"app":{
            "presets":{"debug":{"recipe":"cpp-cmake","source_dir":"app","extra_cmake_args":["-DAPP_EXTRA=ON"],"targets":["old"],
            "overrides":{"builders":{
            "main":{"options":{"configure_options":["-DAPP_MODE=dev"],"targets":["app"]}},
            "commands":{"adapter":"command","options":{"operations":{"prepare":{"argv":["cmake","-E","true"],"working_dir":"app"}}}},
            "clice-server":{"limits":{"timeout_s":45}}},
            "tasks":{"prepare":{"builder":"commands","operation":"prepare"},"configure":{"after":["prepare"]}}}}},
            "env":{"COMMON":"project"}}}})");
        auto& choice = document.projects.at("app").presets->at("debug");
        auto effective = config::resolve(document, "app");
        const auto& build = effective.config("debug").build;
        const auto& cmake = fixture::options<"cmake">(build.builders.at("main"));
        expect(cmake.source_dir == "app");
        expect(cmake.targets == std::vector<std::string>{"app"});
        expect(cmake.configure_options == std::vector<std::string>{"-DAPP_MODE=dev", "-DAPP_EXTRA=ON"});
        expect(builds::prepare(build, {.target = "build"}).steps.size() == 3u);
        expect(effective.analysis.at("debug").stages.at("clice").execution.limits.timeout_s == 45u);
        expect(effective.default_configurations == std::vector<std::string>{"debug"});
        expect(effective.config("debug").env.at("COMMON") == "project");
        for (const std::string_view name : {"build", "configure", "test"}) {
            auto named = config::parse(R"({"projects":{"app":{"presets":{")" + std::string{name} + R"(":{"recipe":"cpp-cmake"}}}}})");
            expect(nothrow([&] { config::resolve(named, "app"); })) << "a configuration may share a name with one of its build tasks";
        }
        choice.export_compile_commands = false;
        expect(throws<std::invalid_argument>([&] { config::resolve(document, "app"); }));

        choice.compilation_database = "compile_commands.json";
        choice.compilation_database_root = "/checkout";
        auto reused = config::resolve(document, "app");
        auto selected = language::prepare(reused.analysis.at("debug").stages.at("clice"), {{"debug", reused.config("debug").build}});
        expect(selected.build.steps.empty());
        expect(language::pinned_clice_database(selected.server.initialization)->path == "compile_commands.json");
    };

    "configure defines a CMake build graph step by step and configurations reads it back"_test = [] {
        harness h;
        auto run_core = [&](ctx& io, std::size_t) -> coroutine::task<> {
            static constexpr auto run_operation = [](harness& h, ctx& io) -> coroutine::task<> {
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
                    co_await exercise(h, io);
                };
                co_await coroutine::with_scope(std::move(run_children));
            };
            return run_operation(h, io);
        };
        h.rt.run(std::move(run_core));
    };
};
} // namespace

auto main(int argc, const char** argv) -> int {
    boost::ut::suite<"settings">{cases};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
