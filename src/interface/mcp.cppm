export module mcp;
import std;
import constants;
export import utility;
import json;
import coroutine;
import http;
import principal;

export namespace mcp {
inline constexpr std::array<std::string_view, 3> protocol_versions = {"2025-06-18", "2025-03-26", "2024-11-05"};
inline constexpr std::string_view protocol_version = protocol_versions[0];

inline auto supported(std::string_view version) -> bool { return std::ranges::contains(protocol_versions, version); }

namespace code {
inline constexpr std::int32_t parse_error = -32700;
inline constexpr std::int32_t invalid_request = -32600;
inline constexpr std::int32_t method_not_found = -32601;
inline constexpr std::int32_t invalid_params = -32602;
inline constexpr std::int32_t internal_error = -32603;
inline constexpr std::int32_t request_cancelled = -32800;
}

using key = std::variant<std::int64_t, std::string>;

struct request {
    std::string jsonrpc;
    std::string method;
    std::optional<key> id{};
    std::optional<json::value> params{};
};

struct error {
    json::required<std::int64_t, "code"> code;
    json::required<std::string, "message"> message;
};

struct response {
    json::required<std::string_view, "jsonrpc"> version{"2.0"};
    json::optional<key, "id"> id{};
    json::optional<json::value, "result"> result{};
    json::optional<mcp::error, "error"> error{};
};

inline auto response_failed(std::string_view text, std::string_view expected_id) -> std::optional<bool> {
    using id_view = std::variant<std::int64_t, std::string_view>;
    struct response_fields {
        json::required<id_view, decltype(response::id)::name> id;
        json::optional<json::view, decltype(response::result)::name> result;
        json::optional<json::view, decltype(response::error)::name> error;
    };
    struct result_fields {
        json::optional<bool, "isError"> failed;
    };
    const json::document document{text};
    auto response = json::read<response_fields>(document.root());
    if (!response)
        return {};
    const auto matches = std::visit(
        [&](const auto& id) {
            if constexpr (std::is_same_v<std::decay_t<decltype(id)>, std::string_view>)
                return expected_id.starts_with("s:") && expected_id.substr(2) == id;
            else {
                char digits[24];
                const auto end = std::to_chars(digits, digits + sizeof(digits), id).ptr;
                return expected_id.starts_with("n:") && expected_id.substr(2) == std::string_view{digits, end};
            }
        },
        response->id.value);
    if (!matches)
        return {};
    if (response->error.value)
        return true;
    if (response->result.value)
        if (auto result = json::read<result_fields>(*response->result.value))
            return result->failed.value.value_or(false);
    return false;
}

struct notification {
    std::string jsonrpc = "2.0";
    std::string method;
    json::value params;
};

inline auto key_text(const key& k) -> std::string {
    return std::visit(
        [](const auto& v) {
            if constexpr (std::is_same_v<std::decay_t<decltype(v)>, std::string>)
                return "s:" + v;
            else
                return "n:" + std::to_string(v);
        },
        k);
}

inline auto param_text(const request& r, std::string_view name) -> std::optional<std::string> {
    if (!r.params)
        return std::nullopt;
    const auto params = r.params->to_object();
    if (!params)
        return std::nullopt;
    const auto field = params->get(name);
    if (!field)
        return std::nullopt;
    if (auto text = field->to_string())
        return std::string{*text};
    return std::nullopt;
}

enum class rpc_method : std::uint8_t { initialize, ping, tools_list, tools_call, cancelled, progress, unknown };

constexpr auto parse_method(std::string_view m) noexcept -> rpc_method {
    if (m == "initialize")
        return rpc_method::initialize;
    if (m == "ping")
        return rpc_method::ping;
    if (m == "tools/list")
        return rpc_method::tools_list;
    if (m == "tools/call")
        return rpc_method::tools_call;
    if (m == "notifications/cancelled")
        return rpc_method::cancelled;
    if (m == "notifications/progress")
        return rpc_method::progress;
    return rpc_method::unknown;
}

inline auto cancelled_request(const request& r) -> std::optional<key> {
    if (parse_method(r.method) != rpc_method::cancelled || !r.params)
        return std::nullopt;
    auto params = r.params->to_object();
    if (!params)
        return std::nullopt;
    auto id = params->get("requestId");
    if (!id)
        return std::nullopt;
    if (auto n = id->to_int64())
        return key{*n};
    if (auto t = id->to_string())
        return key{*t};
    return std::nullopt;
}

struct session_key {
    std::string principal{}, project{}, id{};
    auto operator<=>(const session_key&) const -> std::strong_ordering = default;
};

struct call_context {
    std::string project{}, agent{}, parent{}, operation{};
    std::string worldline{};
    std::optional<std::int64_t> revision{};
    std::string prompt{};
    bool structured = false;
    session_key session{};
    std::string request{};
};

class notifier {
public:
    notifier() = default;
    explicit notifier(web::event_stream& stream) : stream_(stream) {}

    auto tagged(std::optional<json::value> token) const -> notifier {
        notifier out;
        if (token) {
            out.stream_ = stream_;
            out.token_ = std::move(token);
        }
        return out;
    }

    void operator()(const notification& n) {
        if (!stream_)
            return;
        auto sent = n;
        if (token_)
            if (auto o = n.params.to_object()) {
                json::object p;
                const bool progress = parse_method(n.method) == rpc_method::progress;
                for (auto& [key, value] : *o)
                    if (!progress || key != "total")
                        p[key] = value;
                if (progress)
                    p["progress"] = ++progress_;
                p["progressToken"] = *token_;
                sent.params = p;
            }
        stream_->get().message([&](auto& sink) { json::write_to(sink, sent); });
    }

private:
    std::optional<std::reference_wrapper<web::event_stream>> stream_{};
    std::optional<json::value> token_;
    std::int64_t progress_{};
};

struct tool_annotations {
    std::optional<bool> read_only_hint{};
    std::optional<bool> destructive_hint{};
    std::optional<bool> idempotent_hint{};
    std::optional<bool> open_world_hint{};
    std::optional<std::string_view> title{};
};

struct tool {
    std::string name;
    std::string description;
    json::value input_schema;
    std::optional<tool_annotations> annotations{};
};

struct block {
    std::string type = "text";
    std::string text;
};

struct tool_result {
    std::vector<block> content;
    bool is_error = false;
    std::optional<json::value> structured_content{};
};

struct call_params {
    std::string name;
    std::optional<json::value> arguments{};
};

struct tool_outcome {
    std::string text;
    bool error = false;
    std::optional<json::value> data{};
    bool structured = false;
};

inline auto progress_token(const request&) -> std::optional<json::value> { return std::nullopt; }

template <class element_type>
concept toolset = requires(element_type& t, std::string_view name, json::value args, notifier& out, const principals::actor& who) {
    { t.list(call_context{}) } -> std::convertible_to<std::vector<tool>>;
    { t.call(name, std::move(args), out, who, call_context{}) } -> std::same_as<coroutine::task<tool_outcome>>;
};

class inflight {
public:
    struct request_key {
        session_key session;
        key id;
        auto operator<=>(const request_key&) const -> std::strong_ordering = default;
    };

private:
    using requests = std::map<request_key, std::shared_ptr<coroutine::stop_source>>;
    std::mutex mutex_;
    requests requests_;

public:
    class registration {
    public:
        registration(inflight& owner, request_key id, coroutine::stop_token parent) : owner_(owner) {
            std::unique_lock lock(owner_.mutex_);
            auto [entry, inserted] = owner_.requests_.try_emplace(std::move(id), std::make_shared<coroutine::stop_source>());
            if (inserted) {
                entry_ = entry;
                lock.unlock();
                link_.emplace(parent, forward{entry->second});
            }
        }
        registration(const registration&) = delete;
        ~registration() {
            if (entry_) {
                std::lock_guard lock(owner_.mutex_);
                owner_.requests_.erase(*entry_);
            }
        }
        auto token() const -> std::optional<coroutine::stop_token> {
            if (entry_)
                return (*entry_)->second->get_token();
            return {};
        }

    private:
        struct forward {
            std::shared_ptr<coroutine::stop_source> source;
            void operator()() const noexcept { source->request_stop(); }
        };
        std::optional<execution::stop_callback_for_t<coroutine::stop_token, forward>> link_;
        inflight& owner_;
        std::optional<requests::iterator> entry_;
    };

    void close(const session_key& session) {
        std::vector<std::shared_ptr<coroutine::stop_source>> pending;
        {
            std::lock_guard lock(mutex_);
            for (const auto& [request, source] : requests_)
                if (request.session == session)
                    pending.push_back(source);
        }
        for (const auto& source : pending)
            source->request_stop();
    }

    void cancel(const request_key& id) {
        std::shared_ptr<coroutine::stop_source> source;
        {
            std::lock_guard lock(mutex_);
            if (auto it = requests_.find(id); it != requests_.end())
                source = it->second;
        }
        if (source)
            source->request_stop();
    }
};

template <toolset tools_type> class server {
public:
    tools_type tools;

    server(inflight& active, std::string name, std::string version, tools_type t, std::string instructions = {})
        : tools(std::move(t)), active_(active), name_(std::move(name)), version_(std::move(version)), instructions_(std::move(instructions)) {}

    void close(const session_key& session) { active_.close(session); }

    auto handle(const request& req, notifier& out, const principals::actor& who, std::string_view session, call_context context = {})
        -> coroutine::task<std::optional<response>> {
        context.session = {principals::identity_key(who), context.project, std::string{session}};
        auto scoped = [&](const key& id) -> inflight::request_key { return {context.session, id}; };
        if (!req.id) {
            if (auto target = cancelled_request(req); target && !session.empty())
                active_.cancel(scoped(*target));
            co_return std::nullopt;
        }
        std::optional<response> answer;
        try {
            switch (parse_method(req.method)) {
            case rpc_method::initialize:
                answer = reply(*req.id, initialize(req));
                break;
            case rpc_method::ping:
                answer = reply(*req.id, json::object{});
                break;
            case rpc_method::tools_list: {
                auto list_ctx = context;
                if (list_ctx.project.empty())
                    list_ctx.project = param_text(req, "project").value_or(std::string{});
                if (list_ctx.parent.empty())
                    list_ctx.parent = param_text(req, "parent").value_or(std::string{});
                answer = reply(*req.id, json::object({{"tools", json::to_value<json::camel_case>(tools.list(std::move(list_ctx)))}}));
                break;
            }
            case rpc_method::tools_call:
                break;
            case rpc_method::cancelled:
            case rpc_method::progress:
            case rpc_method::unknown:
                answer = fail(*req.id, code::method_not_found, "method not found: " + req.method);
                break;
            }
        } catch (const std::exception& e) {
            answer = fail(*req.id, code::internal_error, e.what());
        }
        if (answer)
            co_return answer;

        auto params = json::from_value<call_params>(req.params.value_or(json::object{}));
        if (!params)
            co_return fail(*req.id, code::invalid_params, params.error().what());
        auto progress = out.tagged(progress_token(req));

        const auto id = *req.id;
        std::optional<inflight::registration> guard;
        auto token = co_await coroutine::current_token;
        if (!session.empty()) {
            auto registered = guard.emplace(active_, scoped(id), token).token();
            if (!registered)
                co_return fail(id, code::invalid_request, "request id already in use");
            token = *registered;
        }

        try {
            auto outcome = co_await coroutine::under(token, tools.call(params->name, params->arguments.value_or(json::object{}), progress, who, context));
            if (!outcome)
                co_return fail(id, code::request_cancelled, "request cancelled");
            co_return reply(id, json::to_value<json::camel_case>(
                                    tool_result{.content = {block{.text = std::move(outcome->text)}},
                                                .is_error = outcome->error,
                                                .structured_content = (context.structured || outcome->structured) ? std::move(outcome->data) : std::nullopt}));
        } catch (const std::exception& e) {
            co_return fail(id, code::internal_error, std::format("tool '{}' failed: {}", params->name, e.what()));
        }
    }

private:
    auto initialize(const request& req) const -> json::value {
        std::string version{protocol_version};
        if (auto requested = param_text(req, "protocolVersion"); requested && supported(*requested))
            version = std::move(*requested);
        auto out = json::object({
            {"protocolVersion", version},
            {"capabilities", json::object({{"tools", json::object({{"listChanged", false}})}})},
            {"serverInfo", json::object({{"name", name_}, {"version", version_}})},
        });
        if (!instructions_.empty())
            out["instructions"] = instructions_;
        return out;
    }

    static auto reply(const key& id, json::value result) -> response { return {.id = {id}, .result = {std::move(result)}}; }
    static auto fail(const key& id, std::int32_t code, std::string message) -> response {
        return {.id = {id}, .error = {mcp::error{{code}, {std::move(message)}}}};
    }

    inflight& active_;
    std::string name_;
    std::string version_;
    std::string instructions_;
};
}
