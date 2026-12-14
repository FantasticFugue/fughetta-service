export module markdown;
import std;
import json;
import meta;
import tool;

namespace markdown {
namespace {
auto text(const json::value& value, std::string_view name) -> std::string_view {
    if (!std::holds_alternative<json::object>(value.get()))
        return {};
    const auto& object = std::get<json::object>(value.get());
    const auto field = object.find(name);
    if (field == object.end() || !std::holds_alternative<std::string>(field->second.get()))
        return {};
    return std::get<std::string>(field->second.get());
}

auto one_line(std::string_view value) -> std::string {
    std::string result;
    for (const auto ch : value)
        result += ch == '\n' || ch == '\r' ? ' ' : ch;
    return result;
}

auto guidance(std::string_view code) -> std::string_view {
    const auto parsed = meta::parse<tools::error_code>(code);
    if (!parsed)
        return "Inspect the reported failure before retrying.";
    switch (*parsed) {
    case tools::error_code::stale_scope:
    case tools::error_code::observation_required:
        return "Read the affected source at the reported revision before retrying.";
    case tools::error_code::dependency_conflict:
        return "Undo the listed contributions first, or select them too.";
    case tools::error_code::not_found:
        return "Check the project, revision and selected name or path.";
    case tools::error_code::invalid_argument:
        return "Correct the arguments shown above and retry.";
    default:
        return "Inspect the reported failure before retrying.";
    }
}
}
}

export namespace markdown {
auto failure(const json::value& value) -> std::string {
    const auto code = text(value, "code");
    const auto message = text(value, "message");
    return std::format("error {}: {}\n{}", code.empty() ? "failed" : code,
                       code == "stale_scope" ? std::string{message.substr(0, message.find_last_not_of('\n') + 1)} : one_line(message), guidance(code));
}
}
