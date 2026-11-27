#pragma once

namespace decoder {
template <class... Tools> void arguments(const mcp::call_params& call, tools::toolbox<Tools...>*) {
    const auto input = call.arguments.value_or(json::object{});
    (void)((call.name == Tools::name && ((void)json::from_value<typename Tools::input, json::strict>(input), true)) || ...);
}

inline void tool_call(std::string_view input) {
    const auto request = json::read<mcp::request>(input);
    if (!request || request->method != "tools/call")
        return;
    const auto call = json::from_value<mcp::call_params>(request->params.value_or(json::object{}));
    if (!call)
        return;
    arguments(*call, static_cast<tools::standard*>(nullptr));
}

inline void event(std::string_view input) {
    try {
        (void)nodes::codec::decode(input);
    } catch (const nodes::error&) { // NOLINT(bugprone-empty-catch)
    }
}

inline void causal(std::string_view input) {
    try {
        (void)nodes::decode_causal(input, 1u << 20);
    } catch (const nodes::error&) { // NOLINT(bugprone-empty-catch)
    }
}
} // namespace decoder
