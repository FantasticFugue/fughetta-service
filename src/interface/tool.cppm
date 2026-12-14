export module tool;
import utility;
import std;
import meta;
import mcp;

export namespace tools {
consteval auto valid_name(std::string_view n) -> bool {
    if (n.empty() || n.size() > 64)
        return false;
    for (char c : n)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    return true;
}

inline constexpr mcp::tool_annotations read_only_annotations{
    .read_only_hint = true, .destructive_hint = false, .idempotent_hint = true, .open_world_hint = false};
inline constexpr mcp::tool_annotations write_annotations{.read_only_hint = false, .destructive_hint = true, .idempotent_hint = false, .open_world_hint = false};

inline constexpr mcp::tool_annotations unannotated{};

template <meta::fixed_string declared_name, meta::fixed_string description_type, const mcp::tool_annotations& annotations_type = unannotated> struct tool {
    static_assert(valid_name(declared_name), "an MCP tool name is 1-64 of [A-Za-z0-9_-]");
    static_assert(!description_type.view().empty(), "describe the tool: the agent reads it to decide when to call it");
    static constexpr std::string_view name = declared_name;
    static constexpr std::string_view description = description_type;
    static constexpr std::optional<mcp::tool_annotations> annotations =
        std::addressof(annotations_type) == std::addressof(unannotated) ? std::nullopt : std::optional{annotations_type};
};

enum class error_code : std::uint8_t {
    not_found,
    conflict,
    invalid_argument,
    invalid,
    ambiguous_symbol,
    ambiguous_match,
    unknown_target,
    unsupported,
    stale_scope,
    observation_required,
    dependency_conflict,
};

struct tool_error : std::runtime_error, util::retained_exception {
    tool_error(error_code code, std::string message) : std::runtime_error(message), code(code) {}
    error_code code;
    auto code_name() const -> std::string_view { return meta::name(code); }
    auto retain() const noexcept -> std::exception_ptr override;
};
auto tool_error::retain() const noexcept -> std::exception_ptr { return util::copy_current_exception(*this); }

}
