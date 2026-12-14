export module front;
import std;
import constants;
import native;
import json;
import coroutine;
import async;
import http;
import mcp;
import configuration;
import tools;
import principal;
import bearer;
import gateway;
import content;
import codec;
import number;
import utility;

export namespace front {
struct me_view {
    std::string issuer, user, caller;
    principals::role role{};
};

struct context {
    native::scheduler& io;
    tools::services& services;
    std::optional<std::reference_wrapper<const principals::actor>> who{};
    std::optional<std::reference_wrapper<void(const config::auth&)>> accept_auth{};
    std::optional<std::uint64_t> expected_revision{};
};

inline auto reply_json(http::status status, std::string body) -> web::reply {
    auto r = web::json_reply(status, std::move(body));
    r.head.fields.push_back({"cache-control", "no-store"});
    return r;
}

template <class data_type, class... options_type> auto read_json(web::request_body body) -> json::result<data_type> {
    if (auto input = body.padded(); !input.empty())
        return json::read_padded<data_type, options_type...>(input);
    return json::read<data_type, options_type...>(body.text());
}

template <class data_type> auto encoded_reply(http::status status, const data_type& item) -> web::reply {
    std::string text;
    json::write_to(text, item);
    return reply_json(status, std::move(text));
}

inline auto error(http::status status, std::string message, std::string_view code = {}) -> web::reply {
    json::object body{{"error", std::move(message)}};
    if (!code.empty())
        body["code"] = std::string{code};
    return encoded_reply(status, body);
}

inline auto constant_time_equal(std::string_view a, std::string_view b) -> bool {
    if (a.size() != b.size())
        return false;
    unsigned char diff = 0;
    for (const auto [left, right] : std::views::zip(a, b))
        diff |= static_cast<unsigned char>(left ^ right);
    return diff == 0;
}

inline auto unauthorized(std::string message) -> web::reply {
    auto r = error(401, std::move(message), "unauthorized");
    r.head.fields.push_back({"www-authenticate", "Bearer"});
    return r;
}

namespace signin {
struct tokens {
    static constexpr std::string_view name = "tokens";
    static constexpr bool mints = true;

    static void accept(const config::auth& auth) {
        if (auth.hosted())
            throw std::invalid_argument("server.auth.gateway must be unset: this build accepts access tokens only (FUGHETTA_ACCESS=tokens)");
    }

    static auto authenticate(const config::auth& auth, const http::request& head, std::optional<principals::actor>& out) -> std::optional<web::reply> {
        const auto header = web::header(head, "authorization");
        const auto token = header ? bearer::read(*header) : std::nullopt;
        if (!token)
            return unauthorized("missing bearer token");
        const auto digest = bearer::hash(*token);
        for (const auto& entry : auth.tokens) {
            if (constant_time_equal(entry.hash, digest)) {
                principals::actor actor;
                actor.issuer = "local";
                actor.user = entry.name;
                actor.caller = entry.name;
                actor.role = entry.role == config::token_role::owner ? principals::role::owner : principals::role::member;
                out = std::move(actor);
                return std::nullopt;
            }
        }
        return unauthorized("unknown bearer token");
    }
};

struct oauth {
    static constexpr std::string_view name = "oauth";
    static constexpr bool mints = false;

    static auto keys() -> gateway::verifier& {
        static gateway::verifier shared;
        return shared;
    }

    static void accept(const config::auth& auth) {
        if (!auth.hosted())
            throw std::invalid_argument("server.auth.gateway must be set: run fughetta-service login (FUGHETTA_ACCESS=oauth)");
    }

    static auto authenticate(const config::auth& auth, const http::request& head, std::optional<principals::actor>& out) -> std::optional<web::reply> {
        const auto header = web::header(head, "authorization");
        const auto token = header ? bearer::read(*header) : std::nullopt;
        if (!auth.gateway || !token)
            return unauthorized("send the token the gateway signed");
        const bool repeatable = head.method == http::method::GET || head.method == http::method::HEAD || head.method == http::method::OPTIONS;
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        auto stated = keys().verify(*token, *auth.gateway, auth.workspace, repeatable, now);
        if (!stated) {
            if (stated.error() == gateway::refusal::unknown_key)
                keys().request_refresh();
            return unauthorized(std::string{gateway::describe(stated.error())});
        }
        const auto role = principals::parse_role(stated->role);
        if (role != principals::role::member && role != principals::role::owner)
            return unauthorized("the gateway token names no workspace role");
        principals::actor actor;
        actor.issuer = stated->iss;
        actor.user = stated->sub;
        actor.caller = stated->caller;
        actor.role = *role;
        actor.email = stated->email.value_or("");
        actor.client = stated->client;
        out = std::move(actor);
        return std::nullopt;
    }
};

template <class element_type>
concept policy = requires(const config::auth& auth, const http::request& head, std::optional<principals::actor>& out) {
    { element_type::name } -> std::convertible_to<std::string_view>;
    { element_type::mints } -> std::convertible_to<bool>;
    element_type::accept(auth);
    { element_type::authenticate(auth, head, out) } -> std::same_as<std::optional<web::reply>>;
};
}

auto route(const context& ctx, web::verb method, const web::target& target, web::request_body body) -> coroutine::task<web::reply>;

template <class socket_type, signin::policy access_type> class server {
public:
    using socket = socket_type;
    using toolset = tools::standard::bound;

    server(context ctx, mcp::inflight& active, std::chrono::milliseconds heartbeat = constants::mcp_heartbeat)
        : ctx_(ctx), heartbeat_(heartbeat), mcp_{active, std::string{constants::mcp_server_name}, "0.1.0", toolset{ctx.services}, std::string{tools::guidance}},
          project_{active, "Fughetta project", "0.1.0", toolset{ctx.services}, std::string{tools::guidance}} {}

    auto serve(socket peer) -> coroutine::task<> {
        web::stream<socket> transport{peer};
        http::v1::server<web::stream<socket>> conn{transport};
        try {
            while (!conn.should_close()) {
                auto in = co_await http::coroutine::receive(conn);
                const auto doc = ctx_.services.config.current();
                const auto t = web::target::parse(in.head.target);
                const auto origin = web::header(in.head, "origin");
                const bool allowed = !origin || std::ranges::contains(doc->server.allowed_origins, *origin);
                const auto method = web::parse_verb(in.head.method.token());
                const std::string_view endpoint{t.path};
                const bool mcp_endpoint = endpoint == "/mcp" || (endpoint.starts_with("/mcp/p/") && config::valid_name(endpoint.substr(7)));
                const bool health = method == web::verb::get && t.path == "/healthz";
                const bool preflight = method == web::verb::options && origin;

                web::request_body body;
                const bool keep = allowed && (method == web::verb::put || (mcp_endpoint && method == web::verb::post));
                if (auto overflow = co_await read_body(in, body, doc->server.max_request_bytes, keep, endpoint)) {
                    auto r = std::move(*overflow);
                    r.head.fields.push_back({"connection", "close"});
                    co_await web::respond(conn, std::move(in.token), std::move(r.head), std::move(r.body));
                    break;
                }
                if (!allowed) {
                    auto r = error(403, std::format("origin '{}' is not allowed", *origin));
                    co_await web::respond(conn, std::move(in.token), std::move(r.head), std::move(r.body));
                    continue;
                }

                std::optional<principals::actor> who;
                std::optional<web::reply> refused;
                if (!health && !preflight)
                    refused = access_type::authenticate(doc->server.auth, in.head, who);

                auto c = ctx_;
                if (who)
                    c.who = *who;
                c.accept_auth = access_type::accept;
                c.expected_revision = expected_revision(in.head);

                web::reply r;
                if (refused) {
                    r = std::move(*refused);
                } else if (preflight) {
                    r = preflight_reply();
                } else if (health) {
                    r = reply_json(200, R"({"status":"ok","lifecycle":"ready"})");
                } else if (t.path == "/api/v1/events" && method == web::verb::get) {
                    http::response head{.status = 200,
                                        .fields = {{"content-type", "text/event-stream"},
                                                   {"cache-control", "no-store, no-transform"},
                                                   {"x-accel-buffering", "no"},
                                                   {"connection", "close"}}};
                    allow_origin(head, origin);
                    co_await web::respond(conn, std::move(in.token), std::move(head), "event: reset\ndata: {\"changes\":0}\n\n");
                    break;
                } else if (mcp_endpoint) {
                    auto answer = co_await mcp_reply(conn, in, body, origin, c, method, endpoint);
                    if (!answer)
                        continue;
                    r = std::move(*answer);
                } else {
                    r = co_await route(c, method, t, std::move(body));
                }

                allow_origin(r.head, origin);
                co_await web::respond(conn, std::move(in.token), std::move(r.head), std::move(r.body));
            }
            co_return;
        } catch (const std::exception&) {
            co_return;
        } catch (const http::stopped&) {
        }
        co_await coroutine::stop;
    }

private:
    static auto read_body(auto& in, web::request_body& body, std::size_t limit, bool keep, std::string_view endpoint)
        -> coroutine::task<std::optional<web::reply>> {
        if (in.body.consumed())
            co_return std::nullopt;
        try {
            if (!keep) {
                co_await web::consume_body(in.body, limit, [](std::string_view, bool) {});
                co_return std::nullopt;
            }
            const auto contiguous =
                endpoint.starts_with("/api/v1/objects/") ? 0 : util::parse_number<std::size_t>(web::header(in.head, "content-length").value_or("")).value_or(0);
            co_await body.read(in.body, limit, contiguous);
        } catch (const std::length_error&) {
            co_return error(413, std::format("request larger than {} bytes", limit));
        } catch (const std::bad_alloc&) {
            co_return error(503, "request buffers exhausted");
        }
        co_return std::nullopt;
    }

    static auto expected_revision(const http::request& head) -> std::optional<std::uint64_t> {
        auto match = web::header(head, "if-match");
        if (!match)
            return std::nullopt;
        auto tag = *match;
        if (tag.size() >= 2 && tag.front() == '"' && tag.back() == '"')
            tag = tag.substr(1, tag.size() - 2);
        return util::parse_number<std::uint64_t>(tag);
    }

    static auto preflight_reply() -> web::reply {
        return {
            .head = {.status = 204,
                     .fields = {{"access-control-allow-methods", "GET, PUT, POST, DELETE, OPTIONS"},
                                {"access-control-allow-headers", "authorization, content-type, accept, mcp-protocol-version, mcp-session-id, last-event-id"},
                                {"access-control-max-age", "600"}}}};
    }

    void close_session(const context& c, std::string_view endpoint, std::string_view id) {
        const principals::actor local{.issuer = "local", .user = "local", .caller = "local", .role = principals::role::owner};
        const mcp::session_key session{principals::identity_key(c.who ? c.who->get() : local),
                                       endpoint.starts_with("/mcp/p/") ? std::string{endpoint.substr(7)} : std::string{}, std::string{id}};
        mcp_.close(session);
        c.services.registry.agents.close(session, [&](std::string_view observer) { c.services.registry.forget(observer); });
    }

    auto mcp_reply(http::v1::server<web::stream<socket>>& conn, auto& in, web::request_body& body, std::optional<std::string_view> origin, const context& c,
                   web::verb method, std::string_view endpoint) -> coroutine::task<std::optional<web::reply>> {
        if (method == web::verb::delete_) {
            if (const auto id = web::header(in.head, "mcp-session-id"); id && !id->empty())
                close_session(c, endpoint, *id);
            co_await c.services.written();
            co_return web::reply{.head = {.status = 204}};
        }
        if (method != web::verb::post) {
            auto r = error(405, "MCP takes POST; this server offers no GET stream");
            r.head.fields.push_back({"allow", "POST, DELETE"});
            co_return r;
        }
        co_return co_await handle_mcp(conn, in, body, origin, c.who, endpoint);
    }

    static void allow_origin(http::response& head, std::optional<std::string_view> origin) {
        if (origin) {
            head.fields.push_back({"access-control-allow-origin", std::string{*origin}});
            head.fields.push_back({"vary", "origin"});
        }
    }

    auto handle_mcp(http::v1::server<web::stream<socket>>& conn, auto& in, web::request_body& body, std::optional<std::string_view> origin,
                    std::optional<std::reference_wrapper<const principals::actor>> who, std::string_view endpoint)
        -> coroutine::task<std::optional<web::reply>> {
        auto parsed = read_json<mcp::request>(std::move(body));
        if (!parsed)
            co_return encoded_reply(200, mcp::response{.error = {mcp::error{mcp::code::parse_error, "parse error"}}});

        mcp::call_context call_ctx{};
        if (endpoint.starts_with("/mcp/p/"))
            call_ctx.project = std::string{endpoint.substr(7)};

        auto& handler = endpoint.starts_with("/mcp/p/") ? project_ : mcp_;
        principals::actor fallback{.issuer = "local", .user = "local", .caller = "local", .role = principals::role::owner};
        const auto& actor = who ? who->get() : fallback;
        const auto session = web::header(in.head, "mcp-session-id").value_or("");

        const auto accept = web::header(in.head, "accept");
        const bool wants_sse = accept && accept->find("text/event-stream") != std::string_view::npos &&
                               mcp::parse_method(parsed->method) == mcp::rpc_method::tools_call && parsed->id;

        if (!wants_sse) {
            mcp::notifier note{};
            auto out = co_await handler.handle(*parsed, note, actor, session, std::move(call_ctx));
            if (!out)
                co_return web::reply{.head = {.status = 202}};
            std::array<char, 4096> buffer;
            auto response = reply_json(200, {});
            std::string overflow;
            auto text = json::write_to(buffer, overflow, *out);
            if (parsed->method == "initialize" && out->result.value) {
                response.head.fields.push_back({"mcp-session-id", nodes::hex(nodes::random_bytes(16))});
                if (origin)
                    response.head.fields.push_back({"access-control-expose-headers", "mcp-session-id"});
            }
            allow_origin(response.head, origin);
            co_await web::respond(conn, std::move(in.token), std::move(response.head), text);
            co_return std::nullopt;
        }

        web::event_stream stream{ctx_.io};
        http::response head{.status = 200,
                            .fields = {{"content-type", "text/event-stream"},
                                       {"cache-control", "no-store, no-transform"},
                                       {"x-accel-buffering", "no"},
                                       {"transfer-encoding", "chunked"}}};
        allow_origin(head, origin);

        auto keepalive = [&]() -> coroutine::task<> {
            auto tok = co_await coroutine::current_token;
            while (!tok.stop_requested()) {
                co_await execution::schedule_after(ctx_.io, heartbeat_);
                if (!tok.stop_requested())
                    stream.push(": keepalive\n\n");
            }
        };
        auto produce = [&]() -> coroutine::task<> {
            struct finish {
                web::event_stream& stream;
                ~finish() { stream.close(); }
            } guard{stream};
            mcp::notifier note{stream};
            auto out = co_await handler.handle(*parsed, note, actor, session, std::move(call_ctx));
            if (out)
                stream.message([&](auto& sink) { json::write_to(sink, *out); });
        };
        auto run_sse = [&](coroutine::scope& children) -> coroutine::task<> {
            children.spawn(keepalive());
            children.spawn(produce());
            co_await web::respond_stream(conn, std::move(in.token), std::move(head), stream);
        };
        co_await coroutine::with_scope(std::move(run_sse));
        co_return std::nullopt;
    }

    context ctx_;
    std::chrono::milliseconds heartbeat_;
    mcp::server<toolset> mcp_;
    mcp::server<toolset> project_;
};
}
