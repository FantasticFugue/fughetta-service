export module launch;
export import std;
export import support;
export import native;
export import coroutine;
export import http;
export import json;
export import configuration;
import keyring;
import usage;
import utility;
import fields;

export namespace test {
void require(bool condition, std::string_view message) {
    if (!condition)
        throw std::runtime_error(std::string{message});
}

template <class Predicate> void eventually(Predicate predicate, std::chrono::seconds timeout = std::chrono::seconds{15}) {
    auto end = std::chrono::steady_clock::now() + timeout;
    do {
        if (predicate())
            return;
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    } while (std::chrono::steady_clock::now() < end);
    throw std::runtime_error("readiness deadline exceeded");
}

class child {
    native::context context_;
    native::process process_;
    std::mutex mutex_;
    std::string output_;
    std::promise<int> promise_;
    std::future<int> result_ = promise_.get_future();
    std::jthread thread_;
    bool reaped_ = false;

    auto drain() -> coroutine::task<> {
        std::array<std::byte, 4096> buffer;
        while (auto count = co_await io::async_read_some(process_, net::buffer(buffer))) {
            std::lock_guard guard{mutex_};
            output_.append(reinterpret_cast<const char*>(buffer.data()), count);
        }
    }

    auto collect() -> coroutine::task<int> {
        auto run = [this](coroutine::scope& tasks) -> coroutine::task<int> {
            tasks.spawn(drain());
            const auto result = co_await io::async_wait(process_);
            co_await tasks.join();
            co_return result;
        };
        co_return co_await coroutine::with_scope(run);
    }

public:
    explicit child(io::command command) : process_(io::spawn_process(context_.get_scheduler(), command)) {
        thread_ = std::jthread([this] {
            try {
                auto result = cores::run(context_, collect());
                if (!result)
                    throw std::runtime_error("child wait was stopped");
                promise_.set_value(*result);
            } catch (...) {
                promise_.set_exception(util::capture_current_exception());
            }
        });
    }
    ~child() {
        if (!reaped_) {
            process_.kill();
            if (thread_.joinable())
                thread_.join();
            std::cerr << output();
        }
    }
    auto output() -> std::string {
        std::lock_guard guard{mutex_};
        return output_;
    }
    auto finished() -> bool { return result_.wait_for(std::chrono::seconds{0}) == std::future_status::ready; }
    auto pid() const noexcept -> int { return process_.pid(); }
    auto wait(std::chrono::seconds timeout = std::chrono::seconds{10}) -> int {
        if (result_.wait_for(timeout) != std::future_status::ready) {
            process_.kill();
            thread_.join();
            throw std::runtime_error("child exit deadline exceeded: " + output());
        }
        thread_.join();
        reaped_ = true;
        return result_.get();
    }
    auto stop(std::chrono::seconds timeout = std::chrono::seconds{10}) -> int {
        process_.terminate();
        return wait(timeout);
    }
};

auto port() -> std::uint16_t {
    struct allocator {
        native::context context;
        std::mutex mutex;
        std::vector<native::datagram> leases;
        unsigned next = 16384 + std::random_device{}() % 16384;
    };
    static allocator ports;
    std::lock_guard guard{ports.mutex};
    for (unsigned attempt = 0; attempt < 16384; ++attempt) {
        auto candidate = static_cast<std::uint16_t>(ports.next);
        ports.next = ports.next == 32767 ? 16384 : ports.next + 1;
        try {
            native::datagram reservation{ports.context.get_scheduler(), net::ip::udp::endpoint{net::ip::address_v4{}, candidate}};
            // Probe without reuse options so existing listeners are rejected even
            // when they enable SO_REUSEPORT. The child binds this loopback address.
            native::listener probe{ports.context.get_scheduler(), {net::ip::address_v4::loopback(), candidate}, false};
            // Keep the UDP lease until process exit so parallel allocators cannot
            // reuse this number while the child takes ownership of its TCP port.
            ports.leases.push_back(std::move(reservation));
            return candidate;
            // NOLINTNEXTLINE(bugprone-empty-catch): port already taken; try the next candidate
        } catch (const std::system_error&) {
        }
    }
    throw std::runtime_error("test port range exhausted");
}

void ready(child& process, std::uint16_t port) {
    eventually([&] {
        require(!process.finished(), "entry exited: " + process.output());
        try {
            native::context context;
            auto peer = cores::run(context, io::connect(context.get_scheduler(), {net::ip::address_v4{{127, 0, 0, 1}}, port}));
            return peer.has_value();
        } catch (const std::system_error&) {
            return false;
        }
    });
}

class listener {
    cores::io_context<native::context> context_{1};
    std::jthread thread_;
    net::ip::tcp::endpoint endpoint_;

public:
    explicit listener(util::move_only_function<coroutine::task<>(native::scheduler&, native::socket)> serve) {
        std::promise<net::ip::tcp::endpoint> promise;
        auto result = promise.get_future();
        thread_ = std::jthread([this, &promise, serve = std::move(serve)]() mutable {
            auto run_core = [&](native::scheduler& scheduler, std::size_t) -> coroutine::task<> {
                auto acceptor = native::listener{scheduler, {net::ip::address_v4::loopback(), 0}};
                promise.set_value({net::ip::address_v4{{127, 0, 0, 1}}, acceptor.local_endpoint().port()});
                auto run_tasks = [&](coroutine::scope& tasks) -> coroutine::task<> {
                    for (;;) {
                        auto [connection, peer] = co_await net::async_accept(acceptor);
                        tasks.spawn(serve(scheduler, std::move(connection)));
                    }
                };
                co_await coroutine::with_scope(std::move(run_tasks));
            };
            context_.run(std::move(run_core));
        });
        endpoint_ = result.get();
    }
    ~listener() {
        context_.stop();
        thread_.join();
    }
    auto endpoint() const -> net::ip::tcp::endpoint { return endpoint_; }
};

struct response {
    int status;
    std::string body;
};
inline constexpr auto request_timeout = std::chrono::seconds{30};
auto request(std::uint16_t port, http::method method, std::string path, std::string body = {}, std::string token = "sk_test",
             std::chrono::seconds timeout = request_timeout) -> response {
    native::context context;
    auto run = [&]() -> coroutine::task<response> {
        auto peer = co_await io::connect(context.get_scheduler(), {net::ip::address_v4{{127, 0, 0, 1}}, port});
        http_stream stream{peer};
        http::v1::client client{stream};
        http::request head{
            .method = method, .target = std::move(path), .scheme = "http", .authority = "localhost", .fields = {{"content-type", "application/json"}}};
        if (!token.empty())
            head.fields.push_back({"authorization", "Bearer " + token});
        auto result = co_await http::coroutine::fetch(client, std::move(head), std::string_view{body});
        co_return response{result.head.status.code(), std::string{result.text()}};
    };
    auto scheduler = context.get_scheduler();
    auto result = cores::run(context, coroutine::deadline(scheduler, timeout, run()));
    require(result && result->has_value(), "HTTP deadline exceeded");
    return std::move(**result);
}

template <class T> auto decode(std::string_view text) -> T {
    auto parsed = json::read<T, json::defaults>(text);
    require(bool(parsed), "invalid response: " + std::string{text});
    return std::move(*parsed);
}
auto save(std::uint16_t port, std::string path, std::string value) -> response {
    auto current = request(port, http::method::GET, path);
    require(current.status == 200, current.body);
    struct revision {
        std::uint64_t revision = 0;
    };
    return request(port, http::method::PUT, path, std::format(R"({{"revision":{},"value":{}}})", decode<revision>(current.body).revision, value));
}
// Moves what the agent plugin supplies out of a test's tool arguments into the call's _meta: the project, the agent, its parent
// agent and the operation number. A test names agents, not handles; one that names none is the caller's default agent.
// A tool input's arguments with the fields the plugin supplies under their `_meta` keys. A test names the calling agent in
// the handle field; the service binds the agent to its handle.
template <class In> auto args(const In& input) -> std::string {
    auto value = json::to_value(input);
    auto& fields = std::get<json::object>(value.get());
    std::apply(
        [&](const auto&... field) {
            (
                [&] {
                    using field_type = std::remove_cvref_t<decltype(field)>;
                    if constexpr (requires { field_type::meta_key; })
                        if (!field.value().empty())
                            fields[std::string{field_type::meta_key}] = field.value();
                }(),
                ...);
        },
        meta::members(const_cast<In&>(input)));
    return json::write(value);
}
auto plugin_meta(std::string& args) -> json::object {
    json::object meta{{"fughetta/structured", true}};
    auto value = decode<json::value>(args);
    auto* fields = std::get_if<json::object>(&value.get());
    if (!fields)
        return meta;
    for (auto [key, name] : {std::pair{"project", "fughetta/project"}, std::pair{"agent", "fughetta/agent"}, std::pair{"parent", "fughetta/parent"},
                             std::pair{"operation_id", "fughetta/operation"}})
        if (auto found = fields->find(key); found != fields->end()) {
            meta[name] = found->second;
            fields->erase(found);
        }
    for (auto found = fields->begin(); found != fields->end();)
        if (found->first.starts_with("fughetta/")) {
            meta[found->first] = found->second;
            found = fields->erase(found);
        } else
            ++found;
    args = json::write(value);
    return meta;
}
auto tool(std::uint16_t port, std::string name, std::string args, bool error = false, std::string credential = "sk_test",
          std::chrono::seconds timeout = request_timeout) -> std::string {
    const auto endpoint = "/mcp";
    struct payload {
        struct block {
            std::string text;
        };
        bool isError = false;
        std::vector<block> content;
        std::optional<json::value> structuredContent;
    };
    struct reply {
        std::optional<payload> result;
    };
    // The configuration endpoint names its project in the arguments; only project tools take it from the plugin.
    auto meta = endpoint == std::string_view{"/mcp"} ? plugin_meta(args) : json::object{{"fughetta/structured", true}};
    for (;;) {
        auto response = request(port, http::method::POST, endpoint,
                                std::format(R"({{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{{"name":"{}","arguments":{},"_meta":{}}}}})", name,
                                            args, json::write(meta)),
                                credential, timeout);
        require(response.status == 200, response.body);
        auto parsed = decode<reply>(response.body);
        require(parsed.result && parsed.result->content.size() == 1 && parsed.result->structuredContent, response.body);
        require(parsed.result->isError == error, name + " " + args + " => " + response.body);
        if (error)
            return response.body;
        // A run that outlasts its short budget answers with a job name; wait for it and answer with its result.
        auto result = parsed.result->structuredContent.value();
        if (name == "run" || name == "wait_for") {
            const auto fields = result.to_object();
            auto job = fields ? fields->get("job") : std::nullopt;
            if (name == "wait_for" && job)
                result = *job;
            const auto view = result.to_object();
            if (view && !view->get("conclusion") && view->get("job")) {
                name = "wait_for";
                args = json::write(json::object{{"job", *view->get("job")}});
                continue;
            }
        }
        return json::write(result);
    }
}
inline constexpr std::string_view project = "/api/v1/projects/app";
auto worldline(std::uint16_t port, std::string project, std::string action, std::string fields = {}, bool error = false) -> std::string {
    auto response = request(port, http::method::POST, "/api/v1/projects/" + project + "/source",
                            std::format(R"({{"project":{},"action":{}{}}})", json::write(project), json::write(action), fields.empty() ? "" : "," + fields));
    require(error ? response.status >= 400 : response.status == 200, response.body);
    return response.body;
}
auto source_version(std::uint16_t port, const std::string& project) -> std::string {
    struct revision {
        std::string version;
    };
    return decode<revision>(worldline(port, project, "inspect")).version;
}
auto document(const std::filesystem::path& root, std::uint16_t http, std::uint16_t source) -> config::document {
    config::document doc;
    doc.server.http_port = http;
    doc.server.worker_port = port();
    doc.server.source = std::format("127.0.0.1:{}", source);
    doc.server.storage = (root / "state").string();
    doc.server.auth.tokens = {{.name = "tester", .hash = keyring::hash("sk_test")}};
    doc.projects["app"] = {};
    return doc;
}
auto command(std::filesystem::path binary, std::filesystem::path root, std::vector<std::string> args = {}) -> io::command {
    args.insert(args.begin(), binary.string());
    return {.argv = std::move(args), .cwd = std::move(root)};
}
auto service_command(std::filesystem::path binary, std::filesystem::path root, std::vector<std::string> args = {}) -> io::command {
    auto out = command(std::move(binary), std::move(root), std::move(args));
    out.cooperative_stop = true;
    return out;
}
auto role_command(std::filesystem::path binary, std::filesystem::path root, std::string role, std::vector<std::string> args = {}) -> io::command {
    args.insert(args.begin(), {"--role", std::move(role)});
    return service_command(std::move(binary), std::move(root), std::move(args));
}
auto gateway_command(std::filesystem::path binary, std::filesystem::path root, std::vector<std::string> args = {}) -> io::command {
    return role_command(std::move(binary), std::move(root), "gateway", std::move(args));
}
auto source_command(std::filesystem::path binary, std::filesystem::path root, std::vector<std::string> args = {}) -> io::command {
    return role_command(std::move(binary), std::move(root), "source", std::move(args));
}
auto worker_command(std::filesystem::path binary, std::filesystem::path root, std::vector<std::string> args = {}) -> io::command {
    return role_command(std::move(binary), std::move(root), "worker", std::move(args));
}
} // namespace test
