export module settings;
import std;
import json;
import coroutine;
import http;
import mcp;
import markdown;
import tools;
import meta;
import configuration;
import world;

export namespace settings {
struct schema_input {
    json::described<"Name from the schema index, such as project, adapter.cmake or provider.clice. Omit to list the available schemas.",
                    std::optional<std::string>>
        name{};
};
using project = json::described<"Project name: 1-64 letters, digits, dots, underscores or hyphens; start with a letter or digit. Example: app", std::string>;
template <class T> struct save {
    json::described<"Revision returned by the corresponding GET; 0 creates a new project. Example: 0", std::uint64_t> revision;
    T value;
};
// The value is checked when saved, and a refusal names the field; its schema stays out of the tool list, read with `schema`.
using project_value = json::described<"Project settings as project_info returns them: presets, ignore, env, build_configurations, run_configurations, "
                                      "default_configurations, analysis and default_analysis_configuration. Read schema for their fields.",
                                      std::map<std::string, json::value, std::less<>>>;
struct project_input {
    settings::project project;
    save<project_value> body;
};

template <class Input, meta::fixed_string Name, meta::fixed_string Description, const mcp::tool_annotations* Annotations> auto describe() -> mcp::tool {
    using definition = tools::tool<Name, Description, Annotations>;
    return {.name = std::string{definition::name},
            .description = std::string{definition::description},
            .inputSchema = json::schema<Input, json::strict>(),
            .annotations = definition::annotations};
}

inline auto catalog() -> const std::vector<mcp::tool>& {
    static const std::vector<mcp::tool> entries{
        describe<project_input, "project_configure", "Replace project settings using the revision from project_info. Revision 0 creates a project.",
                 &tools::write_annotations>(),
        describe<schema_input, "schema", "List project, build adapter and analysis provider schemas, or read one by name.", &tools::read_only_annotations>(),
    };
    return entries;
}

// `Dispatch` answers a REST request as the actor: (actor, method, path, body) -> reply.
template <class Dispatch> class bound {
public:
    explicit bound(Dispatch dispatch) : dispatch_(std::move(dispatch)) {}
    auto list() const -> const std::vector<mcp::tool>& { return catalog(); }
    auto call(std::string_view name, json::value args, mcp::notifier&, const worlds::actor& who, mcp::call_context = {}) -> coroutine::task<mcp::tool_outcome> {
        std::optional<web::reply> result;
        std::string error;
        try {
            if (name == "project_configure") {
                auto input = json::from_value<project_input, json::strict>(args);
                if (!input)
                    throw std::invalid_argument(input.error().what());
                config::check_name("project", input->project.value());
                result = co_await dispatch_(who, "PUT", "/api/v1/projects/" + input->project.value(), json::write(input->body));
            } else if (name == "schema") {
                auto schema = json::from_value<schema_input, json::strict>(args);
                if (!schema)
                    throw std::invalid_argument(schema.error().what());
                auto path = std::string{"/api/v1/settings-schema"};
                if (schema->name.value()) {
                    config::check_name("schema", *schema->name.value());
                    path += "?name=" + *schema->name.value();
                }
                result = co_await dispatch_(who, "GET", std::move(path), "{}");
            } else
                co_return tools::refuse_tool({"not_found", "Unknown tool " + std::string{name}});
        } catch (const std::exception& e) {
            error = e.what();
        }
        if (!result)
            co_return tools::refuse_tool({"invalid_argument", std::move(error)});
        auto parsed = json::read<json::value>(result->body);
        if (!parsed)
            co_return tools::refuse_tool({"invalid_response", std::format("The core returned invalid JSON for status {}.", result->head.status.code())});
        const bool failed = result->head.status != 200;
        if (failed) {
            auto object = parsed->to_object().value_or(json::object{});
            if (object.find("code") == object.end())
                object["code"] = "invalid_argument";
            if (object.find("message") == object.end())
                object["message"] = "The core refused the settings request.";
            parsed = json::value{std::move(object)};
        }
        co_return mcp::tool_outcome{.text = failed ? markdown::failure(*parsed) : std::move(result->body), .error = failed, .data = std::move(*parsed)};
    }

private:
    Dispatch dispatch_;
};
} // namespace settings
