export module pairing;
import std;
import utility;
import build;
import toolchain;
import configuration;
import content;
import durability;
import enrollment;
import json;
import native;
import number;
import coroutine;
import resolver;
import reverse;
import http;
import httpant.tls;
import tls;

export namespace pairing {
using handler = std::function<std::string(std::string_view)>;
void prepare_admin(const std::filesystem::path& root);
void serve_admin(const std::filesystem::path& root, std::stop_token stop, std::promise<void>& ready, const handler& handle);
auto admin_request(const std::filesystem::path& root, std::string_view action) -> std::string;

class manager {
public:
    manager(const config::document& doc, std::string instance)
        : settings_(*doc.enrollment), root_(std::filesystem::path{doc.server.storage} / "device"), instance_(std::move(instance)), tools_(doc.tools),
          sdks_(doc.sdk_manifests), backend_(doc.worker_backend) {
        std::filesystem::create_directories(root_);
        prepare_admin(root_);
        lock_.emplace(root_, "device enrollment");
        resume_registration();
        auto ready = std::make_shared<std::promise<void>>();
        auto started = ready->get_future();
        admin_ = std::jthread([this, ready](std::stop_token stop) {
            try {
                serve_admin(root_, stop, *ready, [this](std::string_view action) { return command(action); });
            } catch (...) {
                try {
                    ready->set_exception(util::capture_current_exception());
                } catch (const std::future_error&) {
                    logging::error("Device administration endpoint stopped unexpectedly");
                }
            }
        });
        started.get();
    }
    ~manager() {
        admin_.request_stop();
        admin_.join();
        poll_.request_stop();
    }

    void revoked() {
        std::lock_guard lock{mutex_};
        if (state_.state != "pending" && state_.state != "registering")
            state_ = {.state = "revoked", .message = "Authorize this machine again and restart the service"};
    }

    auto worker_binding() const -> std::optional<std::filesystem::path> {
        auto file = root_ / "worker.json";
        if (settings_.role.view() != "worker" || !std::filesystem::exists(file))
            return {};
        auto binding = config::load_worker(file, true);
        if (binding.gateway != gateway_url() || !binding.worker_id)
            throw std::invalid_argument("Worker binding belongs to another enrollment configuration");
        return file;
    }

    auto core_binding() const -> std::optional<reverse::binding> {
        const auto path = root_ / "core.json";
        if (settings_.role.view() != "core" || !std::filesystem::exists(path))
            return {};
        std::string text;
        for (auto part : durability::read_private(path, 4096))
            text.append(reinterpret_cast<const char*>(part.data()), part.size());
        auto core = json::read<reverse::binding>(text);
        if (!core || core->workspace_id.empty() || core->gateway != gateway_url() || !content::is_hash(core->credential))
            throw std::invalid_argument("Stored Core binding belongs to another enrollment configuration");
        return std::move(*core);
    }

private:
    struct challenge {
        std::string device_code, user_code, verification_uri;
        unsigned expires_in = 0, interval = 5;
    };
    struct token {
        std::string access_token, workspace_id, role;
        unsigned expires_in = 0;
    };
    struct pending_registration {
        token grant;
        std::string issuer, workspace;
        std::int64_t expires_at;
    };
    struct registered_worker {
        std::string worker_id, workspace_id, gateway;
    };
    struct response {
        int status;
        std::string body;
    };
    struct view {
        std::string state = "idle";
        std::string user_code{}, verification_uri{}, message{};
        std::int64_t expires_at = 0;
    };

    auto gateway_url() const -> std::string {
        const auto target = "/w/" + settings_.workspace + (settings_.role.view() == "worker" ? "/workers/tunnel" : "/core/tunnel");
        auto address = tls::address::parse("wss://" + settings_.issuer.substr(8) + target);
        std::ranges::transform(address.host, address.host.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; });
        const auto port = util::parse_number<std::uint16_t>(address.port).value();
        return "wss://" + address.host + (port == 443 ? "" : ":" + std::to_string(port)) + target;
    }

    auto post(std::string target, std::string body, bool as_json = false, std::string bearer = {}) -> response {
        auto address = tls::address::parse("wss://" + settings_.issuer.substr(8) + target);
        native::context context;
        auto io = context.get_scheduler();
        auto fetch = [&]() -> coroutine::task<response> {
            auto endpoint = co_await resolver::resolve(io, address.host, util::parse_number<std::uint16_t>(address.port).value());
            auto socket = co_await io::connect(io, endpoint);
            web::stream transport{socket};
            http::tls::context certificates{false};
            certificates.trust("");
            http::tls::stream secure{transport, certificates, "http/1.1"};
            secure.hostname(address.host);
            co_await secure.handshake(false, "http/1.1");
            http::v1::client client{secure};
            http::request request{.method = http::method::POST,
                                  .target = address.target,
                                  .scheme = "https",
                                  .authority = address.authority,
                                  .fields = {{"content-type", as_json ? "application/json" : "application/x-www-form-urlencoded"}}};
            if (!bearer.empty())
                request.fields.push_back({"authorization", "Bearer " + bearer});
            auto result = co_await http::coroutine::fetch(client, std::move(request), std::string_view{body}, {.body_limit = 4096});
            response out{result.head.status.code(), std::string{result.text()}};
            co_await secure.close();
            co_return out;
        };
        auto result = cores::run(context, coroutine::deadline(io, std::chrono::seconds{12}, fetch()));
        if (!result || !*result)
            throw std::runtime_error("Device authorization server timed out");
        return std::move(**result);
    }

    auto secret() -> std::string {
        const auto path = root_ / "machine-key";
        if (std::filesystem::exists(path)) {
            std::string stored;
            for (auto part : durability::read_private(path, 64))
                stored.append(reinterpret_cast<const char*>(part.data()), part.size());
            if (!content::is_hash(stored))
                throw std::runtime_error("Stored machine key is invalid");
            return stored;
        }
        auto value = enrollment::mint(32);
        durability::durable_private_write(path, value);
        return value;
    }

    void finish(std::string state, std::string message = {}) {
        std::lock_guard lock{mutex_};
        state_ = {.state = std::move(state), .message = std::move(message)};
    }

    auto redeem(std::stop_token stop, const token& granted, const std::string& machine) -> std::optional<response> {
        const auto body = json::write(json::object{{"machine_key", machine}});
        const auto endpoint = "/oauth/device/" + granted.role;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{granted.expires_in};
        std::mutex sleep_mutex;
        std::unique_lock sleep_lock{sleep_mutex};
        std::condition_variable_any wake;
        while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
            std::optional<response> answer;
            try {
                answer = post(endpoint, body, true, granted.access_token);
            } catch (const std::exception&) { // NOLINT(bugprone-empty-catch)
                // A dropped response can follow a committed registration. Redeem the same ticket again.
            }
            if (answer && answer->status < 500) {
                if (answer->status != 200)
                    throw std::runtime_error("Gateway refused machine registration");
                return answer;
            }
            wake.wait_for(sleep_lock, stop, std::chrono::seconds{2}, [] { return false; });
        }
        if (stop.stop_requested())
            return {};
        throw std::runtime_error("Machine registration ticket expired");
    }

    void register_worker(const token& granted, const std::string& machine, const response& reply) {
        auto binding = json::read<registered_worker>(reply.body);
        if (!binding || binding->workspace_id != granted.workspace_id || binding->gateway != gateway_url())
            throw std::runtime_error("Gateway returned an invalid Worker binding");
        config::worker worker;
        worker.name = instance_;
        worker.gateway = binding->gateway;
        worker.work_root = (root_ / "work").string();
        worker.workspace_id = binding->workspace_id;
        worker.worker_id = binding->worker_id;
        worker.token = machine;
        worker.tools = tools_;
        worker.sdk_manifests = sdks_;
        worker.backend = backend_;
        const auto text = json::write(worker);
        (void)config::parse_worker(text);
        durability::durable_private_write(root_ / "worker.json", text);
    }

    void complete_registration(std::stop_token stop, const token& grant, const std::string& machine) {
        auto binding = redeem(stop, grant, machine);
        if (!binding)
            return;
        if (grant.role == "worker") {
            register_worker(grant, machine, *binding);
        } else {
            auto core = json::read<reverse::binding>(binding->body);
            if (!core || core->workspace_id != grant.workspace_id || core->gateway != gateway_url() || !content::is_hash(core->credential))
                throw std::runtime_error("Gateway returned an invalid Core binding");
            durability::durable_private_write(root_ / "core.json", json::write(*core));
        }
        std::filesystem::remove(root_ / "registration.json");
        finish("paired", "Restart the service to connect the " + std::string{grant.role == "worker" ? "Worker" : "Core"});
    }

    void resume_registration() {
        const auto file = root_ / "registration.json";
        if (!std::filesystem::exists(file))
            return;
        std::string text;
        for (auto part : durability::read_private(file, 4096))
            text.append(reinterpret_cast<const char*>(part.data()), part.size());
        auto pending = json::read<pending_registration>(text);
        if (!pending)
            throw std::invalid_argument("Stored device registration is invalid");
        const auto remaining = pending->expires_at - enrollment::now();
        if (remaining <= 0 || remaining > 300 || pending->issuer != settings_.issuer || pending->workspace != settings_.workspace ||
            pending->grant.role != settings_.role.view()) {
            std::filesystem::remove(file);
            return;
        }
        pending->grant.expires_in = static_cast<unsigned>(remaining);
        state_ = {.state = "registering", .expires_at = pending->expires_at};
        poll_ = std::jthread([this, grant = std::move(pending->grant)](std::stop_token stop) {
            try {
                complete_registration(stop, grant, secret());
            } catch (const std::exception& error) {
                finish("error", error.what());
            }
        });
    }

    void run(std::stop_token stop, challenge pending, std::string machine) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{pending.expires_in};
        auto interval = std::chrono::seconds{pending.interval};
        std::mutex sleep_mutex;
        std::unique_lock sleep_lock{sleep_mutex};
        std::condition_variable_any wake;
        const auto form = "client_id=fughetta-service&grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code&device_code=" + pending.device_code;
        while (!stop.stop_requested()) {
            wake.wait_until(sleep_lock, stop, std::min(deadline, std::chrono::steady_clock::now() + interval), [] { return false; });
            if (stop.stop_requested())
                return;
            if (std::chrono::steady_clock::now() >= deadline)
                break;
            std::optional<response> answer;
            try {
                answer = post("/oauth/token", form);
            } catch (const std::exception&) {
                interval = std::min(interval * 2, std::chrono::seconds{60});
                continue;
            }
            if (answer->status == 200) {
                auto granted = json::read<token>(answer->body);
                if (!granted || granted->role != settings_.role.view() || !content::is_hash(granted->access_token) || !granted->expires_in ||
                    granted->expires_in > 300)
                    throw std::runtime_error("Invalid device registration ticket");
                const auto expires = enrollment::now() + granted->expires_in;
                durability::durable_private_write(root_ / "registration.json",
                                                  json::write(pending_registration{*granted, settings_.issuer, settings_.workspace, expires}));
                {
                    std::lock_guard lock{mutex_};
                    state_ = {.state = "registering", .expires_at = expires};
                }
                complete_registration(stop, *granted, machine);
                return;
            }
            auto error = json::read<json::object>(answer->body);
            auto code = error ? error->get("error").value_or(nullptr).to_string().value_or("") : "";
            if (code == "slow_down")
                interval += std::chrono::seconds{5};
            else if (code == "access_denied") {
                finish("denied");
                return;
            } else if (code == "expired_token")
                break;
            else if (code != "authorization_pending")
                throw std::runtime_error("Device authorization was refused");
        }
        finish("expired");
    }

    auto command(std::string_view action) -> std::string {
        try {
            if (action == "start") {
                {
                    std::lock_guard lock{mutex_};
                    if (state_.state == "pending" || state_.state == "registering")
                        return json::write(state_);
                }
                if (settings_.workspace.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos ||
                    instance_.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
                    throw std::invalid_argument("Invalid enrollment workspace or instance name");
                std::filesystem::remove(root_ / "registration.json");
                auto machine = secret();
                auto form = "client_id=fughetta-service&role=" + std::string{settings_.role.view()} + "&instance=" + instance_ +
                            "&workspace=" + settings_.workspace + "&machine_digest=" + content::hash_of(machine).str();
                auto answer = post("/oauth/device_authorization", std::move(form));
                auto pending = json::read<challenge>(answer.body);
                if (answer.status != 200 || !pending || !content::is_hash(pending->device_code) || pending->user_code.size() != 9 ||
                    !pending->verification_uri.starts_with("https://") || !pending->interval || pending->interval > 60 || !pending->expires_in ||
                    pending->expires_in > 1800)
                    throw std::runtime_error("Gateway refused device authorization");
                {
                    std::lock_guard lock{mutex_};
                    state_ = {.state = "pending",
                              .user_code = pending->user_code,
                              .verification_uri = pending->verification_uri,
                              .expires_at = enrollment::now() + pending->expires_in};
                }
                poll_ = std::jthread([this, pending = std::move(*pending), machine = std::move(machine)](std::stop_token stop) mutable {
                    try {
                        run(stop, std::move(pending), std::move(machine));
                    } catch (const std::exception& e) {
                        finish("error", e.what());
                    }
                });
            } else if (action != "status")
                throw std::invalid_argument("Unknown device administration command");
            std::lock_guard lock{mutex_};
            if (state_.state == "idle" && (worker_binding() || core_binding()))
                return json::write(view{.state = "paired"});
            return json::write(state_);
        } catch (const std::exception& error) {
            return json::write(view{.state = "error", .message = error.what()});
        }
    }

    config::device_enrollment settings_;
    std::filesystem::path root_;
    std::string instance_;
    builds::toolset tools_;
    std::map<std::string, toolchain::sdk, std::less<>> sdks_;
    config::worker_backend backend_;
    std::optional<durability::dir_lock> lock_;
    std::mutex mutex_;
    view state_;
    std::jthread poll_, admin_;
};
} // namespace pairing
