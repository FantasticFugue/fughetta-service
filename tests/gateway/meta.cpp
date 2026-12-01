import std;
import boost.ut;
import coroutine;
import native;
import meta;
import protocol;
import mcp;
import http;
import configuration;
import registry;
import support;
import tools;
import settings;
import fleet;
import world;
import json;

namespace {
using namespace boost::ut;
using ctx = io::scheduler_of_t<native::context>;

// The notifications an event stream holds and nobody has read, in order.
auto notifications(web::event_stream& stream) -> std::vector<mcp::notification> {
    std::vector<mcp::notification> out;
    auto text = stream.take();
    constexpr std::string_view lead = "event: message\ndata: ";
    for (std::size_t at = 0; (at = text.find(lead, at)) != std::string::npos;) {
        at += lead.size();
        auto end = text.find("\n\n", at);
        out.push_back(json::read<mcp::notification>(text.substr(at, end - at)).value());
        at = end;
    }
    return out;
}

static_assert(meta::fnv1a("") == 0x811c9dc5u);
static_assert(meta::fnv1a("a") == 0xe40c292cu);
static_assert(meta::fixed_string{"abc"}.view() == "abc");
static_assert(meta::unique<int, long, char>);
static_assert(!meta::unique<int, long, int>);
static_assert(meta::distinct(std::array{1, 2, 3}));
static_assert(!meta::distinct(std::array{1, 2, 1}));

template <class T> struct is_long : std::bool_constant<std::same_as<T, long>> {};
static_assert(std::same_as<meta::find_t<is_long, meta::list<int, long, char>>, long>);
static_assert(std::same_as<meta::find_t<is_long, meta::list<int, char>>, void>);

static_assert(jobs::request<jobs::node_call> && !jobs::request<jobs::hello>);
static_assert(jobs::one_way<jobs::progress>);

struct echo : tools::tool<"echo", "Say it back."> {
    struct input {
        std::string text;
    };
    struct output {
        std::string said;
    };
    static auto run(tools::services&, mcp::call_context, input in, mcp::notifier&, const worlds::actor&) -> coroutine::task<output> {
        co_return output{in.text};
    }
};

struct shout : tools::tool<"shout", "Say it back, louder."> {
    using input = echo::input;
    using output = echo::output;
    static auto run(tools::services&, mcp::call_context, input in, mcp::notifier&, const worlds::actor&) -> coroutine::task<output> {
        std::ranges::transform(in.text, in.text.begin(), [](unsigned char c) { return std::toupper(c); });
        co_return output{in.text};
    }
};

struct tick : tools::tool<"tick", "Count to two."> {
    struct input {
        std::optional<bool> fail;
    };
    struct output {
        int count = 0;
        bool failed_ = false;
        std::optional<double> client_sync_seconds;
        std::string agent;
        auto failed() const -> bool { return failed_; }
    };
    static auto run(tools::services&, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor&) -> coroutine::task<output> {
        for (std::int64_t i = 1; i <= 2; ++i)
            note({.method = "notifications/progress", .params = json::object({{"progress", i}, {"total", std::int64_t{2}}})});
        co_return output{2, in.fail.value_or(false), context.client_sync_seconds, context.agent};
    }
};

using box = tools::toolbox<echo, shout, tick>;
static_assert(tools::valid_name("build") && !tools::valid_name("has space") && !tools::valid_name(""));

struct gateway_parts {
    cores::io_context<native::context> rt{1};
    routing::router router{rt};
    config::slots config{1, std::make_shared<const config::document>()};
    execution::thread_pool pool{1};
    test::scratch tmp{"meta"};
    test::source_service source{tmp.dir / "source"};
    storage::registry files{rt, tmp.dir / "state", config, pool, source.endpoint()};
    tools::services services{config.slot(0), router, files, 0};
};

auto request(std::string_view json) -> mcp::request { return json::read<mcp::request>(json).value(); }

static constexpr auto meta_suite = [] {
    "all advertised tool schema definitions have readable references"_test = [] {
        gateway_parts g;
        const auto valid = [](std::string_view name) {
            return !name.empty() && std::ranges::all_of(name, [](char c) {
                return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
            });
        };
        const auto check = [&](const mcp::tool& tool) {
            const auto& schema = std::get<json::object>(tool.inputSchema.get());
            const auto found = schema.find("$defs");
            const auto defs = found == schema.end() ? json::object{} : std::get<json::object>(found->second.get());
            for (const auto& [name, definition] : defs)
                expect(valid(name)) << tool.name << name;
            // Strict: an unknown argument is refused.
            const auto strict = schema.find("additionalProperties");
            expect(strict != schema.end() && strict->second == json::value{false}) << tool.name;
            const auto visit = [&](this auto&& self, const json::value& value) -> void {
                if (const auto* fields = std::get_if<json::object>(&value.get())) {
                    for (const auto& [key, child] : *fields) {
                        if (key == "$ref") {
                            constexpr std::string_view prefix = "#/$defs/";
                            const auto& ref = std::get<std::string>(child.get());
                            expect(ref.starts_with(prefix) && valid(std::string_view{ref}.substr(prefix.size())) &&
                                   defs.find(std::string_view{ref}.substr(prefix.size())) != defs.end())
                                << tool.name << ref;
                        } else
                            self(child);
                    }
                } else if (const auto* items = std::get_if<json::array>(&value.get()))
                    for (const auto& item : *items)
                        self(item);
            };
            visit(tool.inputSchema);
        };
        const tools::standard::bound standard{g.services};
        for (const auto& tool : standard.declared())
            check(tool);
        for (const auto& tool : settings::catalog())
            check(tool);
    };
    "the twenty surface tools are declared with their specified arguments"_test = [] {
        gateway_parts g;
        tools::standard::bound standard{g.services};
        const auto& catalog = standard.declared();
        struct specified {
            std::string_view name;
            std::vector<std::string_view> required, optional;
        };
        const std::array<specified, 20> surface{{
            {"read", {"path"}, {}},
            {"grep", {"pattern"}, {"path"}},
            {"edit", {"path", "old_string", "new_string"}, {"replace_all"}},
            {"write", {"path", "content"}, {}},
            {"move", {"path", "to"}, {}},
            {"remove", {"path"}, {}},
            {"run", {"target"}, {"configuration", "targets", "filter", "labels", "args", "env"}},
            {"wait_for", {}, {"job", "path"}},
            {"query", {}, {"job", "path", "output"}},
            {"cancel", {"job"}, {}},
            {"configurations", {}, {"configuration", "target"}},
            {"symbol", {"path"}, {}},
            {"usages", {"path"}, {"kind", "direction", "depth"}},
            {"impact", {}, {"path"}},
            {"diff", {"select"}, {"path"}},
            {"undo", {"select"}, {"in"}},
            {"redo", {"select"}, {"in"}},
            {"history", {}, {"select", "path"}},
            {"fork", {"in"}, {"select"}},
            {"configure", {"configuration", "target"}, {"value"}},
        }};
        expect(fatal(catalog.size() >= surface.size()));
        for (std::size_t i = 0; i < surface.size(); ++i) {
            const auto& [name, required, optional] = surface[i];
            const auto& tool = catalog[i];
            expect(tool.name == name) << i << tool.name;
            const auto schema = tool.inputSchema.to_object().value();
            // Flat and strict: no shared definitions, no unknown arguments, no argument the plugin supplies.
            expect(!schema.get("$defs")) << name;
            expect(schema.get("additionalProperties") == json::value{false}) << name << json::write(tool.inputSchema);
            const auto properties = schema.get("properties")->to_object().value();
            std::set<std::string> listed;
            for (const auto& [key, value] : properties)
                listed.insert(std::string{key});
            std::set<std::string> wanted{required.begin(), required.end()};
            wanted.insert(optional.begin(), optional.end());
            expect(listed == wanted) << name;
            // Flat: every argument is a scalar, a list of scalars or a string map; configure's value is the one nested argument.
            for (const auto& [key, value] : properties) {
                const auto spec = value.to_object().value();
                const auto items = spec.get("items");
                const bool nested =
                    spec.get("$ref") || spec.get("properties") || (items && (items->to_object()->get("properties") || items->to_object()->get("$ref")));
                expect(!nested || (name == "configure" && key == "value")) << name << '.' << key;
            }
            std::set<std::string> demanded;
            if (const auto list = schema.get("required"))
                for (const auto& item : list->to_array().value())
                    demanded.insert(item.to_string().value());
            expect(demanded == std::set<std::string>{required.begin(), required.end()}) << name;
        }
        for (const auto& tool : catalog) {
            const auto properties = tool.inputSchema.to_object()->get("properties")->to_object().value();
            for (const auto* supplied : {"worldline", "handle", "parent", "project", "operation_id"})
                expect(!properties.get(supplied)) << tool.name << supplied;
        }
    };
    "surface tools not yet connected name their interim tool, and main-agent tools refuse sub-agents"_test = [] {
        gateway_parts g;
        tools::standard::bound standard{g.services};
        native::context context;
        mcp::notifier drop;
        const worlds::actor someone{.issuer = "token", .user = "tester", .caller = "test-suite", .role = "owner"};
        const auto pending = *cores::run(context, standard.call("configurations", json::object{}, drop, someone));
        expect(pending.error && pending.text.starts_with("error not_implemented:") && pending.text.contains("project_info")) << pending.text;
        // Only tools that answer are listed, so a client pays no context for the others.
        const auto& listed = standard.list();
        expect(std::ranges::none_of(listed, [](const mcp::tool& tool) { return tool.name == "configurations"; }));
        expect(std::ranges::any_of(listed, [](const mcp::tool& tool) { return tool.name == "read"; }));
        // A misspelled argument is refused instead of writing an empty file.
        const auto misspelled = *cores::run(context, standard.call("write", json::object{{"path", "notes.txt"}, {"new_text", "kept"}}, drop, someone));
        expect(misspelled.error && misspelled.text.contains("new_text")) << misspelled.text;
        for (const auto* name : {"history", "fork", "configure"}) {
            const auto refused = *cores::run(context, standard.call(name, json::object{}, drop, someone, {.agent = "worker", .parent = "lead"}));
            expect(refused.error && refused.text.starts_with("error main_agent_only:")) << name << refused.text;
        }
    };
    "an MCP server lists and calls the toolbox's tools"_test = [] {
        gateway_parts g;
        mcp::server<box::bound> server{"test", "0", box::bound{g.services}};
        auto& listed = server.tools.list();
        expect((listed.size() == 3u) >> fatal);
        expect(listed[0].name == "echo" && listed[1].name == "shout");
        expect(listed[1].description == "Say it back, louder.");

        native::context context;
        auto io = context.get_scheduler();
        mcp::notifier drop;
        const worlds::actor someone{.issuer = "token", .user = "tester", .caller = "test-suite", .role = "owner"};
        auto said = *cores::run(context, server.tools.call("shout", json::object({{"text", std::string{"hey"}}}), drop, someone));
        expect(said.text == R"({"said":"HEY"})" && !said.error);
        auto unknown = *cores::run(context, server.tools.call("whisper", json::object{}, drop, someone));
        expect(unknown.error && unknown.text.starts_with("error not_found: Unknown tool whisper"));
        auto bad = *cores::run(context, server.tools.call("echo", json::object{}, drop, someone));
        expect(bad.error && bad.text.starts_with("error invalid_argument: ") && bad.text.contains("echo: bad arguments")) << bad.text;
        auto failed = *cores::run(context, server.tools.call("tick", json::object({{"fail", true}}), drop, someone));
        expect(failed.error) << "an output that says failed()";
    };

    "progress goes out only with the client's progress token"_test = [] {
        gateway_parts g;
        mcp::server<box::bound> server{"test", "0", box::bound{g.services}};
        native::context context;
        auto io = context.get_scheduler();
        web::event_stream stream;
        mcp::notifier keep{stream};
        const worlds::actor someone{.issuer = "token", .user = "tester", .caller = "test-suite", .role = "owner"};

        auto plain = request(
            R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"tick","arguments":{},"_meta":{"fughetta/structured":true,"fughetta/client_sync_seconds":0.25}}})");
        auto r = *cores::run(context, server.handle(plain, keep, someone));
        expect(notifications(stream).empty()) << "no token, no progress";
        expect(!r->error.get().has_value());
        auto result = json::from_value<mcp::tool_result>(*r->result.get()).value();
        expect(json::from_value<tick::output>(*result.structuredContent)->client_sync_seconds == 0.25);

        auto asked = request(
            R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"tick","arguments":{},"_meta":{"fughetta/structured":true,"progressToken":"t-7"}}})");
        auto next = *cores::run(context, server.handle(asked, keep, someone));
        auto next_result = json::from_value<mcp::tool_result>(*next->result.get()).value();
        expect(!json::from_value<tick::output>(*next_result.structuredContent)->client_sync_seconds.has_value());
        auto sent = notifications(stream);
        expect((sent.size() == 2u) >> fatal);
        auto params = sent[1].params.to_object().value();
        expect(params.get("progressToken").value().to_string().value() == "t-7");
        expect(params.get("progress").value().to_int().value() == 2);

        auto excessive = request(
            R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"tick","arguments":{},"_meta":{"fughetta/structured":true,"fughetta/client_sync_seconds":86401}}})");
        auto ignored = *cores::run(context, server.handle(excessive, keep, someone));
        auto ignored_result = json::from_value<mcp::tool_result>(*ignored->result.get()).value();
        expect(!json::from_value<tick::output>(*ignored_result.structuredContent)->client_sync_seconds.has_value());

        // A model client that does not ask for the structured value gets the text block alone.
        auto model = request(R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"tick","arguments":{}}})");
        auto text_only = json::from_value<mcp::tool_result>(*(*cores::run(context, server.handle(model, keep, someone)))->result.get()).value();
        expect(!text_only.structuredContent.has_value() && text_only.content.size() == 1u);

        // A client without the plugin is one agent per connection; an agent the plugin names takes its place.
        auto agent_of = [&](std::string_view meta, std::string connection) {
            auto call = request(std::format(
                R"({{"jsonrpc":"2.0","id":5,"method":"tools/call","params":{{"name":"tick","arguments":{{}},"_meta":{{"fughetta/structured":true{}}}}}}})",
                meta));
            auto answer = *cores::run(context, server.handle(call, keep, someone, {.connection = std::move(connection)}));
            return json::from_value<tick::output>(*json::from_value<mcp::tool_result>(*answer->result.get())->structuredContent)->agent;
        };
        expect(agent_of("", "c1") == "connection:c1" && agent_of("", "c2") == "connection:c2");
        expect(agent_of(R"(,"fughetta/agent":"helper")", "c1") == "helper");
        expect(agent_of("", "").empty());

        auto hello = request(R"({"jsonrpc":"2.0","id":3,"method":"initialize","params":{"protocolVersion":"2025-03-26"}})");
        auto init = *cores::run(context, server.handle(hello, keep, someone));
        auto version = init->result.get()->to_object().value().get("protocolVersion").value().to_string().value();
        expect(version == "2025-03-26") << "a version both speak is agreed on";
    };
};
} // namespace

auto main(int argc, const char** argv) -> int {
    boost::ut::suite<"meta">{meta_suite};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
