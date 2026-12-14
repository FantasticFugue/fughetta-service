export module tools:toolbox;
import utility;
import constants;
import std;
import json;
import coroutine;
import async;
import meta;
import fields;
import mcp;
import markdown;
import configuration;
import principal;
import content;
import storage;
import native;
export import :services;

export namespace tools {

template <class element_type>
concept tool_for = requires(services& s, mcp::call_context context, typename element_type::input in, mcp::notifier& out, const principals::actor& actor) {
    { element_type::name } -> std::convertible_to<std::string_view>;
    { element_type::description } -> std::convertible_to<std::string_view>;
    { element_type::annotations } -> std::convertible_to<std::optional<mcp::tool_annotations>>;
    { element_type::run(s, context, std::move(in), out, actor) } -> std::same_as<coroutine::task<typename element_type::output>>;
};

enum class supplied : std::uint8_t { project, handle, operation };

template <supplied kind_type>
using injected =
    std::conditional_t<kind_type == supplied::project, json::described<"Project name (required; plugin may supply)", std::string>,
                       std::conditional_t<kind_type == supplied::handle, json::described<"Caller handle (required; plugin may supply)", std::string>,
                                          json::described<"Operation identifier (optional; plugin may supply)", std::optional<std::string>>>>;

template <class in_type, supplied kind_type>
inline constexpr bool supplies = []<std::size_t... position_index>(std::index_sequence<position_index...>) {
    using members = decltype(meta::members(std::declval<in_type&>()));
    return (std::same_as<std::remove_cvref_t<std::tuple_element_t<position_index, members>>, injected<kind_type>> || ...);
}(std::make_index_sequence<std::tuple_size_v<decltype(meta::members(std::declval<in_type&>()))>>{});

template <class in_type>
concept on_project = requires(const in_type& in) { in.project.value(); };

template <on_project in_type> auto project_name(const in_type& in) -> std::string {
    if constexpr (requires { in.project.value().value_or(""); })
        return in.project.value().value_or("");
    else
        return in.project.value();
}

template <on_project in_type> auto project_of(const in_type& in) -> std::string {
    auto name = project_name(in);
    if (name.empty())
        throw std::invalid_argument("expected a project bound to this call: connect through a project endpoint or the agent plugin");
    config::check_name("project", name);
    return name;
}

struct tool_refusal {
    std::string_view code;
    std::string message;
};

inline auto refuse_tool(tool_refusal r) -> mcp::tool_outcome {
    auto data = json::to_value(r);
    return {.text = markdown::failure(data), .error = true, .data = std::move(data)};
}

template <class element_type> inline constexpr bool listed_tool = !requires { requires !element_type::listed; };
template <class element_type> inline constexpr bool main_agent_only_tool = requires { requires element_type::main_agent_only; };
template <class element_type> inline constexpr bool owner_only_tool = requires { requires element_type::owner_only; };

inline auto bound_project(const services& s, std::string project) -> std::string {
    if (project.empty())
        if (const auto snapshot = s.config.current(); snapshot->projects.size() == 1)
            project = snapshot->projects.begin()->first;
    return project;
}

inline auto withheld(const services& s, std::string_view project, std::string_view tool) -> bool {
    const auto snapshot = s.config.current();
    const auto found = snapshot->projects.find(project);
    if (found == snapshot->projects.end())
        return false;
    return std::ranges::contains(found->second.disabled_tools, tool);
}

struct plugin_supplied {
    bool project, handle, operation;
};

auto bind_arguments(const services& s, mcp::call_context& context, json::value& args, plugin_supplied declared) -> std::optional<tool_refusal> {
    auto obj = args.to_object();
    if (!obj)
        return {};
    auto pop = [&](std::string_view key) -> std::optional<json::value> {
        for (auto it = obj->begin(); it != obj->end(); ++it) {
            if (it->first == key) {
                auto val = std::move(it->second);
                obj->erase(it);
                return val;
            }
        }
        return std::nullopt;
    };
    if (auto v = pop("parent")) {
        if (auto text = v->to_string()) {
            if (text->size() > 256)
                return tool_refusal{"invalid_argument", "parent exceeds 256 characters"};
            context.parent = std::string{*text};
        }
    }
    if (auto v = pop("prompt")) {
        if (auto text = v->to_string()) {
            if (text->size() > constants::prompt_limit)
                return tool_refusal{"invalid_argument", std::format("prompt exceeds {} bytes", constants::prompt_limit)};
            context.prompt = std::string{*text};
        }
    }
    if (auto v = pop("revision")) {
        auto rev = json::from_value<std::int64_t>(*v);
        if (!rev || *rev < 0)
            return tool_refusal{"invalid_argument", "revision must be a nonnegative integer"};
        context.revision = *rev;
    }
    if (auto v = pop("structured"))
        context.structured = v->to_bool().value_or(false);
    if (declared.project) {
        if (!obj->get("project")) {
            auto resolved = bound_project(s, context.project);
            if (!resolved.empty())
                (*obj)["project"] = std::move(resolved);
        }
    } else if (auto v = pop("project")) {
        if (auto text = v->to_string())
            context.project = std::string{*text};
    }
    if (declared.handle) {
        if (!obj->get("handle") && !context.agent.empty())
            (*obj)["handle"] = context.agent;
    } else if (auto v = pop("handle")) {
        if (auto text = v->to_string()) {
            if (text->size() > 256)
                return tool_refusal{"invalid_argument", "handle exceeds 256 characters"};
            context.agent = std::string{*text};
        }
    }
    if (declared.operation) {
        if (!obj->get("operation_id") && !context.operation.empty())
            (*obj)["operation_id"] = context.operation;
    } else if (auto v = pop("operation_id")) {
        if (auto text = v->to_string())
            context.operation = std::string{*text};
    }
    args = std::move(*obj);
    return {};
}

auto permitted(const mcp::call_context& context, const principals::actor& who, std::string_view tool, bool main_agent_only, bool owner_only)
    -> std::optional<tool_refusal> {
    if (main_agent_only && !context.parent.empty())
        return tool_refusal{"forbidden", std::format("{} is restricted to the main agent", tool)};
    if (owner_only && who.role != principals::role::owner)
        return tool_refusal{"forbidden", std::format("{} requires the owner role", tool)};
    return {};
}

auto named_handle(std::string_view tool, std::string_view handle) -> std::optional<tool_refusal> {
    if (handle.empty())
        return tool_refusal{"invalid_argument", std::format("{}: handle must be non-empty", tool)};
    if (handle.size() > 256)
        return tool_refusal{"invalid_argument", std::format("{}: handle exceeds 256 characters", tool)};
    return {};
}

auto admit(services& s) -> std::optional<tool_refusal> {
#ifdef FUGHETTA_LIMITS
    if (!s.registry.tool_calls.admit(s.config.current()->limits.max_tool_calls_per_minute))
        return tool_refusal{"rate_limited", "workspace tool call limit reached, retry next minute"};
#else
    s.registry.tool_calls.add();
#endif
    return {};
}

auto failed_call() -> mcp::tool_outcome {
    std::string error, code;
    try {
        throw;
#ifdef FUGHETTA_LIMITS
    } catch (const metrics::limit_exceeded& e) {
        code = "rate_limited";
        error = e.what();
#endif
    } catch (const tool_error& e) {
        error = e.what();
        code = std::string{e.code_name()};
    } catch (const config::not_found& e) {
        error = e.what();
        code = "not_found";
    } catch (const std::invalid_argument& e) {
        error = e.what();
        code = "invalid_argument";
    } catch (const std::exception& e) {
        error = e.what();
    }
    return refuse_tool({code.empty() ? "failed" : code, std::move(error)});
}

template <class... tools_type> struct toolbox {
    static_assert(meta::distinct(std::array<std::string_view, sizeof...(tools_type)>{tools_type::name...}), "two tools share a name");
    static_assert((tool_for<tools_type> && ...), "every tool runs on services");

    class bound {
    public:
        explicit bound(services& s) : s_(s) {}

        auto list(mcp::call_context context = {}) const -> std::vector<mcp::tool> {
            struct entry {
                mcp::tool tool;
                bool main_only;
            };
            static const std::vector<entry> connected = [] {
                std::vector<entry> out;
                ((listed_tool<tools_type> ? out.push_back({describe<tools_type>(), main_agent_only_tool<tools_type>}) : void()), ...);
                return out;
            }();
            const auto project = bound_project(s_.get(), std::move(context.project));
            const bool is_subagent = !context.parent.empty();
            std::vector<mcp::tool> out;
            for (const auto& item : connected) {
                if (item.main_only && is_subagent)
                    continue;
                if (!withheld(s_.get(), project, item.tool.name))
                    out.push_back(item.tool);
            }
            return out;
        }

        auto declared() const -> const std::vector<mcp::tool>& {
            static const std::vector<mcp::tool> all{describe<tools_type>()...};
            return all;
        }

        auto call(std::string_view name, json::value args, mcp::notifier& out, const principals::actor& who, mcp::call_context context = {})
            -> coroutine::task<mcp::tool_outcome> {
            std::optional<coroutine::task<mcp::tool_outcome>> run;
            (void)((name == tools_type::name && (run.emplace(invoke<tools_type>(s_.get(), context, std::move(args), out, who)), true)) || ...);
            if (!run)
                co_return refuse_tool({"not_found", "Unknown tool " + std::string{name}});
            co_return co_await std::move(*run);
        }

    private:
        template <class element_type> static auto describe() -> mcp::tool {
            return {.name = std::string{element_type::name},
                    .description = std::string{element_type::description},
                    .input_schema = json::schema<typename element_type::input, json::strict, json::compact>(),
                    .annotations = element_type::annotations};
        }

        template <class element_type>
        auto invoke(services& s, mcp::call_context context, json::value args, mcp::notifier& note, const principals::actor& who)
            -> coroutine::task<mcp::tool_outcome> {
            using input = typename element_type::input;
            const std::string_view name = element_type::name;
            if (auto refused = bind_arguments(s, context, args,
                                              {supplies<input, supplied::project>, supplies<input, supplied::handle>, supplies<input, supplied::operation>}))
                co_return refuse_tool(std::move(*refused));
            if (auto refused = permitted(context, who, name, main_agent_only_tool<element_type>, owner_only_tool<element_type>))
                co_return refuse_tool(std::move(*refused));

            auto in = json::from_value<typename element_type::input, json::strict>(args);
            if (!in)
                co_return refuse_tool({"invalid_argument", std::format("{}: bad arguments: {}", name, in.error().what())});

            if constexpr (supplies<input, supplied::project>)
                context.project = in->project.value();
            else
                context.project = bound_project(s, std::move(context.project));

            if (withheld(s, context.project, name))
                co_return refuse_tool({"not_enabled", std::format("{} is not enabled for this project", name)});

            if constexpr (supplies<input, supplied::handle>) {
                if (auto refused = named_handle(name, in->handle.value()))
                    co_return refuse_tool(std::move(*refused));
                context.agent = in->handle.value();
            }
            if constexpr (supplies<input, supplied::operation>) {
                if (in->operation_id.value())
                    context.operation = *in->operation_id.value();
                if (!context.operation.empty())
                    context.request = content::hash_of(std::format("{}\n{}", name, json::write(*in))).str();
            }

            if constexpr (requires { in->worldline.value().value_or(""); })
                context.worldline = in->worldline.value().value_or("");
            else if constexpr (requires { in->worldline.value(); })
                context.worldline = in->worldline.value();

            if (auto refused = admit(s))
                co_return refuse_tool(std::move(*refused));
            const auto release = [&](std::string_view observer) { s.registry.forget(observer); };
            std::optional<presence::visit<decltype(release)>> open;
            open.emplace(s.registry.agents, s.idle_timeout(), release, context.project, context.agent, name, context.prompt, context.parent, context.worldline,
                         context.session);
            std::optional<typename element_type::output> value;
            std::optional<mcp::tool_outcome> failure;
            try {
                value.emplace(co_await element_type::run(s, context, std::move(*in), note, who));
            } catch (...) {
                failure = failed_call();
            }
            open.reset();
            co_await s.written();
            if (failure) {
                failure->structured = failure->structured || context.structured;
                co_return std::move(*failure);
            }
            mcp::tool_outcome outcome;
            if constexpr (requires { element_type::structured_result; })
                outcome.structured = element_type::structured_result;
            if constexpr (requires { value->failed(); })
                outcome.error = value->failed();
            if constexpr (requires {
                              { element_type::present(*value) } -> std::convertible_to<std::string>;
                          }) {
                outcome.text = element_type::present(*value);
                outcome.data = json::to_value(*value);
            } else {
                if constexpr (requires { element_type::mcp_data(*value); })
                    outcome.data = element_type::mcp_data(std::move(*value));
                else
                    outcome.data = json::to_value(*value);
                outcome.text = json::write(*outcome.data);
            }
            if (context.structured)
                outcome.structured = true;
            co_return outcome;
        }

        std::reference_wrapper<services> s_;
    };
};
}
