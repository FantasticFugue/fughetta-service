module;
#include <argparse/argparse.hpp>
export module gateway;
import std;
import environment;
import coroutine;
import native;
import signals;
import configuration;
import registry;
import fleet;
import tools;
import front;
import keyring;
import usage;
import protocol;
import json;
import runtime;
import host;
import enrollment;
import publiccache;
import administration;
import profiles;
import world;
#if defined(FUGHETTA_ENABLE_DEVICE_ENROLLMENT)
import content;
import durability;
import pairing;
import reverse;
import worker;
#endif

namespace gateway {
// `fughetta-service import|sync|delete` reach the running service through this endpoint in the storage directory.
enum class project_action { bind, sync, remove };
struct exchange_order {
    project_action action = project_action::sync;
    std::string project, directory{};
    bool discard = false;
};
struct exchange_outcome {
    std::string code = "ok", reason{};
    std::vector<std::string> paths{};
    std::uint64_t files = 0, received = 0, written = 0, removed = 0;
    std::string revision{}, directory{};
    bool created = false, deleted = false;
    std::string preset{};
};
inline constexpr std::string_view exchange_endpoint = "projects";
inline const administration::limits exchange_bounds{
    .request = 64 * 1024, .response = 4 * 1024 * 1024, .receive = std::chrono::seconds{5}, .wait = std::chrono::hours{2}};
inline auto exchange_root(const std::filesystem::path& storage) -> std::filesystem::path { return storage / "admin"; }

// A first import seeds the project's ignore list from the directory's top-level `.gitignore` and the checkout's `.git/info/exclude`, where
// local tool files usually sit; a negation removes the patterns it contradicts.
inline auto seeded_ignore(const std::filesystem::path& directory) -> std::vector<std::string> {
    std::vector<std::string> out;
    for (const auto& file : {directory / ".gitignore", directory / ".git" / "info" / "exclude"}) {
        std::ifstream input{file};
        for (std::string line; std::getline(input, line);) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                line.pop_back();
            if (line.empty() || line.starts_with('#'))
                continue;
            if (line.starts_with('!')) {
                auto kept = line.substr(1);
                std::erase_if(out, [&](const std::string& pattern) { return content::ignored(pattern, kept); });
                continue;
            }
            if (!std::ranges::contains(out, line))
                out.push_back(std::move(line));
        }
    }
    return out;
}

inline auto top_level_names(const std::filesystem::path& directory) -> std::set<std::string, std::less<>> {
    std::set<std::string, std::less<>> names;
    for (const auto& entry : std::filesystem::directory_iterator{directory})
        if (entry.is_regular_file())
            names.insert(entry.path().filename().string());
    return names;
}

#if defined(FUGHETTA_ENABLE_DEVICE_ENROLLMENT)
inline constexpr std::string_view core_storage_marker = "core-storage";

auto storage_identity(const std::filesystem::path& path) -> std::string {
    auto file = path / core_storage_marker;
    if (std::filesystem::exists(file)) {
        std::string id;
        for (auto part : durability::read_private(file, 64))
            id.append(reinterpret_cast<const char*>(part.data()), part.size());
        if (!content::is_hash(id))
            throw std::invalid_argument("Invalid Core storage identity");
        return id;
    }
    auto id = keyring::mint();
    durability::durable_private_write(file, id);
    return id;
}

auto wait_for_pairing() -> int {
    struct parking {
        std::atomic<bool> stopped{false};
        void stop() noexcept {
            stopped.store(true);
            stopped.notify_one();
        }
    } parked;
    cores::signal_watch signals{parked};
    lifecycle::publish(lifecycle::phase::ready);
    parked.stopped.wait(false);
    lifecycle::publish(lifecycle::phase::stopping);
    return 0;
}
#endif

class node {
public:
    using socket = native::socket;
    using listener = native::listener;

    node(config::document doc, std::optional<std::filesystem::path> file, cores::context<native::scheduler>& rt, std::filesystem::path executable = {},
         std::atomic<bool>* interrupted = nullptr, bool provisioned = false
#if defined(FUGHETTA_ENABLE_DEVICE_ENROLLMENT)
         ,
         std::optional<reverse::binding> route = {}
#endif
         )
        : interrupted_(interrupted), executable_(std::move(executable)), doc_(doc), server_(doc.server), rt_(rt), control_(doc.runtime, doc.revisions.runtime),
#if defined(FUGHETTA_ENABLE_DEVICE_ENROLLMENT)
          route_(std::move(route)),
          paired_auth_(route_
                           ? std::optional{config::auth{.mode = config::auth_mode::trusted, .workspace = route_->workspace_id, .front_token = keyring::mint()}}
                           : std::nullopt),
#endif
          io_pool_(allocation::distribute(doc.runtime).gateway_disk), hub_(rt, config::store(std::move(doc), std::move(file), provisioned), io_pool_),
          identities_(server_.storage, paired_auth_ ? paired_auth_->workspace : server_.auth.workspace), router_(rt, routing::stale_after, &hub_),
          files_(rt, server_.storage, hub_, io_pool_, io::parse_endpoint(server_.source), doc_.public_shards) {
        files_.changed = [this] { hub_.events().publish(6); };
        identities_.changed = [this] { hub_.events().publish(1); };
        for (std::size_t c = 0; c < rt.size(); ++c)
            router_.workers(c).changed = [this] { hub_.events().publish(1); };
        if (server_.auth.mode == config::auth_mode::token && server_.auth.tokens.empty())
            logging::warn("gateway: no bearer token is configured; create one with `fughetta-service token NAME owner`");
        for (std::size_t c = 0; c < rt.size(); ++c)
            cores_.push_back(std::make_unique<per_core>(*this, c));
        queue_ = std::make_unique<tools::backlog>(rt, cores_[0]->services);
        for (std::size_t c = 0; c < cores_.size(); ++c) {
            cores_[c]->services.queue = *queue_;
            cores_[c]->services.edit_settings = [this, c](std::function<void(config::store&)> edit) { return hub_.edit(c, std::move(edit)); };
        }
    }

    auto run(native::scheduler& io, std::size_t core) -> coroutine::task<> {
        auto& here = *cores_[core];
        runtime::group processes;
        auto http = native::listener{io, io::parse_endpoint(server_.http_bind, server_.http_port)};
        auto workers = native::listener{io, io::parse_endpoint(server_.worker_bind, server_.worker_port)};
        std::optional<listener> overflow;
        if (!server_.overflow_worker_bind.empty())
            overflow.emplace(native::listener{io, io::parse_endpoint(server_.overflow_worker_bind, server_.worker_port)});
        std::optional<listener> remote;
        if (paired_auth_)
            remote.emplace(io, net::ip::tcp::endpoint{net::ip::address_v4::loopback(), 0});
        else if (server_.remote_worker_port)
            remote.emplace(native::listener{io, io::parse_endpoint(server_.remote_worker_bind, server_.remote_worker_port)});
#if defined(FUGHETTA_ENABLE_DEVICE_ENROLLMENT)
        auto tunnel_target = server_;
        std::string storage;
        auto drain = [this] {
            route_draining_ = true;
            control_.drain();
            lifecycle::publish(lifecycle::phase::draining);
        };
        auto drained = [this] { return control_.idle() && queue_->idle(); };
        auto stop = [this] {
            if (interrupted_)
                interrupted_->store(true);
        };
        if (route_) {
            tunnel_target.http_port = http.local_endpoint().port();
            tunnel_target.remote_worker_port = remote->local_endpoint().port();
            tunnel_target.auth = *paired_auth_;
            storage = storage_identity(server_.storage);
        }
#endif
        if (core == 0)
            logging::info(std::format("gateway: source and language API on http://{}:{}/, source {}, metadata {}, {} cores", server_.http_bind,
                                      server_.http_port, server_.source, server_.storage, rt_.size()));
        auto run_children = [&](coroutine::scope& children) -> coroutine::task<> {
            if (core == 0 && !executable_.empty()) {
                co_await processes.start(io, children, executable_, doc_);
                lifecycle::publish(lifecycle::phase::initialized);
                children.spawn(supervise(io, processes));
            }
            children.spawn(router_.workers(core).watch(io));
            children.spawn(accept_workers(workers, core, children));
            if (overflow)
                children.spawn(accept_workers(*overflow, core, children));
            if (remote)
                children.spawn(accept_tunnels(*remote, here, children));
            if (core == 0) {
                serve_exchanges();
                children.spawn(queue_->serve(io));
#if defined(FUGHETTA_ENABLE_DEVICE_ENROLLMENT)
                if (route_)
                    children.spawn(reverse::run(io, *route_, tunnel_target, std::move(storage), {drain, drained, stop}));
#endif
                if (!executable_.empty())
                    children.spawn(watch_runtime(io));
            }
            co_await accept_http(http, here, children);
        };
        co_await coroutine::with_scope(std::move(run_children));
    }

    auto settings() { return hub_.current(0); }
    auto reconfiguring() const -> bool { return reconfigure_; }

private:
    // A child that exits unasked stops the whole service.
    auto supervise(native::scheduler& io, runtime::group& processes) -> coroutine::task<> {
        try {
            co_await processes.supervise(io);
        } catch (...) {
            lifecycle::publish(lifecycle::phase::stopping);
            rt_.stop();
            throw;
        }
    }

    auto watch_runtime(native::scheduler& io) -> coroutine::task<> {
        std::optional<std::chrono::steady_clock::time_point> deadline;
        for (;;) {
            if (interrupted_ && interrupted_->load()) {
                control_.drain();
                lifecycle::publish(lifecycle::phase::draining);
                if (!deadline)
                    deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
                if ((control_.idle() && queue_->idle()) || std::chrono::steady_clock::now() >= *deadline) {
                    lifecycle::publish(lifecycle::phase::stopping);
                    rt_.stop();
                    co_return;
                }
                co_await execution::schedule_after(io, std::chrono::milliseconds{50});
                continue;
            }
            if (route_draining_) {
                co_await execution::schedule_after(io, std::chrono::milliseconds{50});
                continue;
            }
            auto current = hub_.current(0);
            if (current->runtime != doc_.runtime) {
                control_.drain();
                lifecycle::publish(lifecycle::phase::draining);
                if (control_.idle() && queue_->idle()) {
                    reconfigure_ = true;
                    rt_.stop();
                    co_return;
                }
            } else {
                auto workers = router_.workers(0).describe(0);
                if (std::ranges::count_if(workers, [](const auto& w) { return w.online && !w.worker_id && w.name.starts_with("local-"); }) ==
                    doc_.runtime.workers) {
                    control_.ready(current->revisions.runtime);
                    lifecycle::publish(lifecycle::phase::ready);
                }
            }
            co_await execution::schedule_after(io, std::chrono::milliseconds{50});
        }
    }

    struct per_core {
        per_core(node& n, std::size_t core)
            : services{n.hub_.slot(core), n.router_, n.files_, core},
              http(front::context{n.hub_, n.files_, n.router_, n.rt_, core, &n.requests_, nullptr, &n.io_pool_, services,
                                  n.executable_.empty() ? nullptr : &n.control_, &n.identities_,
                                  n.server_.remote_worker_port != 0 || n.paired_auth_.has_value(), n.paired_auth_}) {}
        tools::services services;
        front::server http;
    };

    // Requests are served one at a time on their own thread; each runs as a task on core zero.
    void serve_exchanges() {
        const auto root = exchange_root(server_.storage);
        std::filesystem::create_directories(root);
        administration::prepare(root);
        auto ready = std::make_shared<std::promise<void>>();
        auto started = ready->get_future();
        exchanges_ = std::jthread([this, root, ready](std::stop_token stop) {
            try {
                administration::serve(root, exchange_endpoint, exchange_bounds, stop, *ready,
                                      [this, stop](std::string_view text) { return relay(std::string{text}, stop); });
            } catch (...) {
                try {
                    ready->set_exception(std::current_exception());
                } catch (const std::future_error&) {
                    logging::error("gateway: the local administration endpoint stopped unexpectedly");
                }
            }
        });
        started.get();
    }

    auto relay(std::string text, std::stop_token stop) -> std::string {
        auto done = std::make_shared<std::promise<std::string>>();
        auto reply = done->get_future();
        rt_.post(0, [this, text = std::move(text), done] { rt_.spawn(0, answer(std::move(text), done)); });
        while (reply.wait_for(std::chrono::milliseconds{100}) != std::future_status::ready)
            if (stop.stop_requested())
                return json::write(exchange_outcome{.code = "unavailable", .reason = "the service is stopping"});
        return reply.get();
    }

    auto answer(std::string text, std::shared_ptr<std::promise<std::string>> done) -> coroutine::task<> {
        exchange_outcome out;
        try {
            out = co_await exchange(text);
        } catch (const std::exception& failure) {
            out = {.code = "invalid_argument", .reason = failure.what()};
        }
        done->set_value(json::write(out));
    }

    auto exchange(std::string_view text) -> coroutine::task<exchange_outcome> {
        auto order = json::read<exchange_order>(text);
        if (!order)
            co_return exchange_outcome{.code = "invalid_argument", .reason = "expected {action: bind|sync|remove, project, directory, discard}"};
        config::check_name("project", order->project);
        const auto actor = worlds::service_actor("admin");
        const bool configured = hub_.current(0)->projects.contains(order->project);
        if (order->action == project_action::remove) {
            auto reply = co_await files_.remove(0, order->project, order->discard, actor);
            if (reply.code != "ok")
                co_return exchange_outcome{.code = reply.code, .reason = reply.reason, .paths = std::move(reply.paths), .directory = reply.directory};
            if (!configured && !reply.removed)
                co_return exchange_outcome{.code = "not_found", .reason = "no project named " + order->project};
            if (configured)
                co_await hub_.edit(0, [&](config::store& st) { st.remove_project(order->project); });
            co_return exchange_outcome{.directory = reply.directory, .deleted = true};
        }
        exchange_outcome out;
        if (order->action == project_action::sync) {
            if (!configured)
                co_return exchange_outcome{.code = "not_found", .reason = "no project named " + order->project};
        } else {
            const std::filesystem::path directory{order->directory};
            if (!directory.is_absolute() || !std::filesystem::is_directory(directory))
                co_return exchange_outcome{.code = "invalid_argument", .reason = "the directory must be an existing absolute path"};
            if (!configured) {
                config::settings created{.ignore = seeded_ignore(directory)};
                if (auto recipe = recipes::detect(top_level_names(directory))) {
                    out.preset = std::string{recipe->view()};
                    created.presets = recipes::presets{{"default", recipes::preset{.recipe = *recipe}}};
                }
                co_await hub_.edit(0, [&](config::store& st) { st.put_project(order->project, created, 0); });
                out.created = true;
            }
        }
        auto action = order->action == project_action::bind ? jobs::exchange_action::bind : jobs::exchange_action::sync;
        auto reply = co_await files_.exchange(0, order->project, action, order->directory, actor);
        // A first import that failed leaves no project behind.
        if (reply.code != "ok" && out.created) {
            co_await files_.remove(0, order->project, true, actor);
            co_await hub_.edit(0, [&](config::store& st) { st.remove_project(order->project); });
            out.created = false;
            out.preset.clear();
        }
        out.code = reply.code;
        out.reason = reply.reason;
        out.paths = std::move(reply.paths);
        out.files = reply.files;
        out.received = reply.received;
        out.written = reply.written;
        out.removed = reply.removed;
        out.revision = reply.revision;
        out.directory = reply.directory;
        co_return out;
    }

    auto accept_http(listener& l, per_core& here, coroutine::scope& children) -> coroutine::task<> {
        for (;;) {
            auto [connection, peer] = co_await net::async_accept(l);
            children.spawn(here.http.serve(std::move(connection)));
        }
    }

    auto accept_workers(listener& l, std::size_t core, coroutine::scope& children) -> coroutine::task<> {
        for (;;) {
            auto [connection, peer] = co_await net::async_accept(l);
            children.spawn(router_.workers(core).admit(rt_.get_scheduler(core), std::move(connection)));
        }
    }

    auto accept_tunnels(listener& l, per_core& here, coroutine::scope& children) -> coroutine::task<> {
        for (;;) {
            auto [connection, peer] = co_await net::async_accept(l);
            children.spawn(here.http.serve_worker(std::move(connection)));
        }
    }

    std::atomic<bool>* interrupted_;
    std::filesystem::path executable_;
    config::document doc_;
    config::server server_;
    cores::context<native::scheduler>& rt_;
    allocation::control control_;
#if defined(FUGHETTA_ENABLE_DEVICE_ENROLLMENT)
    std::optional<reverse::binding> route_;
#endif
    std::optional<config::auth> paired_auth_;
    bool route_draining_ = false;
    bool reconfigure_ = false;
    execution::thread_pool io_pool_;
    front::config_hub hub_;
    front::in_flight requests_{rt_};
    enrollment::store identities_;
    routing::router router_;
    storage::registry files_;
    std::vector<std::unique_ptr<per_core>> cores_;
    std::unique_ptr<tools::backlog> queue_;
    std::jthread exchanges_;
};
} // namespace gateway

// `gateway token NAME ROLE [config.json]` adds a bearer token to the configuration and prints it once; only its hash is kept.
auto add_token(int argc, char** argv) -> int {
    argparse::ArgumentParser arguments{"fughetta-service token", "", argparse::default_arguments::help};
    arguments.add_argument("name");
    arguments.add_argument("role").choices("owner", "member");
    arguments.add_argument("config").nargs(argparse::nargs_pattern::optional).default_value(std::string{"config.json"});
    arguments.parse_args(argc, argv);
    const auto role = arguments.get<std::string>("role") == "owner" ? config::token_role::owner : config::token_role::member;
    const auto file = std::filesystem::path{arguments.get<std::string>("config")};
    const auto budget = allocation::self_hosted(host::available_cpus());
    config::store store{std::filesystem::exists(file) ? config::load(file, budget) : config::document{.runtime = budget}, file};
    auto doc = store.current();
    auto token = keyring::mint();
    auto server = doc->server;
    server.auth.tokens.push_back({.name = arguments.get<std::string>("name"), .hash = keyring::hash(token), .role = role});
    store.put_server(server, doc->revisions.server);
    std::println("{}", token);
    return 0;
}

// `fughetta-service import PROJECT DIRECTORY`, `sync PROJECT` and `delete PROJECT [--discard]` ask the running service to import a directory
// once, sync it with the mainline many times, and delete the project once. The directory is never deleted.
export int exchange_cli(int argc, char** argv) {
    const std::string verb = argv[0];
    argparse::ArgumentParser arguments{"fughetta-service " + verb, "", argparse::default_arguments::help};
    arguments.add_argument("project");
    if (verb == "import")
        arguments.add_argument("directory");
    if (verb == "delete")
        arguments.add_argument("--discard").help("delete even when the directory has not received the mainline's changes").flag();
    arguments.add_argument("config").nargs(argparse::nargs_pattern::optional).default_value(std::string{"config.json"});
    arguments.parse_args(argc, argv);
    const auto doc = config::load(arguments.get<std::string>("config"));
    gateway::exchange_order order{.project = arguments.get<std::string>("project")};
    if (verb == "import") {
        order.action = gateway::project_action::bind;
        auto directory = std::filesystem::weakly_canonical(std::filesystem::absolute(arguments.get<std::string>("directory")));
        if (!directory.has_filename())
            directory = directory.parent_path();
        order.directory = directory.string();
    } else if (verb == "delete") {
        order.action = gateway::project_action::remove;
        order.discard = arguments.get<bool>("--discard");
    }
    auto text = administration::request(gateway::exchange_root(doc.server.storage), gateway::exchange_endpoint, json::write(order), gateway::exchange_bounds);
    auto out = json::read<gateway::exchange_outcome>(text);
    if (!out)
        throw std::runtime_error("invalid response from the local administration endpoint");
    if (out->code != "ok") {
        std::println(std::cerr, "{}: {}", out->code, out->reason);
        for (const auto& path : out->paths)
            std::println(std::cerr, "  {}", path);
        return 1;
    }
    const auto counted = [](std::uint64_t n, std::string_view noun) { return std::format("{} {}{}", n, noun, n == 1 ? "" : "s"); };
    if (out->created)
        std::println("created project {}{}", order.project, out->preset.empty() ? "" : " with preset " + out->preset);
    if (order.action == gateway::project_action::bind)
        std::println("imported {} from {}, {}", counted(out->files, "file"), out->directory, out->revision);
    else if (order.action == gateway::project_action::sync)
        std::println("{} in, {} written, {} deleted in {}, {}", counted(out->received, "change"), counted(out->written, "file"), counted(out->removed, "file"),
                     out->directory, out->revision);
    else
        std::println("deleted project {}{}", order.project, out->directory.empty() ? "" : "; " + out->directory + " is left as it was");
    return 0;
}

export int run_gateway(int argc, char** argv, bool managed) {
    try {
        if (argc > 1 && std::string_view{argv[1]} == "token")
            return add_token(argc - 1, argv + 1);
        const bool provisioned = argc == 3 && std::string_view{argv[1]} == "--workspace-config";
        if (argc > 2 && !provisioned)
            throw std::invalid_argument("usage: fughetta-service [config.json] | fughetta-service token NAME owner|member [config.json]");
        std::filesystem::path file = provisioned ? argv[2] : argc > 1 ? argv[1] : "config.json";
        if (!provisioned)
            environment::load(file.parent_path() / ".env");
        config::store::snapshot next;
        std::atomic<bool> interrupted{false};
        for (;;) {
            lifecycle::publish(lifecycle::phase::starting);
            config::document doc;
            const auto budget = managed && !provisioned ? std::optional{allocation::self_hosted(host::available_cpus())} : std::nullopt;
            if (next) {
                doc = *next;
            } else if (provisioned) {
                doc = file == "-" ? config::parse(config::read_workspace_config(std::cin)) : config::load(file);
                file = std::filesystem::path{doc.server.storage} / "workspace.json";
                if (std::filesystem::exists(file)) {
                    std::ifstream input{file, std::ios::binary};
                    if (!input)
                        throw std::runtime_error("cannot open workspace settings: " + file.string());
                    std::string text{std::istreambuf_iterator<char>{input}, {}};
                    config::parse_as<config::workspace_settings>(text, "workspace settings").apply(doc);
                }
            } else if (argc > 1 || std::filesystem::exists(file))
                doc = config::load(file, budget);
            else if (budget)
                doc.runtime = *budget;
#if defined(FUGHETTA_ENABLE_DEVICE_ENROLLMENT)
            std::optional<pairing::manager> pairing;
            std::optional<reverse::binding> core_route;
            if (doc.enrollment) {
                if (!managed || provisioned)
                    throw std::invalid_argument("Device enrollment requires a native service instance");
                pairing.emplace(doc, lifecycle::identity);
                core_route = pairing->core_binding();
                if (!core_route && doc.enrollment->role.view() == "core" &&
                    std::filesystem::exists(std::filesystem::path{doc.server.storage} / gateway::core_storage_marker))
                    return gateway::wait_for_pairing();
                if (auto bound = pairing->worker_binding()) {
                    auto path = bound->string();
                    std::array<char*, 2> arguments{argv[0], path.data()};
                    auto result = run_worker(static_cast<int>(arguments.size()), arguments.data(), true, true);
                    if (result != 2)
                        return result;
                    pairing->revoked();
                    return gateway::wait_for_pairing();
                }
            }
#endif
            if (managed) {
                // A hosted backend provisions a shared credential for overflow Workers.
                // The embedded supervisor still rotates its private credential on restart.
                if (!doc.server.overflow_wait_seconds)
                    doc.worker_token = keyring::mint();
                host::set_environment_if_absent("SOURCE_TOKEN", keyring::mint());
            }
            cores::io_context<runtime::context> context{1};
            struct shutdown {
                cores::context<native::scheduler>& context;
                std::atomic<bool>& interrupted;
                bool managed;
                void stop() noexcept {
                    interrupted.store(true);
                    if (!managed || lifecycle::current.load() == lifecycle::phase::starting || lifecycle::current.load() == lifecycle::phase::initialized)
                        context.stop();
                }
            } stop{context, interrupted, managed};
            cores::signal_watch signals{stop};
            gateway::node node{std::move(doc),
                               file,
                               context,
                               managed ? host::executable() : std::filesystem::path{},
                               &interrupted,
                               provisioned
#if defined(FUGHETTA_ENABLE_DEVICE_ENROLLMENT)
                               ,
                               std::move(core_route)
#endif
            };
            context.run([&](auto& io, std::size_t core) { return node.run(io, core); });
            if (interrupted.load() || !node.reconfiguring())
                break;
            if (provisioned)
                next = node.settings();
        }
    } catch (const std::exception& e) {
        lifecycle::publish(lifecycle::phase::stopping);
        logging::error(std::format("gateway: {}", e.what()));
        return 1;
    }
    lifecycle::publish(lifecycle::phase::stopping);
    return 0;
}

export auto fill_public_cache(int argc, char** argv) -> int {
    if (argc < 4)
        throw std::invalid_argument("usage: fughetta-service public-cache-fill CONFIG DIRECTORY KEY [KEY ...]");
    const auto doc = config::load(argv[1]);
    if (!doc.public_shards)
        throw std::invalid_argument("public_shards is not configured");
    const public_shards::cache cache{*doc.public_shards, doc.server.storage, false};
    native::context context;
    auto run = [&]() -> coroutine::task<> {
        for (int i = 3; i < argc; ++i)
            co_await cache.fill(context.get_scheduler(), argv[2], argv[i]);
    };
    cores::run(context, run());
    return 0;
}
