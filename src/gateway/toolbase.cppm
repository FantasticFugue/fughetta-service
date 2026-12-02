export module tools:common;
import utility;
import constants;
import std;
import knowledge;
import json;
import coroutine;
import meta;
import fields;
import protocol;
import mcp;
import markdown;
import configuration;
import usage;
import world;
import codec;
import nodes;
import archive;
import registry;
import fleet;
import commands;
export import templates;
export import publication;
import native;

export namespace tools {
class backlog;
struct execution_identity;

struct services {
    const config::store::snapshot& config;
    routing::router& workers;
    storage::registry& files;
    std::size_t core;
    // The build, test and run queue of the workspace, shared by every core.
    std::optional<std::reference_wrapper<tools::backlog>> queue{};
    // Applies an edit to the workspace settings and publishes the result to every core.
    std::function<coroutine::task<>(std::function<void(config::store&)>)> edit_settings{};

    auto snapshot() const -> config::store::snapshot { return config; }
    auto job_queue() const -> tools::backlog& { return queue.value().get(); }
};

struct query_artifact {
    std::string name, download;
    std::uint64_t rows, size;
};

inline auto deliver_query_report(services& s, const std::string& project, std::string name, std::string bytes, std::uint64_t rows)
    -> coroutine::task<query_artifact> {
    if (bytes.size() > constants::export_bytes)
        throw tool_error(nodes::code::resource_limit, "The query artifact exceeds the export size limit. Narrow the query scope.");
    auto file = co_await s.files.export_report(s.core, project, std::move(name), std::move(bytes));
    if (!file.delivery_error.empty())
        throw tool_error(nodes::code::storage_failure, file.delivery_error);
    co_return query_artifact{
        .name = std::move(file.name), .download = "/api/v1/projects/" + project + "/exports/" + file.digest.str(), .rows = rows, .size = file.size};
}

template <class T>
concept tool_for = requires(services& s, mcp::call_context context, typename T::input in, mcp::notifier& out, const worlds::actor& actor) {
    { T::name } -> std::convertible_to<std::string_view>;
    { T::description } -> std::convertible_to<std::string_view>;
    { T::annotations } -> std::convertible_to<std::optional<mcp::tool_annotations>>;
    { T::run(s, context, std::move(in), out, actor) } -> std::same_as<coroutine::task<typename T::output>>;
};

// What the agent plugin supplies with a call instead of the model: the project, the calling agent's view handle and the
// operation number a retried write reuses. None appears in a tool's schema or arguments.
enum class supplied : std::uint8_t { project, handle, operation };
template <supplied Kind> struct injected : json::skip<std::string> {
    using json::skip<std::string>::skip;
    using json::skip<std::string>::operator=;
    // The `_meta` key the plugin sends it under; the handle comes from the agent the plugin names.
    static constexpr std::string_view meta_key = std::array{"fughetta/project", "fughetta/agent", "fughetta/operation"}[std::to_underlying(Kind)];
};

template <class In, supplied Kind>
inline constexpr bool supplies = []<std::size_t... I>(std::index_sequence<I...>) {
    using members = decltype(meta::members(std::declval<In&>()));
    return (std::same_as<std::remove_cvref_t<std::tuple_element_t<I, members>>, injected<Kind>> || ...);
}(std::make_index_sequence<std::tuple_size_v<decltype(meta::members(std::declval<In&>()))>>{});

template <class In>
concept on_project = requires(const In& in) { in.project.value(); };

template <on_project In> auto project_name(const In& in) -> std::string {
    if constexpr (requires { in.project.value().value_or(""); })
        return in.project.value().value_or("");
    else
        return in.project.value();
}
template <on_project In> auto project_of(const In& in) -> std::string {
    auto name = project_name(in);
    if (name.empty())
        throw std::invalid_argument("no project is bound to this call; connect through a project endpoint or the agent plugin");
    config::check_name("project", name);
    return name;
}

// The handle key of one agent of one caller. A client without the plugin names no agent and shares the caller's default handle.
inline auto agent_key(const worlds::actor& who, std::string_view agent) -> std::string {
    return content::hash_of(worlds::identity_key(who) + "\n" + std::string{agent}).str();
}

struct tool_refusal {
    std::string_view code;
    std::string message;
    std::optional<nodes::source_feedback> conflict_source{};
};

inline auto refuse_tool(tool_refusal r) -> mcp::tool_outcome {
    if (r.code == nodes::code::invalid_record)
        r.code = "invalid_argument";
    auto data = json::to_value(r);
    return {.text = markdown::failure(data), .error = true, .data = std::move(data)};
}

// A tool declares listed = false to stay out of tools/list while remaining callable: a pending tool that only refuses with
// not_implemented, or an interim tool the mainline does not use yet.
template <class T> inline constexpr bool listed_tool = !requires { requires !T::listed; };

template <class... Tools> struct toolbox {
    static_assert(meta::distinct(std::array<std::string_view, sizeof...(Tools)>{Tools::name...}), "two tools share a name");
    static_assert((tool_for<Tools> && ...), "every tool runs on the gateway's services");

    class bound {
    public:
        explicit bound(services& s) : s_(s) {}

        // What clients see: a tool that refuses every call until it is connected stays out of the list, so its description costs no
        // context.
        auto list() const -> const std::vector<mcp::tool>& {
            static const std::vector<mcp::tool> connected = [] {
                std::vector<mcp::tool> out;
                ((listed_tool<Tools> ? out.push_back(describe<Tools>()) : void()), ...);
                return out;
            }();
            return connected;
        }

        // Every declared tool, connected or not, in declaration order.
        auto declared() const -> const std::vector<mcp::tool>& {
            static const std::vector<mcp::tool> all{describe<Tools>()...};
            return all;
        }

        auto call(std::string_view name, json::value args, mcp::notifier& out, const worlds::actor& who, mcp::call_context context = {})
            -> coroutine::task<mcp::tool_outcome> {
            std::optional<coroutine::task<mcp::tool_outcome>> run;
            (void)((name == Tools::name && (run.emplace(invoke<Tools>(s_.get(), context, std::move(args), out, who)), true)) || ...);
            if (!run)
                co_return refuse_tool({"not_found", "Unknown tool " + std::string{name}});
            co_return co_await std::move(*run);
        }

    private:
        template <class T> static auto describe() -> mcp::tool {
            return {.name = std::string{T::name},
                    .description = std::string{T::description},
                    .inputSchema = json::schema<typename T::input, json::strict, json::compact>(),
                    .annotations = T::annotations};
        }

        template <class T> static auto present(const json::value& data) -> std::string {
            constexpr auto name = T::name;
            if constexpr (name == "source_diff")
                return markdown::source_change(name, data);
            else if constexpr (name == "symbol_inspect" || name == "symbol")
                return markdown::symbol_inspect(data, name);
            else if constexpr (name.starts_with("symbol_") || name == "usages" || name == "impact")
                return markdown::symbol_query(name, data);
            else
                return json::write(data);
        }

        // The view handle bound to the calling agent: the same one for every call it makes, a child of its parent agent's.
        static auto bind_handle(services& s, const mcp::call_context& context, const std::string& project, const worlds::actor& who)
            -> coroutine::task<std::string> {
            nodes::node_request request{.action = "session_bind", .agent = agent_key(who, context.agent)};
            if (!context.parent.empty())
                request.parent_agent = agent_key(who, context.parent);
            auto reply = co_await s.files.node(s.core, project, std::move(request), who, false);
            if (reply.code != "ok")
                throw tool_error(reply.code, std::move(reply.reason));
            co_return std::move(reply.coordination.get().session);
        }

        // Writes of other handles that changed what this handle read since it read it, told once at the end of its next call.
        static auto append_notices(services& s, const std::string& project, const std::string& handle, const worlds::actor& who, mcp::tool_outcome& outcome)
            -> coroutine::task<> {
            // A project removed while the call ran has no notices left to report.
            std::optional<nodes::node_reply> found;
            try {
                found.emplace(co_await s.files.node(s.core, project, {.action = "session_notices", .session = handle}, who, false));
            } catch (const config::not_found&) {
                co_return;
            }
            auto& reply = *found;
            const auto& changed = reply.coordination.get().locks;
            if (reply.code != "ok" || changed.empty())
                co_return;
            json::array notices;
            outcome.text += '\n';
            for (const auto& lock : changed) {
                outcome.text += std::format("notice: {} changed by {}{} at {} after you read it; read it again before writing it\n", lock.scope, lock.session,
                                            lock.note.empty() ? std::string{} : " for " + lock.note, reply.labels.get().revision_name);
                notices.push_back(
                    json::object{{"scope", lock.scope}, {"handle", lock.session}, {"intent", lock.note}, {"revision", reply.labels.get().revision_name}});
            }
            if (outcome.data && std::holds_alternative<json::object>(outcome.data->get()))
                std::get<json::object>(outcome.data->get())["notices"] = json::value{std::move(notices)};
        }

        template <class T>
        auto invoke(services& s, mcp::call_context context, json::value args, mcp::notifier& note, const worlds::actor& who)
            -> coroutine::task<mcp::tool_outcome> {
            auto started = std::chrono::steady_clock::now();
            // A sub-agent's handle names its parent; history, directions and configuration belong to the main agent.
            if constexpr (requires { requires T::main_agent_only; })
                if (!context.parent.empty())
                    co_return refuse_tool({"main_agent_only", std::format("{} is open to the main agent only", T::name)});
            // A tool not connected yet binds no handle and records no use.
            if constexpr (requires { requires !T::connected; })
                co_return refuse_tool({"not_implemented", T::refusal()});
            auto in = json::from_value<typename T::input, json::strict>(args);
            if (!in)
                co_return refuse_tool({"invalid_argument", std::format("{}: bad arguments: {}", T::name, in.error().what())});
            using input = typename T::input;
            std::optional<std::string> where;
            // A workspace with one project needs no project named.
            if (context.project.empty())
                if (const auto snapshot = s.snapshot(); snapshot->projects.size() == 1)
                    context.project = snapshot->projects.begin()->first;
            if constexpr (supplies<input, supplied::project>)
                in->project = context.project;
            if constexpr (on_project<input>)
                if (config::valid_name(project_name(*in)))
                    where = project_name(*in);
            if constexpr (supplies<input, supplied::operation>)
                // A retried write finds its receipt by agent and operation number, after its handle closed or went idle too.
                in->operation_id = context.operation.empty() ? nodes::hex(nodes::random_bytes(16))
                                                             : content::hash_of(agent_key(who, context.agent) + "\n" + context.operation).str();
            auto& actor = who;

            std::optional<typename T::output> value;
            std::string error, code, handle, project;
            std::optional<nodes::source_feedback> conflict_source;
            try {
                if constexpr (supplies<input, supplied::handle>) {
                    project = project_of(*in);
                    in->handle = handle = co_await bind_handle(s, context, project, who);
                }
                value.emplace(co_await T::run(s, context, std::move(*in), note, actor));
            } catch (const tool_error& e) {
                error = e.what();
                code = e.code;
                conflict_source = e.conflict_source;
            } catch (const transport::remote_error& e) {
                error = e.what();
                code = e.code;
            } catch (const config::not_found& e) {
                error = e.what();
                code = nodes::code::missing_objects;
            } catch (const builds::name_conflict& e) {
                error = e.what();
                code = "name_conflict";
            } catch (const std::invalid_argument& e) {
                error = e.what();
                code = "invalid_argument";
            } catch (const usage::quota_exceeded& e) {
                error = e.what();
                code = nodes::code::resource_limit;
            } catch (const std::exception& e) {
                error = e.what();
            }
            mcp::tool_outcome outcome;
            if (value) {
                if constexpr (requires { value->failed(); })
                    outcome.error = value->failed();
                if constexpr (requires {
                                  { T::present(*value) } -> std::convertible_to<std::string>;
                              }) {
                    outcome.text = T::present(*value);
                    outcome.data = json::to_value(*value);
                } else {
                    if constexpr (requires { T::mcp_data(*value); })
                        outcome.data = T::mcp_data(std::move(*value));
                    else
                        outcome.data = json::to_value(*value);
                    outcome.text = present<T>(*outcome.data);
                }
            } else
                outcome = refuse_tool({code.empty() ? "failed" : code, std::move(error), std::move(conflict_source)});
            if (!handle.empty())
                co_await append_notices(s, project, handle, who, outcome);
            if (where) {
                usage::tool_event e{.project = *where,
                                    .tool = std::string{T::name},
                                    .error = outcome.error,
                                    .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()};
                s.files.post(s.core, [e](usage::ledger& ledger) { ledger.record(e); });
            }
            co_return outcome;
        }

        std::reference_wrapper<services> s_;
    };
};

auto progress_note(const jobs::progress& p) -> mcp::notification {
    return {.method = "notifications/progress",
            .params = json::object({{"progress", static_cast<std::int64_t>(p.done)}, {"total", static_cast<std::int64_t>(p.total)}, {"message", p.stage}})};
}

} // namespace tools
