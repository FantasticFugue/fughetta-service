export module server;
import argparse;
import std;
import constants;
import spdlog;
import bearer;
import environment;
import coroutine;
import async;
import native;
import signals;
import configuration;
import tools;
import front;
import mcp;
import deployment;
import durability;
import json;
import meta;
import storage;
import gateway;
import host;
import outbound;

namespace server_detail {
struct core_server {
    tools::services services;
    front::server<native::socket, deployment::access> endpoint;

    core_server(mcp::inflight& active, tools::services state)
        : services(std::move(state)), endpoint(front::context{.io = services.io, .services = services}, active) {}
};

auto default_config_path() -> std::filesystem::path { return "config.json"; }

auto load_or_create_store(const std::filesystem::path& path) -> config::store {
    if (!std::filesystem::exists(path)) {
        config::document d{};
        durability::durable_write(path, config::write(d));
    }
    return config::store{config::load(path), path};
}
}

namespace server_detail {
using namespace std::chrono_literals;

auto gateway_directory(const config::document& doc) -> std::filesystem::path { return std::filesystem::path{doc.server.storage} / "gateway"; }

auto read_text(const std::filesystem::path& path) -> std::optional<std::string> {
    std::ifstream in{path, std::ios::binary};
    if (!in)
        return std::nullopt;
    std::string text{std::istreambuf_iterator<char>{in}, {}};
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
        text.pop_back();
    return text;
}

auto form(std::initializer_list<std::pair<std::string_view, std::string_view>> fields) -> std::string {
    std::string out;
    for (const auto& [name, value] : fields) {
        if (!out.empty())
            out.push_back('&');
        bool key = true;
        for (const std::string_view part : {name, value}) {
            for (unsigned char c : part)
                if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
                    out.push_back(static_cast<char>(c));
                else
                    out += std::format("%{:02X}", c);
            if (std::exchange(key, false))
                out.push_back('=');
        }
    }
    return out;
}

auto instance_name() -> std::string {
    auto name = host::name();
    for (auto& c : name)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-')
            c = '-';
    if (name.size() > 64)
        name.resize(64);
    return name.empty() ? "core" : name;
}

struct device_grant {
    std::string device_code;
    std::string user_code;
    std::string verification_uri;
    std::int64_t expires_in = 600;
    std::int64_t interval = 5;
};

struct grant_reply {
    std::string access_token;
    std::string workspace_id;
    std::string error;
};

struct enrollment_request {
    std::string machine_key;
    std::uint16_t port = 0;
};

struct enrollment {
    std::string workspace_id;
    std::string hostname;
    std::string tunnel_token;
    std::string gateway;
};

constexpr std::string_view unapproved = "expected the code to be approved before it expires: run fughetta-service login again";

template <class element_type> auto parse_reply(const outbound::response& reply, std::string_view what) -> element_type {
    auto parsed = json::read<element_type, json::defaults>(reply.body);
    if (!parsed)
        throw std::runtime_error(std::format("expected a valid gateway {} reply: {}", what, parsed.error().what()));
    return std::move(*parsed);
}

auto enroll(native::scheduler io, execution::thread_pool& pool, std::string origin, std::string workspace, std::string machine_key, std::uint16_t port)
    -> coroutine::task<enrollment> {
    const auto form_fields =
        std::vector<std::pair<std::string, std::string>>{{"content-type", "application/x-www-form-urlencoded"}, {"accept", "application/json"}};
    auto started = co_await outbound::fetch(
        io, pool,
        {.method = "POST",
         .url = origin + "/oauth/device_authorization",
         .fields = form_fields,
         .body =
             form({{"client_id", "fughetta-service"}, {"workspace", workspace}, {"instance", instance_name()}, {"machine_digest", bearer::hash(machine_key)}})},
        30s);
    if (started.status != 200)
        throw std::runtime_error(
            std::format("expected the gateway to start signing in, check the workspace name: status {}: {}", started.status, started.body));
    const auto grant = parse_reply<device_grant>(started, "device authorization");
    console::print(std::format("To connect this machine, open {} and enter the code {}", grant.verification_uri, grant.user_code));

    auto interval = std::chrono::seconds{std::max<std::int64_t>(grant.interval, 1)};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{grant.expires_in};
    std::string ticket;
    while (ticket.empty()) {
        if (std::chrono::steady_clock::now() >= deadline)
            throw std::runtime_error(std::string{unapproved});
        co_await execution::schedule_after(io, interval);
        auto polled = co_await outbound::fetch(
            io, pool,
            {.method = "POST",
             .url = origin + "/oauth/token",
             .fields = form_fields,
             .body =
                 form({{"grant_type", "urn:ietf:params:oauth:grant-type:device_code"}, {"client_id", "fughetta-service"}, {"device_code", grant.device_code}})},
            30s);
        const auto reply = parse_reply<grant_reply>(polled, "token");
        if (polled.status == 200 && !reply.access_token.empty())
            ticket = reply.access_token;
        else if (reply.error == "slow_down")
            interval += 5s;
        else if (reply.error == "access_denied")
            throw std::runtime_error("expected the workspace owner to approve this machine");
        else if (reply.error == "expired_token")
            throw std::runtime_error(std::string{unapproved});
        else if (reply.error != "authorization_pending")
            throw std::runtime_error(std::format("expected the gateway to accept the sign-in: status {}: {}", polled.status, polled.body));
    }

    auto enrolled =
        co_await outbound::fetch(io, pool,
                                 {.method = "POST",
                                  .url = origin + "/oauth/device/core",
                                  .fields = {{"content-type", "application/json"}, {"accept", "application/json"}, {"authorization", "Bearer " + ticket}},
                                  .body = json::write(enrollment_request{.machine_key = machine_key, .port = port})},
                                 60s);
    if (enrolled.status != 200)
        throw std::runtime_error(std::format("expected the gateway to enroll this machine: status {}: {}", enrolled.status, enrolled.body));
    auto out = parse_reply<enrollment>(enrolled, "enrollment");
    if (out.workspace_id.empty() || out.tunnel_token.empty() || out.gateway.empty())
        throw std::runtime_error("expected a workspace ID, tunnel token and gateway in the enrollment reply");
    co_return out;
}

auto refresh_keys(native::scheduler io, execution::thread_pool& pool, std::string url) -> coroutine::task<> {
    auto& keys = front::signin::oauth::keys();
    std::optional<std::chrono::steady_clock::time_point> attempted;
    bool wanted = false;
    for (;; co_await execution::schedule_after(io, 5s)) {
        const auto now = std::chrono::steady_clock::now();
        wanted = keys.take_refresh() || wanted;
        const bool due = !attempted || ((wanted || !keys.loaded()) && now - *attempted >= 30s) || now - *attempted >= 10min;
        if (!due)
            continue;
        attempted = now;
        wanted = false;
        try {
            auto reply = co_await outbound::fetch(io, pool, {.url = url, .fields = {{"accept", "application/json"}}, .body = {}}, 15s);
            if (reply.status != 200)
                throw outbound::failure(std::format("expected HTTP status 200 from the gateway key set, got {}", reply.status));
            keys.replace(gateway::parse_keys(reply.body));
        } catch (const std::exception& e) {
            spdlog::warn("cannot load the gateway key set from {}: {}", url, e.what());
        }
    }
}

auto tunnel_command(const config::document& doc, std::string cloudflared, std::string token) -> io::command {
    const auto directory = gateway_directory(doc);
    auto env = host::child_environment();
    env["TUNNEL_TOKEN"] = std::move(token);
    return {.argv = {std::move(cloudflared), "tunnel", "--no-autoupdate", "run"},
            .cwd = directory,
            .env = std::move(env),
            .stdio = io::process_stdio::blocking,
            .inherit_standard_error = true,
            .standard_output = directory / "cloudflared.out",
            .kill_group_on_owner_exit = true};
}

auto run_tunnel(native::scheduler io, io::command command) -> coroutine::task<> {
    auto delay = 1s;
    for (;;) {
        const auto started = std::chrono::steady_clock::now();
        std::int32_t code = -1;
        try {
            auto process = io::spawn_process(io, command);
            process.close_input();
            code = co_await io::async_wait(process);
        } catch (const std::exception& e) {
            spdlog::error("cannot start cloudflared: {}", e.what());
        }
        if (std::chrono::steady_clock::now() - started > 60s)
            delay = 1s;
        spdlog::warn("cloudflared exited with code {}; starting it again in {} s", code, delay.count());
        co_await execution::schedule_after(io, delay);
        delay = std::min<std::chrono::seconds>(delay * 2, 60s);
    }
}
}

export auto run_login(int argc, char** argv) -> int {
    if (argc < 3 || argc > 4) {
        console::complain("Usage: fughetta-service login GATEWAY_URL WORKSPACE [config.json]");
        return 1;
    }
    std::string origin = argv[1];
    while (origin.ends_with('/'))
        origin.pop_back();
    const std::string workspace = argv[2];
    const std::filesystem::path cfg_path = argc == 4 ? std::filesystem::path{argv[3]} : server_detail::default_config_path();
    auto store = server_detail::load_or_create_store(cfg_path);
    const auto doc = store.current();
    const auto directory = server_detail::gateway_directory(*doc);
    std::filesystem::create_directories(directory);

    const auto key_path = directory / "machine-key";
    auto machine_key = server_detail::read_text(key_path).value_or("");
    if (machine_key.size() != 64) {
        machine_key = bearer::mint();
        durability::durable_private_write(key_path, machine_key);
    }

    cores::io_context<native::context> ctx{1};
    execution::thread_pool pool{1};
    std::optional<server_detail::enrollment> enrolled;
    std::exception_ptr failed;
    ctx.run([&](native::scheduler& io, std::size_t) -> coroutine::task<> {
        try {
            enrolled = co_await server_detail::enroll(io, pool, origin, workspace, machine_key, doc->server.http_port);
        } catch (...) {
            failed = std::current_exception();
        }
    });
    if (failed)
        std::rethrow_exception(failed);
    if (!enrolled)
        throw std::runtime_error("expected signing in to finish uninterrupted");

    durability::durable_private_write(directory / "tunnel-token", enrolled->tunnel_token);
    auto srv = doc->server;
    srv.auth.gateway = enrolled->gateway;
    srv.auth.workspace = enrolled->workspace_id;
    store.put_server(std::move(srv), doc->revisions.server);
    console::print(std::format("Connected to workspace {} as {}. Start fughetta-service to serve it.", workspace, enrolled->hostname));
    return 0;
}

using server_detail::default_config_path;
using server_detail::load_or_create_store;

export auto run_token(int argc, char** argv) -> int {
    if (argc < 3 || argc > 4) {
        console::complain("Usage: fughetta-service token NAME owner|member [config.json]");
        return 1;
    }
    const std::string name = argv[1];
    const std::string_view role_str = argv[2];
    const std::filesystem::path cfg_path = argc == 4 ? std::filesystem::path{argv[3]} : default_config_path();
    const auto parsed_role = meta::parse<config::token_role>(role_str);
    if (!parsed_role) {
        console::complain("role must be owner or member");
        return 1;
    }
    const auto role = *parsed_role;
    auto store = load_or_create_store(cfg_path);
    const auto raw = bearer::mint();
    const auto digest = bearer::hash(raw);
    auto doc = store.current();
    auto srv = doc->server;
    std::erase_if(srv.auth.tokens, [&](const config::token& t) { return t.name == name; });
    srv.auth.tokens.push_back({.name = name, .hash = digest, .role = role});
    store.put_server(std::move(srv), doc->revisions.server);
    console::print(raw);
    return 0;
}

namespace cli {
template <meta::fixed_string declared_name, auto fn_type> struct command {
    static constexpr std::string_view name = declared_name;
    static auto run(int argc, char** argv) -> int { return fn_type(argc, argv); }
};

template <class... commands_type> struct catalog {
    static_assert(meta::distinct(std::array{commands_type::name...}));

    static auto dispatch(int argc, char** argv) -> std::optional<int> {
        if (argc < 1)
            return std::nullopt;
        const std::string_view cmd = argv[0];
        std::optional<int> rc;
        auto try_one = [&]<class component_type>() -> bool {
            if (cmd != component_type::name)
                return false;
            try {
                rc = component_type::run(argc, argv);
            } catch (const std::exception& e) {
                console::complain(std::format("error: {}", e.what()));
                rc = 1;
            }
            return true;
        };
        (void)(try_one.template operator()<commands_type>() || ...);
        return rc;
    }
};

template <front::signin::policy access_type> struct commands : catalog<command<"login", run_login>> {};
template <front::signin::policy access_type>
    requires access_type::mints
struct commands<access_type> : catalog<command<"token", run_token>> {};
}

export inline constexpr std::string_view usage_command = deployment::access::mints ? "       fughetta-service token NAME owner|member [config.json]\n"
                                                                                   : "       fughetta-service login GATEWAY_URL WORKSPACE [config.json]\n";

export auto dispatch_cli(int argc, char** argv) -> std::optional<int> { return cli::commands<deployment::access>::dispatch(argc, argv); }

export namespace test_hooks {
#ifdef BUILD_TESTING
enum class method { suspend, set_agent_idle, repetitions };

struct request {
    test_hooks::method method;
    std::optional<std::string> project{};
    std::optional<std::int64_t> seconds{};
};

struct repetitions_view {
    std::uint64_t extractions{}, repeated_extractions{}, runs{}, repeated_runs{}, repeated_results{}, products{}, repeated_products{}, writes{},
        repeated_writes{}, observed{};
};

struct reply {
    bool ok = true;
    std::optional<bool> suspended{};
    std::optional<repetitions_view> repetitions{};
    std::optional<std::string> error{};
};
#endif
}

export auto run_server(int argc, char** argv) -> int {
    const std::filesystem::path cfg_path = argc >= 2 ? std::filesystem::path{argv[1]} : default_config_path();
    try {
        if (cfg_path.has_parent_path())
            environment::load(cfg_path.parent_path() / ".env");
        else
            environment::load(".env");

        auto store = load_or_create_store(cfg_path);
        const auto doc = store.current();
        deployment::access::accept(doc->server.auth);
        const bool external = storage::database::dialect() == sql::dialect::postgres;
        if (external == doc->server.database.empty())
            throw std::invalid_argument(external ? "server.database must be set: this build keeps its journals in PostgreSQL (FUGHETTA_DATABASE=postgres)"
                                                 : "server.database must be unset: this build keeps its journals in SQLite (FUGHETTA_DATABASE=sqlite)");
        const auto storage_root = std::filesystem::absolute(doc->server.storage);
        std::filesystem::create_directories(storage_root);

        std::optional<std::string> tunnel_token;
        if constexpr (!deployment::access::mints) {
            tunnel_token = server_detail::read_text(server_detail::gateway_directory(*doc) / "tunnel-token");
            if (!tunnel_token || tunnel_token->empty())
                throw std::invalid_argument("expected a tunnel token for this machine: run fughetta-service login first");
        }

        const auto discovered = host::resolve_tools(doc->tools, {"cloudflared"});
        std::string cloudflared;
        if constexpr (!deployment::access::mints) {
            const auto found = discovered.find("cloudflared");
            if (found == discovered.end())
                throw std::invalid_argument("expected cloudflared: name it in tools.cloudflared or put it on PATH");
            cloudflared = found->second;
        }

        const auto hw = std::max(1u, std::thread::hardware_concurrency());
        const auto io_cores = std::clamp(doc->runtime.threads > 1 ? doc->runtime.threads : hw, 1u, 4u);
        const auto disk_threads = std::max(2u, hw);
        cores::io_context<native::context> ctx{io_cores};
        cores::signal_watch watch{ctx};
        execution::thread_pool disk_pool{disk_threads};
        tools::workspace_registry registry;
        registry.workspaces.keep_in({.path = {}, .dsn = doc->server.database, .pool_size = disk_threads});
        registry.write_through(doc->server.write_through);
        std::mutex store_mutex;

        const auto endpoint = io::parse_endpoint(doc->server.http_bind, doc->server.http_port);

        config::slots config_slots{io_cores, store.current()};

#ifdef BUILD_TESTING
        std::jthread hook_thread{[&] {
            std::string line;
            while (std::getline(std::cin, line)) {
                if (line.empty())
                    continue;
                test_hooks::reply response{};
                try {
                    auto parsed = json::read<test_hooks::request, json::defaults>(line);
                    if (!parsed)
                        throw std::invalid_argument(parsed.error().what());
                    const auto& req = *parsed;
                    switch (req.method) {
                    case test_hooks::method::suspend: {
                        const auto project = req.project.value_or("demo");
                        if (!store.current()->find(project))
                            throw std::invalid_argument(std::format("unknown project '{}'", project));
                        response.suspended = registry.suspend(disk_pool, storage_root, project);
                        break;
                    }
                    case test_hooks::method::set_agent_idle:
                        if (!req.seconds)
                            throw std::invalid_argument("expected seconds");
                        registry.set_idle_override(std::chrono::seconds{*req.seconds});
                        break;
                    case test_hooks::method::repetitions: {
                        auto counts = registry.repetitions()->report("hook");
                        response.repetitions = test_hooks::repetitions_view{
                            .extractions = counts.extractions,
                            .repeated_extractions = counts.repeated_extractions,
                            .runs = counts.runs,
                            .repeated_runs = counts.repeated_runs,
                            .repeated_results = counts.repeated_results,
                            .products = counts.products,
                            .repeated_products = counts.repeated_products,
                            .writes = counts.writes,
                            .repeated_writes = counts.repeated_writes,
                            .observed = registry.repetitions()->observed(),
                        };
                        break;
                    }
                    }
                } catch (const std::exception& e) {
                    response.ok = false;
                    response.error = e.what();
                }
                console::print(json::write(response));
            }
        }};
#endif

        ctx.run([&](native::scheduler& listener_io, std::size_t owner) -> coroutine::task<> {
            if (owner != 0)
                co_return;
            mcp::inflight active;
            std::deque<server_detail::core_server> servers;
            for (std::size_t core = 0; core < io_cores; ++core) {
                auto& io = ctx.get_scheduler(core);
                servers.emplace_back(active, tools::services{
                                                 .config = {.store = store, .store_mutex = store_mutex, .rt = ctx, .core = core, .slots = config_slots},
                                                 .io = io,
                                                 .disk_pool = disk_pool,
                                                 .registry = registry,
                                                 .storage_root = storage_root,
                                             });
            }
            native::listener listener{listener_io, endpoint};
            lifecycle::publish(lifecycle::phase::ready);
            spdlog::info("fughetta-service listening on http://{}:{} ({} access, {} I/O cores, {} disk threads)", doc->server.http_bind,
                         listener.local_endpoint().port(), deployment::access::name, io_cores, disk_threads);
            const auto key_set_url = doc->server.auth.gateway.value_or("") + std::string{gateway::key_set_path};
            auto expire_agents = [&]() -> coroutine::task<> {
                for (;;) {
                    co_await execution::schedule_after(listener_io, std::chrono::minutes{1});
                    registry.agents.expire(constants::agent_idle, [&](std::string_view observer) { registry.forget(observer); });
                    if (!registry.persisted())
                        continue;
                    try {
                        co_await io::blocking(listener_io, disk_pool, [&] { registry.flush(disk_pool, storage_root); });
                    } catch (const std::exception& failure) {
                        spdlog::error("write-through keeps its changes queued after a failed write: {}", failure.what());
                    }
                }
            };
            auto accept_loop = [&](coroutine::scope& children) -> coroutine::task<> {
                children.spawn(expire_agents());
                if constexpr (!deployment::access::mints) {
                    children.spawn(server_detail::refresh_keys(listener_io, disk_pool, key_set_url));
                    children.spawn(server_detail::run_tunnel(listener_io, server_detail::tunnel_command(*doc, cloudflared, *tunnel_token)));
                }
                std::size_t next_core = 0;
                for (;;) {
                    const auto target = next_core++ % io_cores;
                    auto& target_io = ctx.get_scheduler(target);
                    auto [peer, remote] = co_await io::async_accept(listener, target_io);
                    auto& srv = servers[target].endpoint;
                    if (target == 0)
                        children.spawn(srv.serve(std::move(peer)));
                    else
                        ctx.spawn(target, srv.serve(std::move(peer)));
                }
            };
            tools::workspace_registry::flush_guard persist_on_exit{registry, disk_pool, storage_root};
            co_await coroutine::finally(coroutine::with_scope(accept_loop), registry.shutdown(listener_io));
        });
        lifecycle::publish(lifecycle::phase::stopped);
        return 0;
    } catch (const std::exception& e) {
        spdlog::error("fatal: {}", e.what());
        return 1;
    }
}
