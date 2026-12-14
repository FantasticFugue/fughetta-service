module front;
import std;
import json;
import coroutine;
import async;
import meta;
import http;
import configuration;
import tools;
import principal;
import content;
import cas;
import process;
import durability;

namespace front {
enum class access : std::uint8_t { open = 0, member = 1, owner = 2, host = 3 };

template <web::verb method_type, meta::fixed_string pattern_type, access need_type = access::owner> struct endpoint {
    static constexpr web::verb method = method_type;
    static constexpr access need = need_type;
    using path = web::path<pattern_type>;
    using params = typename path::values;
};

template <class element_type> auto ok(const element_type& value, http::status status = 200) -> web::reply {
    std::string text;
    json::write_to(text, value);
    return web::json_reply(status, std::move(text));
}

namespace api {
struct get_config : endpoint<web::verb::get, "/api/v1/config", access::member> {
    static auto handle(const context& c, params, const web::target&, web::request_body&) -> coroutine::task<web::reply> {
        co_return encoded_reply(200, *c.services.config.current());
    }
};

struct get_server : endpoint<web::verb::get, "/api/v1/config/server"> {
    static auto handle(const context& c, params, const web::target&, web::request_body&) -> coroutine::task<web::reply> {
        co_return encoded_reply(200, c.services.config.current()->server);
    }
};

struct put_server : endpoint<web::verb::put, "/api/v1/config/server"> {
    static auto handle(const context& c, params, const web::target&, web::request_body& body) -> coroutine::task<web::reply> {
        auto next = read_json<config::server, json::defaults, json::strict>(std::move(body));
        if (!next)
            co_return error(400, next.error().what(), "invalid_argument");
        co_await io::blocking(c.io, c.services.disk_pool, [&] {
            c.services.config.edit([&](config::store& st) {
                const auto cur = st.current();
                auto merged = std::move(*next);
                if (merged.auth.gateway != cur->server.auth.gateway || (merged.auth.hosted() && merged.auth.workspace != cur->server.auth.workspace))
                    throw std::invalid_argument("server.auth.gateway and server.auth.workspace must stay as fughetta-service login set them");
                if (c.accept_auth)
                    c.accept_auth->get()(merged.auth);
                st.put_server(std::move(merged), c.expected_revision.value_or(cur->revisions.server));
            });
        });
        co_return encoded_reply(200, c.services.config.current()->server);
    }
};

struct get_metrics : endpoint<web::verb::get, "/api/v1/metrics"> {
    static auto handle(const context& c, params, const web::target& target, web::request_body&) -> coroutine::task<web::reply> {
        const auto storage = target.number("storage", 0, 1);
        const auto config = c.services.config.current();
        metrics::report result;
        co_await io::blocking(c.io, c.services.disk_pool, [&] {
            result = c.services.registry.statistics(config->limits);
            result.workers = c.services.disk_pool.statistics();
            result.process = native_process::observe();
            if (storage && !c.services.storage_root.empty()) {
                std::error_code error;
                const auto root = std::filesystem::weakly_canonical(c.services.storage_root, error);
                result.storage = error ? durability::storage_sample{} : durability::storage_usage(root);
            }
        });
        co_return encoded_reply(200, result);
    }
};

struct get_limits : endpoint<web::verb::get, "/api/v1/config/limits", access::member> {
    static auto handle(const context& c, params, const web::target&, web::request_body&) -> coroutine::task<web::reply> {
        co_return encoded_reply(200, c.services.config.current()->limits);
    }
};

struct put_limits : endpoint<web::verb::put, "/api/v1/config/limits"> {
    static auto handle(const context& c, params, const web::target&, web::request_body& body) -> coroutine::task<web::reply> {
        auto next = read_json<config::limits, json::defaults, json::strict>(std::move(body));
        if (!next)
            co_return error(400, next.error().what(), "invalid_argument");
        const auto current = c.services.config.current();
#ifdef FUGHETTA_LIMITS
        if (current->server.auth.hosted() && c.who->get().role != principals::role::host &&
            (current->limits.max_projects != next->max_projects || current->limits.max_workspace_bytes != next->max_workspace_bytes ||
             current->limits.max_project_bytes != next->max_project_bytes || current->limits.max_tool_calls_per_minute != next->max_tool_calls_per_minute ||
             current->limits.max_compiler_runs_per_minute != next->max_compiler_runs_per_minute))
            co_return error(403, "only the host may change workspace quotas", "forbidden");
#endif
        co_await io::blocking(c.io, c.services.disk_pool, [&] {
            c.services.config.edit([&](config::store& st) { st.put_limits(std::move(*next), c.expected_revision.value_or(current->revisions.limits)); });
        });
        co_return encoded_reply(200, c.services.config.current()->limits);
    }
};

struct list_projects : endpoint<web::verb::get, "/api/v1/projects", access::member> {
    static auto handle(const context& c, params, const web::target&, web::request_body&) -> coroutine::task<web::reply> {
        std::vector<std::string> out;
        for (const auto& [name, _] : c.services.config.current()->projects)
            out.push_back(name);
        co_return ok(out);
    }
};

struct get_project : endpoint<web::verb::get, "/api/v1/projects/{project}", access::member> {
    static auto handle(const context& c, params p, const web::target&, web::request_body&) -> coroutine::task<web::reply> {
        const auto& project = p[0];
        config::check_name("project", project);
        const auto doc = c.services.config.current();
        const auto found = doc->find(project);
        if (!found)
            co_return error(404, "unknown project", "not_found");
        co_return encoded_reply(200, found->get());
    }
};

struct put_project : endpoint<web::verb::put, "/api/v1/projects/{project}", access::member> {
    static auto handle(const context& c, params p, const web::target&, web::request_body& body) -> coroutine::task<web::reply> {
        const auto& project = p[0];
        config::check_name("project", project);
        auto next = read_json<config::settings, json::defaults, json::strict>(std::move(body));
        if (!next)
            co_return error(400, next.error().what(), "invalid_argument");
        co_await io::blocking(c.io, c.services.disk_pool, [&] {
            c.services.config.edit([&](config::store& st) {
                st.put_project(project, std::move(*next), c.expected_revision.value_or(config::revision_of(*st.current(), project)));
            });
        });
        co_return encoded_reply(200, c.services.config.current()->find(project)->get());
    }
};

struct delete_project : endpoint<web::verb::delete_, "/api/v1/projects/{project}"> {
    static auto handle(const context& c, params p, const web::target&, web::request_body&) -> coroutine::task<web::reply> {
        const auto& project = p[0];
        config::check_name("project", project);
        co_await io::blocking(c.io, c.services.disk_pool, [&] {
            c.services.config.edit([&](config::store& st) { st.remove_project(project); });
            c.services.registry.workspaces.erase_project(c.services.storage_root / "views" / project);
        });
        co_return reply_json(200, R"({"deleted":true})");
    }
};

struct get_agents : endpoint<web::verb::get, "/api/v1/projects/{project}/agents", access::member> {
    static auto handle(const context& c, params p, const web::target&, web::request_body&) -> coroutine::task<web::reply> {
        const auto& project = p[0];
        if (!c.services.config.current()->find(project))
            co_return error(404, std::format("unknown project '{}'", project), "not_found");
        co_return ok(co_await tools::agents_of(c.services, std::string{project}));
    }
};

struct get_object : endpoint<web::verb::get, "/api/v1/objects/{digest}", access::member> {
    static auto handle(const context& c, params p, const web::target&, web::request_body&) -> coroutine::task<web::reply> {
        if (!content::is_hash(p[0]))
            co_return error(400, "objects are named by their SHA-256 digest", "invalid_argument");
        auto bytes = co_await io::blocking(c.io, c.services.disk_pool,
                                           [&c, digest = content::hash{p[0]}] { return c.services.registry.objects(c.services.storage_root).load(digest); });
        if (!bytes)
            co_return error(404, std::format("no object {}", p[0]), "not_found");
        co_return web::reply{.head = {.status = 200, .fields = {{"content-type", "application/octet-stream"}, {"cache-control", "immutable"}}},
                             .body = std::move(bytes)};
    }
};

struct put_object : endpoint<web::verb::put, "/api/v1/objects/{digest}", access::member> {
    static auto handle(const context& c, params p, const web::target&, web::request_body& body) -> coroutine::task<web::reply> {
        const auto stored = co_await io::blocking(c.io, c.services.disk_pool, [&c, digest = content::hash{p[0]}, chunks = body.chunks()] {
            content::sha256 hash;
            for (const auto chunk : chunks)
                hash.update(chunk);
            if (content::to_hex(hash.finish()) != digest)
                return false;
            c.services.registry.objects(c.services.storage_root).save(digest, chunks);
            return true;
        });
        if (!stored)
            co_return error(400, "the body does not have the digest it is stored under", "invalid_argument");
        co_return web::reply{.head = {.status = 204, .fields = {}}};
    }
};

struct get_me : endpoint<web::verb::get, "/api/v1/me", access::member> {
    static auto handle(const context& c, params, const web::target&, web::request_body&) -> coroutine::task<web::reply> {
        co_return ok(me_view{.issuer = c.who->get().issuer, .user = c.who->get().user, .caller = c.who->get().caller, .role = c.who->get().role});
    }
};
}

template <class... endpoints_type> struct routes {
    static auto handle(const context& c, web::verb method, const web::target& t, web::request_body body) -> coroutine::task<web::reply> {
        std::optional<coroutine::task<web::reply>> matched;
        std::optional<web::reply> refused;
        std::string allow;

        auto try_one = [&]<class endpoint_type>() -> bool {
            auto p = endpoint_type::path::match(t.path);
            if (!p)
                return false;
            if (endpoint_type::method != method) {
                if (!allow.empty())
                    allow += ", ";
                allow += web::verb_name(endpoint_type::method);
                return false;
            }
            if (auto r = denied<endpoint_type>(c.who)) {
                refused = std::move(*r);
                return true;
            }
            matched.emplace(endpoint_type::handle(c, std::move(*p), t, body));
            return true;
        };

        (void)(try_one.template operator()<endpoints_type>() || ...);

        if (refused)
            co_return std::move(*refused);
        if (!matched) {
            if (!allow.empty()) {
                auto r = error(405, std::format("method {} not allowed", web::verb_name(method)), "method_not_allowed");
                r.head.fields.push_back({"allow", std::move(allow)});
                co_return r;
            }
            co_return error(404, "not found", "not_found");
        }

        try {
            co_return co_await std::move(*matched);
        } catch (const config::not_found& e) {
            co_return error(404, e.what(), "not_found");
        } catch (const config::revision_conflict& e) {
            co_return error(409, e.what(), "conflict");
        } catch (const tools::tool_error& e) {
            switch (e.code) {
            case tools::error_code::not_found:
                co_return error(404, e.what(), e.code_name());
            case tools::error_code::conflict:
                co_return error(409, e.what(), e.code_name());
            default:
                co_return error(400, e.what(), e.code_name());
            }
        } catch (const std::invalid_argument& e) {
            co_return error(400, e.what(), "invalid_argument");
        } catch (const std::exception& e) {
            co_return error(500, e.what(), "internal_error");
        }
    }

private:
    template <class endpoint_type> static auto denied(std::optional<std::reference_wrapper<const principals::actor>> who) -> std::optional<web::reply> {
        if constexpr (endpoint_type::need == access::open)
            return std::nullopt;
        if (!who)
            return unauthorized("send a bearer token");
        if (principals::rank(who->get().role) < static_cast<std::int32_t>(endpoint_type::need))
            return error(403, endpoint_type::need == access::host ? "only the host may do this" : "only an owner may do this", "forbidden");
        return std::nullopt;
    }
};

using admin_api = routes<api::get_config, api::get_server, api::put_server, api::get_metrics, api::get_limits, api::put_limits, api::list_projects,
                         api::get_project, api::put_project, api::delete_project, api::get_agents, api::get_object, api::put_object, api::get_me>;

auto route(const context& ctx, web::verb method, const web::target& target, web::request_body body) -> coroutine::task<web::reply> {
    return admin_api::handle(ctx, method, target, std::move(body));
}
}
