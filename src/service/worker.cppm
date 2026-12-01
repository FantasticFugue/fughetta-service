module;
#include <argparse/argparse.hpp>
export module worker;
import utility;
import std;
import runtime;
import coroutine;
import native;
import signals;
import protocol;
import json;
import executor;
import configuration;
import durability;
import host;
import constants;
import toolchain;
import sibling;
import websocket;
#if defined(FUGHETTA_ENABLE_DEVICE_ENROLLMENT)
import httpant.tls;
import http;
import resolver;
import tls;
#endif

namespace worker {
// The Core refused this identity; retrying cannot succeed.
struct refused : std::runtime_error, util::retained_exception {
    explicit refused(std::string_view code)
        : std::runtime_error(code == "worker_revoked" ? "Worker identity was revoked" : "Worker credentials or endpoint were refused") {}
    auto retain() const noexcept -> std::exception_ptr override;
};
auto refused::retain() const noexcept -> std::exception_ptr { return util::copy_current_exception(*this); }
// Refusals that leave the identity valid are retried like a lost connection.
[[noreturn]] void reject(std::string_view code) {
    if (code == "worker_protocol_mismatch")
        throw std::runtime_error("Worker and Core protocols differ; update the Worker and Core together");
    if (code == "worker_enrollment_disabled")
        throw std::runtime_error("Remote Worker admission is disabled");
    if (code == "worker_registry_unavailable")
        throw std::runtime_error("Core Worker registry is unavailable");
    throw refused(code);
}
class node {
public:
    using socket = native::socket;

    node(config::worker cfg, cores::context<native::scheduler>& rt, bool daemon = false)
        : cfg_(std::move(cfg)), daemon_(daemon), name_(cfg_.name.empty() ? host::name() : cfg_.name), compute_(cfg_.compute_threads),
          builds_(
              rt,
              replica::options{.root = cfg_.worker_id ? std::filesystem::path{cfg_.work_root} / *cfg_.workspace_id / *cfg_.worker_id
                                                      : std::filesystem::path{cfg_.work_root},
                               .worker = name_,
                               .limits = {.max_cache_bytes = cfg_.max_cache_bytes,
                                          .max_tree_bytes = cfg_.max_tree_bytes,
                                          .tree_ttl = std::chrono::hours{24 * cfg_.tree_ttl_days}},
                               .env = cfg_.env,
                               .inherit_env = cfg_.inherit_env,
                               .tools = cfg_.tools,
                               .parallel = cfg_.parallel,
                               .memory_bytes = cfg_.memory_bytes,
                               .dependency_cache = cfg_.dependency_cache ? std::optional{std::filesystem::path{*cfg_.dependency_cache}} : std::nullopt,
                               .dependency_upstream = cfg_.dependency_upstream ? std::optional{std::filesystem::path{*cfg_.dependency_upstream}} : std::nullopt,
                               .dependency_publish = cfg_.dependency_publish ? std::optional{std::filesystem::path{*cfg_.dependency_publish}} : std::nullopt,
                               .dependency_recipe = cfg_.dependency_recipe,
                               .can_execute = std::ranges::contains(cfg_.roles, config::execute_role)},
              compute_) {}

    auto run(native::scheduler& io, std::size_t core) -> coroutine::task<> {
        if (cfg_.execute_stdio || cfg_.dependency_publish || !std::ranges::contains(cfg_.roles, config::execute_role)) {
            co_await builds_.run(core, connected(io, core));
            co_return;
        }
        // Execute work runs in a separate process connected through inherited standard streams.
        // Keep native handles inside the scheduler lifetime, after the execute tasks have joined.
        std::optional<sibling::manager> execute;
        auto beside = [&](coroutine::scope& tasks) -> coroutine::task<> {
            execute.emplace(io, tasks, cfg_, builds_.root());
            builds_.set_execute(*execute);
            co_await builds_.run(core, connected(io, core));
        };
        co_await coroutine::with_scope(std::move(beside));
    }

    auto connected(native::scheduler& io, std::size_t core) -> coroutine::task<> {
        auto identity = co_await offload(io, [this] {
            auto env = cfg_.inherit_env ? host::environment() : std::map<std::string, std::string, std::less<>>{};
            for (const auto& [name, value] : cfg_.env)
                env[name] = value;
            env["OMP_NUM_THREADS"] = std::to_string(cfg_.parallel);
            return toolchain::inspect(toolchain::discover(cfg_.tools), env, cfg_.sdk_manifests, cfg_.tools);
        });
        if (!identity)
            throw std::runtime_error("inspect worker toolchain: " + identity.error());
        tools_ = identity->tools;
        capabilities_ = toolchain::capabilities(*identity);
        toolchain_ = identity->id;
        builds_.set_runtime(std::move(*identity));
        if (daemon_)
            lifecycle::publish(lifecycle::phase::ready);
        if (!cfg_.worker_id) {
            co_await serve(io, core);
            co_return;
        }
        // A registered Worker reaches its Core through the client's local relay, which may restart its tunnel at any time.
        native::reconnect_backoff retry;
        unsigned attempts = 0;
        for (;;) {
            auto started = std::chrono::steady_clock::now();
            try {
                co_await serve(io, core);
            } catch (const refused&) {
                throw;
            } catch (const std::exception& e) {
                logging::info(std::format("worker {} workspace {}: {}", *cfg_.worker_id, *cfg_.workspace_id, e.what()));
            }
            if (std::chrono::steady_clock::now() - started >= native::reconnect_backoff::stable_after) {
                retry.reset();
                attempts = 0;
            }
            if (++attempts >= cfg_.reconnect_attempts)
                throw std::runtime_error("Worker reconnect attempt limit reached");
            auto delay = retry.next();
            logging::info(std::format("worker {} workspace {}: disconnected; reconnect attempt {} in {}ms", *cfg_.worker_id, *cfg_.workspace_id, attempts,
                                      delay.count()));
            co_await execution::schedule_after(io, delay);
        }
    }

private:
    auto serve(native::scheduler& io, std::size_t core) -> coroutine::task<> {
        if (cfg_.execute_stdio) {
            native::stdio_stream stream{io};
            co_await session(io, core, stream);
            co_return;
        }
#if defined(FUGHETTA_ENABLE_DEVICE_ENROLLMENT)
        if (cfg_.gateway.starts_with("wss://")) {
            co_await secure_tunnel(io, core);
            co_return;
        }
#endif
        std::optional<socket> sock;
        if (!co_await coroutine::deadline(io, std::chrono::seconds{10}, connect(io, sock)))
            throw std::runtime_error(std::format("worker '{}': no answer from {} in 10s", name_, cfg_.gateway));
        logging::info(std::format("worker '{}': connected to {}", name_, cfg_.gateway));
        if (cfg_.gateway.starts_with(config::worker_tunnel_scheme)) {
            web::ws::worker_tunnel tunnel{std::move(*sock)};
            if (!co_await coroutine::deadline(io, std::chrono::seconds{10},
                                              tunnel.handshake(std::string{config::worker_gateway_address(cfg_.gateway)}, cfg_.front_token)))
                throw std::runtime_error("Worker WebSocket upgrade timed out");
            co_await session(io, core, tunnel.bytes());
            co_return;
        }
        co_await session(io, core, *sock);
    }

#if defined(FUGHETTA_ENABLE_DEVICE_ENROLLMENT)
    auto secure_tunnel(native::scheduler& io, std::size_t core) -> coroutine::task<> {
        const auto gateway = tls::address::parse(cfg_.gateway);
        auto connect = [&]() -> coroutine::task<socket> {
            const auto port = static_cast<std::uint16_t>(std::stoul(gateway.port));
            const auto endpoint = co_await resolver::resolve(io, gateway.host, port);
            co_return co_await io::connect(io, endpoint);
        };
        auto connected = co_await coroutine::deadline(io, std::chrono::seconds{10}, connect());
        if (!connected)
            throw std::runtime_error("Worker Gateway connection timed out");
        auto& socket = *connected;
        web::stream transport{socket};
        http::tls::context certificates{false};
        certificates.trust("");
        http::tls::stream secure{transport, certificates, "http/1.1"};
        secure.hostname(gateway.host);
        auto upgrade = [&]() -> coroutine::task<web::ws::stream<decltype(secure)>> {
            co_await secure.handshake(false, "http/1.1");
            co_return co_await web::ws::open_worker_tunnel(secure, "https", gateway.authority, gateway.target);
        };
        auto tunnel = co_await coroutine::deadline(io, std::chrono::seconds{10}, upgrade());
        if (!tunnel)
            throw std::runtime_error("Worker Gateway WebSocket upgrade timed out");
        co_await session(io, core, *tunnel);
        co_await secure.close();
    }
#endif

    template <io::stream S> auto session(native::scheduler& io, std::size_t core, S& stream) -> coroutine::task<> {
        transport::channel<S> chan{stream};
        std::optional<content::receipt_key> signing_key;
        transport::dispatcher<S> serve;
        if (cfg_.worker_id) {
            signing_key.emplace(cfg_.token.value());
            serve.signer = {&*signing_key, cfg_.workspace_id.value(), *cfg_.worker_id};
        }
        builds_.install(serve, core, cfg_.execute_stdio);
        auto handle_hash_file = [this, &io](jobs::hash_file job, auto&) -> coroutine::task<jobs::digest> {
            if (cfg_.dependency_publish)
                throw std::invalid_argument("dependency publishers only accept dependency.fill");
            auto out = co_await offload(io, [this, job = std::move(job)] { return hash(job); });
            if (!out)
                throw std::runtime_error(out.error());
            co_return *out;
        };
        serve.template on<jobs::hash_file>(std::move(handle_hash_file));
        auto inventory = co_await builds_.status(core);
        // Keep the initial frame bounded when many projects share the worker.
        std::size_t inventory_bytes = 0;
        auto first_omitted = std::ranges::find_if(inventory.slots, [&](const auto& slot) {
            inventory_bytes += json::write(slot).size() + 1;
            return inventory_bytes > constants::worker_hello_bytes / 2;
        });
        inventory.slots.erase(first_omitted, inventory.slots.end());
        co_await chan.post(jobs::hello{.name = name_,
                                       .auth = cfg_.token.value_or(""),
                                       .platform = {.os = std::string{host::os}, .arch = std::string{host::arch}},
                                       .compute_threads = compute_.available_parallelism(),
                                       .max_inflight = cfg_.max_inflight,
                                       .max_analyses = cfg_.max_analyses,
                                       .roles = cfg_.roles,
                                       .protocol = jobs::protocol_version,
                                       .tools = tools_,
                                       .worker_id = cfg_.worker_id,
                                       .workspace_id = cfg_.workspace_id,
                                       .heartbeat_seconds = cfg_.worker_id ? cfg_.heartbeat_seconds : 2,
                                       .toolchain_id = toolchain_,
                                       .dependency_publisher = cfg_.dependency_publish.has_value(),
                                       .memory_bytes = cfg_.memory_bytes,
                                       .slots = std::move(inventory.slots),
                                       .parallel = cfg_.parallel,
                                       .capabilities = capabilities_});

        if (cfg_.worker_id) {
            auto first = co_await coroutine::deadline(io, std::chrono::seconds{30}, chan.recv(constants::worker_hello_bytes));
            if (!first)
                throw std::runtime_error("Worker admission timed out");
            if (first->kind != jobs::code<jobs::admission>)
                reject("worker_protocol_mismatch");
            auto admitted = transport::decode<jobs::admission>(*first);
            if (!admitted.accepted)
                reject(admitted.code);
            if (admitted.worker_id != *cfg_.worker_id)
                throw refused("worker_identity_mismatch");
            logging::info(std::format("worker {} workspace {}: online", *cfg_.worker_id, *cfg_.workspace_id));
        }

        lifecycle::publish(lifecycle::phase::ready);
        std::cerr << "service-ready:worker\n";
        // Child requests can finish after the scope body; keep their counter alive through the join.
        std::atomic<std::size_t> inflight{0};
        // The pump ends on a handler's exception without rethrowing it, so a refusal mid-session is raised after it ends.
        std::optional<std::string> refusal;
        auto run_requests = [&](coroutine::scope& requests) -> coroutine::task<> {
            requests.spawn(beat(io, chan));
            requests.spawn(report_slots(io, chan, core));
            // The Core picks this Worker by the same limit; enforcing it locally keeps a misbehaving Core from driving unbounded concurrency.
            auto max_inflight = static_cast<std::size_t>(cfg_.max_inflight) + cfg_.max_analyses;
            co_await chan.pump([&](const transport::frame& incoming) -> coroutine::task<> {
                auto frame = incoming;
                if (cfg_.worker_id && frame.kind == jobs::code<jobs::admission>) {
                    auto admitted = transport::decode<jobs::admission>(frame);
                    if (!admitted.accepted) {
                        refusal = admitted.code;
                        throw io::closed{};
                    }
                    co_return;
                }
                // Cancellation is cheap and must always reach the running call, so it never waits for a slot.
                if (frame.kind == jobs::code<jobs::cancel>) {
                    requests.spawn(serve.handle(chan, std::move(frame)));
                    co_return;
                }
                if (inflight.load(std::memory_order_relaxed) >= max_inflight) {
                    co_await chan.fail(frame.corr, "worker is at its dispatch limit", "worker_overloaded");
                    co_return;
                }
                inflight.fetch_add(1, std::memory_order_relaxed);
                requests.spawn(tracked(serve, chan, std::move(frame), inflight));
            });
        };
        co_await coroutine::with_scope(std::move(run_requests));
        if (refusal)
            reject(*refusal);
        throw io::closed{};
    }

    template <io::stream S>
    static auto tracked(transport::dispatcher<S>& serve, transport::channel<S>& chan, transport::frame frame, std::atomic<std::size_t>& inflight)
        -> coroutine::task<> {
        struct release {
            std::atomic<std::size_t>& inflight;
            ~release() { inflight.fetch_sub(1, std::memory_order_relaxed); }
        } counted{inflight};
        co_await serve.handle(chan, std::move(frame));
    }

    auto connect(native::scheduler& io, std::optional<socket>& sock) -> coroutine::task<> {
        try {
            sock.emplace(co_await io::connect(io, io::parse_endpoint(config::worker_gateway_address(cfg_.gateway))));
        } catch (const std::system_error& error) {
            throw std::system_error(error.code(), "connect Worker to " + std::string{config::worker_gateway_address(cfg_.gateway)});
        }
    }

    template <io::stream S> auto beat(native::scheduler& io, transport::channel<S>& chan) -> coroutine::task<> {
        for (;;) {
            co_await chan.post(jobs::heartbeat{});
            co_await execution::schedule_after(io, std::chrono::seconds{cfg_.worker_id ? cfg_.heartbeat_seconds : 2});
        }
    }

    template <io::stream S> auto report_slots(native::scheduler& io, transport::channel<S>& chan, std::size_t core) -> coroutine::task<> {
        for (;;) {
            co_await chan.post(co_await builds_.status(core));
            co_await execution::schedule_after(io, std::chrono::seconds{2});
            co_await builds_.reclaim(core);
        }
    }

    template <std::invocable F> auto offload(native::scheduler& io, F fn) -> coroutine::task<std::expected<std::invoke_result_t<F>, std::string>> {
        using result = std::expected<std::invoke_result_t<F>, std::string>;
        co_return co_await (execution::schedule(compute_.get_scheduler()) | execution::then([fn = std::move(fn)]() mutable -> result {
                                try {
                                    return fn();
                                } catch (const std::exception& e) {
                                    return std::unexpected(std::string{e.what()});
                                }
                            }) |
                            execution::continues_on(io));
    }

    auto hash(const jobs::hash_file& job) const -> jobs::digest {
        files::mapping file{resolve(job.path.value())};
        return {content::hash_of(file.bytes()).str(), file.bytes().size()};
    }

    auto resolve(std::string_view rel) const -> std::filesystem::path {
        std::filesystem::path p{rel};
        if (p.is_absolute() || std::ranges::contains(p, ".."))
            throw std::invalid_argument("path escapes data root");
        auto root = std::filesystem::path{cfg_.data_root};
        if (cfg_.worker_id)
            root = root / *cfg_.workspace_id / *cfg_.worker_id;
        return root / p;
    }

    config::worker cfg_;
    bool daemon_;
    std::string name_;
    std::vector<std::string> tools_;
    toolchain::catalog capabilities_;
    std::string toolchain_;
    execution::thread_pool compute_;
    replica::service builds_;
};
} // namespace worker

export int run_worker(int argc, char** argv, bool private_file = false, bool daemon = false) {
    try {
        const bool awaiting = argc == 3 && std::string_view{argv[1]} == "--await-binding";
        if (awaiting)
            while (!std::filesystem::exists(argv[2]))
                std::this_thread::sleep_for(std::chrono::milliseconds{25});
        const bool execute = !private_file && argc == 2 && std::string_view{argv[1]} == "--execute-stdio";
        auto cfg = execute                                         ? config::worker{}
                   : awaiting                                      ? config::load_worker(argv[2], true)
                   : argc == 2 && std::string_view{argv[1]} == "-" ? config::parse_worker(config::read_workspace_config(std::cin))
                   : argc > 1                                      ? config::load_worker(argv[1], private_file)
                                                                   : config::worker{};
        cores::io_context<runtime::context> context{1};
        cores::signal_watch signals{context};
        std::optional<worker::node> node;
        context.run([&](native::scheduler& io, std::size_t core) -> coroutine::task<> {
            if (execute) {
                native::stdio_stream stream{io};
                transport::channel channel{stream};
                const auto frame = co_await channel.recv(1u << 20);
                if (frame.kind != transport::execute_config || frame.corr || frame.payload.empty())
                    throw std::invalid_argument("missing execute configuration");
                cfg = config::parse_worker({reinterpret_cast<const char*>(frame.payload.data()), frame.payload.size()});
                if (!cfg.execute_stdio)
                    throw std::invalid_argument("expected an execute role on standard streams");
            }
            node.emplace(std::move(cfg), context, daemon);
            co_await node->run(io, core);
        });
    } catch (const worker::refused& e) {
        logging::error(std::format("worker: {}", e.what()));
        return 2;
    } catch (const std::exception& e) {
        logging::error(std::format("worker: {}", e.what()));
        return 1;
    }
    return 0;
}

// `worker run --config PATH` serves a registered machine; its credential file must be owner-only.
export int worker_cli(int argc, char** argv) {
    try {
        argparse::ArgumentParser arguments{"worker", "", argparse::default_arguments::help};
        arguments.add_argument("action").choices("run");
        arguments.add_argument("--config").required();
        arguments.parse_args(argc, argv);
        auto file = arguments.get<std::string>("--config");
        std::array<char*, 2> forwarded{argv[0], file.data()};
        return run_worker(static_cast<int>(forwarded.size()), forwarded.data(), true);
    } catch (const std::exception& e) {
        logging::error(std::format("worker: {}", e.what()));
        return 1;
    }
}
