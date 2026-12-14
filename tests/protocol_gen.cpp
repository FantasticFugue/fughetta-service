import std;
import json;
import front;
import server;
import tools;
import metrics;
import configuration;
import pipeline;
import spdlog;

namespace {

auto quote_key(std::string_view key) -> std::string {
    const bool simple = !key.empty() && (std::isalpha(static_cast<unsigned char>(key.front())) || key.front() == '_') &&
                        std::ranges::all_of(key, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
    if (simple)
        return std::string{key};
    return std::format("\"{}\"", key);
}

auto render_ts(const json::value& schema, std::size_t indent = 0) -> std::string {
    const auto obj = schema.to_object();
    if (!obj || obj->empty())
        return "unknown";

    if (const auto any_of = obj->get("anyOf")) {
        if (const auto arr = any_of->to_array()) {
            std::string out;
            for (std::size_t i = 0; i < arr->size(); ++i) {
                if (i > 0)
                    out += " | ";
                out += render_ts((*arr)[i], indent);
            }
            return out.empty() ? "never" : out;
        }
    }

    if (const auto choices = obj->get("enum")) {
        if (const auto arr = choices->to_array()) {
            std::string out;
            for (std::size_t i = 0; i < arr->size(); ++i) {
                if (i > 0)
                    out += " | ";
                out += json::write((*arr)[i]);
            }
            return out.empty() ? "never" : out;
        }
    }

    std::string type;
    if (const auto type_val = obj->get("type"))
        if (const auto s = type_val->to_string())
            type = *s;

    if (type == "string")
        return "string";
    if (type == "integer" || type == "number")
        return "number";
    if (type == "boolean")
        return "boolean";
    if (type == "null")
        return "null";

    if (type == "array") {
        if (const auto prefix = obj->get("prefixItems")) {
            if (const auto arr = prefix->to_array()) {
                std::string out = "[";
                for (std::size_t i = 0; i < arr->size(); ++i) {
                    if (i > 0)
                        out += ", ";
                    out += render_ts((*arr)[i], indent);
                }
                out += "]";
                return out;
            }
        }
        if (const auto items = obj->get("items")) {
            const auto inner = render_ts(*items, indent);
            if (inner.contains(" | ") || inner.contains('\n'))
                return "(" + inner + ")[]";
            return inner + "[]";
        }
        return "unknown[]";
    }

    if (type == "object") {
        if (const auto props = obj->get("properties")) {
            if (const auto map = props->to_object()) {
                if (map->empty())
                    return "Record<string, never>";
                std::set<std::string> required;
                if (const auto req = obj->get("required"))
                    if (const auto arr = req->to_array())
                        for (const auto& item : *arr)
                            if (const auto s = item.to_string())
                                required.insert(*s);
                const std::string pad(indent + 4, ' ');
                const std::string close_pad(indent, ' ');
                std::string out = "{\n";
                for (const auto& [name, prop] : *map) {
                    const bool mandatory = required.contains(name);
                    out += std::format("{}{}{}: {};\n", pad, quote_key(name), mandatory ? "" : "?", render_ts(prop, indent + 4));
                }
                out += close_pad + "}";
                return out;
            }
        }
        if (const auto add = obj->get("additionalProperties"))
            if (add->to_object())
                return std::format("Record<string, {}>", render_ts(*add, indent));
        return "Record<string, unknown>";
    }

    return "unknown";
}

template <class type> void emit_type(std::string& out, std::string_view name) {
    const auto schema = json::schema<type, json::strict, json::compact>();
    out += std::format("export type {} = {};\n\n", name, render_ts(schema));
}

template <class... tool_types> void emit_toolbox(std::string& out, tools::toolbox<tool_types...>*) {
    out += "export type ToolName =";
    ((out += std::format("\n    | \"{}\"", tool_types::name)), ...);
    out += ";\n\n";

    out += "export interface ToolInputs {\n";
    ((out += std::format("    {}: {};\n", tool_types::name, render_ts(json::schema<typename tool_types::input, json::strict, json::compact>(), 4))), ...);
    out += "}\n\n";

    out += "export interface ToolOutputs {\n";
    ((out += std::format("    {}: {};\n", tool_types::name, render_ts(json::schema<typename tool_types::output, json::strict, json::compact>(), 4))), ...);
    out += "}\n\n";
}

}

auto main(int argc, char** argv) -> int {
    if (argc != 2) {
        console::complain("Usage: protocol-gen <output.ts>");
        return 1;
    }

    std::string out;
    emit_toolbox(out, static_cast<tools::standard*>(nullptr));
    emit_type<front::me_view>(out, "MeView");
    emit_type<tools::agent_scope>(out, "AgentScope");
    emit_type<tools::agent_view>(out, "AgentPresence");
    emit_type<tools::agents_view>(out, "AgentsResponse");
    emit_type<metrics::usage>(out, "UsageMetrics");
    emit_type<metrics::action>(out, "ActionMetrics");
    emit_type<metrics::report>(out, "MetricsReport");
    emit_type<config::limits>(out, "LimitsConfig");
    emit_type<config::settings>(out, "ProjectSettings");
    emit_type<config::server>(out, "ServerConfig");
    emit_type<config::document>(out, "ConfigDocument");
    emit_type<pipeline::task>(out, "BuildTask");
    emit_type<test_hooks::request>(out, "TestHookRequest");
    emit_type<test_hooks::repetitions_view>(out, "RepetitionsView");
    emit_type<test_hooks::reply>(out, "TestHookReply");

    const std::filesystem::path target{argv[1]};
    std::filesystem::create_directories(target.parent_path());
    if (std::filesystem::exists(target)) {
        std::ifstream existing{target, std::ios::binary};
        const std::string prior{std::istreambuf_iterator<char>{existing}, {}};
        if (prior == out)
            return 0;
    }
    std::ofstream file{target, std::ios::binary | std::ios::trunc};
    file << out;
    return file.good() ? 0 : 1;
}
