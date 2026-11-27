export module tool;
import utility;
import std;
import meta;
import mcp;
import nodes;

export namespace tools {
consteval auto valid_name(std::string_view n) -> bool {
    if (n.empty() || n.size() > 64)
        return false;
    for (char c : n)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    return true;
}

inline constexpr mcp::tool_annotations read_only_annotations{.readOnlyHint = true, .destructiveHint = false, .idempotentHint = true, .openWorldHint = false};
inline constexpr mcp::tool_annotations write_annotations{.readOnlyHint = false, .destructiveHint = true, .idempotentHint = false, .openWorldHint = false};

template <meta::fixed_string Name, meta::fixed_string Description, const mcp::tool_annotations* Annotations = nullptr> struct tool {
    static_assert(valid_name(Name), "an MCP tool name is 1-64 of [A-Za-z0-9_-]");
    static_assert(!Description.view().empty(), "describe the tool: the agent reads it to decide when to call it");
    static constexpr std::string_view name = Name;
    static constexpr std::string_view description = Description;
    static constexpr auto annotations = [](const mcp::tool_annotations* hints) -> std::optional<mcp::tool_annotations> {
        if (hints)
            return *hints;
        return std::nullopt;
    }(Annotations);
};

// Keep the code and source feedback when a refusal crosses the tool boundary.
struct tool_error : std::runtime_error, util::retained_exception {
    tool_error(std::string_view code, std::string message, std::optional<nodes::source_feedback> conflict_source = {})
        : std::runtime_error(message), code(code), conflict_source(std::move(conflict_source)) {}
    std::string code;
    std::optional<nodes::source_feedback> conflict_source;
    auto retain() const noexcept -> std::exception_ptr override;
};
auto tool_error::retain() const noexcept -> std::exception_ptr { return util::copy_current_exception(*this); }

} // namespace tools
