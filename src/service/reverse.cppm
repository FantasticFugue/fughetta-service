export module reverse;

import std;
import configuration;
import coroutine;
import http;
import httpant.tls;
import json;
import native;
import number;
import resolver;
import tls;
import websocket;

export namespace reverse {
struct binding {
    std::string workspace_id, credential, gateway;
};

struct handoff {
    util::function_ref<void()> begin;
    util::function_ref<bool()> idle;
    util::function_ref<void()> end;
};
} // namespace reverse

namespace reverse {
enum class frame : std::uint8_t { open = 1, response, data, end, cancel, credit, heartbeat, drain, drained };
constexpr std::size_t chunk_size = 16384, header_limit = 65536, body_limit = 8u << 20;
using fields = std::vector<std::pair<std::string, std::string>>;

struct request {
    std::string method, target;
    fields headers;
    bool upgrade;
};

struct response {
    int status;
    fields headers;
};

auto number(std::span<const std::byte> bytes) -> std::uint32_t {
    std::uint32_t result = 0;
    for (const auto byte : bytes.first(4))
        result = (result << 8) | std::to_integer<std::uint8_t>(byte);
    return result;
}

auto bytes(std::uint32_t value) -> std::array<std::byte, 4> {
    return {std::byte(value >> 24), std::byte(value >> 16), std::byte(value >> 8), std::byte(value)};
}

template <class T> class mailbox {
public:
    auto send(T value) -> bool {
        if (value_)
            return false;
        value_.emplace(std::move(value));
        if (wake_)
            wake_->request_stop();
        return true;
    }

    auto read(native::scheduler& io) -> coroutine::task<T> {
        if (!value_) {
            auto parent = co_await coroutine::current_token;
            wake_.emplace();
            auto stop = [&] { wake_->request_stop(); };
            {
                execution::stop_callback_for_t<coroutine::stop_token, decltype(stop)> link{parent, stop};
                auto hold = [&]() -> coroutine::task<> { co_await execution::schedule_after(io, std::chrono::hours{24}); };
                co_await coroutine::under(wake_->get_token(), hold());
            }
            wake_.reset();
            if (parent.stop_requested())
                co_await coroutine::stop;
            if (!value_)
                throw std::runtime_error("Core tunnel stream timed out");
        }
        auto value = std::move(*value_);
        value_.reset();
        co_return value;
    }

private:
    std::optional<T> value_;
    std::optional<coroutine::stop_source> wake_;
};

struct channel {
    coroutine::stop_source stop;
    mailbox<bool> credit;
    mailbox<std::vector<std::byte>> upload;
    bool worker = false, peer_cancelled = false;
};

template <class S> class connection {
public:
    connection(native::scheduler& io, S& wire, const config::server& local, handoff transfer) : io_(io), wire_(wire), local_(local), transfer_(transfer) {}

    auto run() -> coroutine::task<> {
        auto main = [&](coroutine::scope& children) -> coroutine::task<> {
            children.spawn(renew());
            while (auto message = co_await wire_.read_message()) {
                const std::span packet{*message};
                if (packet.size() < 5)
                    throw std::runtime_error("Incomplete Core tunnel frame");
                const auto kind = static_cast<frame>(packet.front());
                const auto id = number(packet.subspan(1));
                const auto payload = packet.subspan(5);
                if (kind == frame::heartbeat && id == 0 && payload.empty()) {
                    renewed_ = std::chrono::steady_clock::now();
                    continue;
                }
                if (kind == frame::drain && id == 0 && payload.empty()) {
                    if (!std::exchange(draining_, true))
                        children.spawn(drain());
                    continue;
                }
                if (id == 0)
                    throw std::runtime_error("Invalid Core tunnel stream");
                if (kind == frame::open) {
                    if (draining_ || streams_.size() >= 32 || streams_.contains(id) || payload.size() < 4)
                        throw std::runtime_error("Invalid Core tunnel request");
                    const auto length = number(payload);
                    if (length > header_limit || length > payload.size() - 4 || payload.size() - 4 - length > body_limit)
                        throw std::runtime_error("Core tunnel request exceeds its limits");
                    const auto meta = payload.subspan(4, length);
                    auto request = json::read<reverse::request>(std::string_view{reinterpret_cast<const char*>(meta.data()), meta.size()});
                    if (!request || !request->target.starts_with('/') || request->target.starts_with("//"))
                        throw std::runtime_error("Invalid Core tunnel request metadata");
                    auto stream = std::make_shared<channel>();
                    stream->worker = request->upgrade;
                    streams_.emplace(id, stream);
                    std::vector<std::byte> body(payload.begin() + 4 + length, payload.end());
                    children.spawn(serve(id, std::move(stream), std::move(*request), std::move(body)));
                    continue;
                }
                const auto found = streams_.find(id);
                if (found == streams_.end())
                    continue;
                auto stream = found->second;
                if (kind == frame::cancel && payload.empty()) {
                    stream->peer_cancelled = true;
                    stream->stop.request_stop();
                } else if (kind == frame::credit && payload.empty()) {
                    if (!stream->credit.send(true))
                        stream->stop.request_stop();
                } else if (kind == frame::data && stream->worker && !payload.empty() && payload.size() <= chunk_size) {
                    if (!stream->upload.send({payload.begin(), payload.end()}))
                        stream->stop.request_stop();
                } else {
                    stream->stop.request_stop();
                }
            }
        };
        co_await coroutine::with_scope(main);
    }

private:
    auto send(frame kind, std::uint32_t id = 0, std::span<const std::byte> payload = {}) -> coroutine::task<> {
        std::vector<std::byte> packet;
        packet.reserve(5 + payload.size());
        packet.push_back(std::byte(kind));
        packet.append_range(bytes(id));
        packet.append_range(payload);
        co_await wire_.write_message(packet);
    }

    auto renew() -> coroutine::task<> {
        for (;;) {
            co_await send(frame::heartbeat);
            co_await execution::schedule_after(io_, std::chrono::seconds{15});
            if (std::chrono::steady_clock::now() - renewed_ >= std::chrono::seconds{30}) {
                co_await wire_.close();
                throw std::runtime_error("Core route lease was not renewed");
            }
        }
    }

    auto drain() -> coroutine::task<> {
        transfer_.begin();
        struct shutdown {
            handoff& transfer;
            ~shutdown() { transfer.end(); }
        } stop{transfer_};
        while (!transfer_.idle())
            co_await execution::schedule_after(io_, std::chrono::milliseconds{50});
        co_await send(frame::drained);
    }

    auto head(std::uint32_t id, response result) -> coroutine::task<> {
        const auto text = json::write(result);
        if (text.size() > header_limit)
            throw std::runtime_error("Core tunnel response headers exceed their limit");
        co_await send(frame::response, id, std::as_bytes(std::span{text}));
    }

    auto upload(std::uint32_t id, channel& stream, auto& remote) -> coroutine::task<> {
        try {
            for (;;) {
                co_await send(frame::credit, id);
                const auto data = co_await stream.upload.read(io_);
                auto pending = std::span<const std::byte>{data};
                while (!pending.empty()) {
                    const auto sent = co_await remote.write_some(pending);
                    if (!sent)
                        throw std::runtime_error("Worker tunnel stopped accepting data");
                    pending = pending.subspan(sent);
                }
            }
        } catch (const std::exception&) {
            stream.stop.request_stop();
        }
    }

    auto worker(std::uint32_t id, channel& stream, web::stream<native::socket>& transport, const request& input) -> coroutine::task<> {
        if (input.target != "/workers/tunnel" || input.method != "GET")
            throw std::runtime_error("Invalid Worker route");
        auto remote = co_await web::ws::open_worker_tunnel(transport, "http", std::format("127.0.0.1:{}", local_.remote_worker_port), input.target,
                                                           local_.auth.front_token);
        co_await head(id, {.status = 101, .headers = {}});
        auto traffic = [&](coroutine::scope& children) -> coroutine::task<> {
            children.spawn(upload(id, stream, remote));
            std::array<std::byte, chunk_size> data;
            while (const auto read = co_await remote.read_some(data)) {
                co_await stream.credit.read(io_);
                co_await send(frame::data, id, std::span{data}.first(read));
            }
        };
        co_await coroutine::with_scope(traffic);
    }

    auto forward(std::uint32_t id, channel& stream, web::stream<native::socket>& transport, request input, std::span<const std::byte> bytes)
        -> coroutine::task<> {
        using http::operator co_await;
        const auto method = http::method::parse(input.method);
        if (!method)
            throw std::runtime_error("Invalid Core tunnel HTTP method");
        http::request outgoing{.method = *method,
                               .target = std::move(input.target),
                               .scheme = "http",
                               .authority = std::format("127.0.0.1:{}", local_.http_port),
                               .fields = {{"authorization", "Bearer " + *local_.auth.front_token}, {"connection", "close"}}};
        for (auto& [name, value] : input.headers)
            if (name != "authorization" && name != "host" && name != "content-length" && name != "transfer-encoding")
                outgoing.fields.push_back({std::move(name), std::move(value)});
        http::v1::client client{transport};
        http::complete_request<decltype(client)>(outgoing, bytes.size());
        http::span_body body{bytes};
        auto incoming = co_await http::coroutine::request(client, std::move(outgoing), body);
        response result{.status = incoming.head.status.code(), .headers = {}};
        for (auto& field : incoming.head.fields)
            if (field.name != "connection" && field.name != "transfer-encoding")
                result.headers.emplace_back(std::move(field.name), std::move(field.value));
        co_await head(id, std::move(result));
        std::array<std::byte, chunk_size> data;
        while (const auto read = co_await http::coroutine::read(incoming.body, data)) {
            co_await stream.credit.read(io_);
            co_await send(frame::data, id, std::span{data}.first(read));
        }
    }

    auto serve(std::uint32_t id, std::shared_ptr<channel> stream, request input, std::vector<std::byte> body) -> coroutine::task<> {
        auto parent = co_await coroutine::current_token;
        auto cancel = [&] { stream->stop.request_stop(); };
        execution::stop_callback_for_t<coroutine::stop_token, decltype(cancel)> link{parent, cancel};
        auto request = [&]() -> coroutine::task<> {
            auto endpoint = input.upgrade ? net::ip::tcp::endpoint{net::ip::address_v4::loopback(), local_.remote_worker_port}
                                          : io::parse_endpoint(local_.http_bind, local_.http_port);
            if (!input.upgrade && endpoint.address().is_unspecified())
                endpoint = {endpoint.address().is_v4() ? net::ip::address{net::ip::address_v4::loopback()} : net::ip::address{net::ip::address_v6::loopback()},
                            local_.http_port};
            auto socket = co_await io::connect(io_, endpoint);
            web::stream transport{socket};
            if (input.upgrade)
                co_await worker(id, *stream, transport, input);
            else
                co_await forward(id, *stream, transport, std::move(input), body);
        };
        bool failed = false;
        try {
            const bool served = co_await coroutine::under(stream->stop.get_token(), request());
            if (served)
                co_await send(frame::end, id);
            else
                failed = !stream->peer_cancelled;
        } catch (const std::exception& error) {
            if (!stream->peer_cancelled && !parent.stop_requested())
                logging::warn(std::format("Core tunnel request failed: {}", error.what()));
            failed = true;
        }
        streams_.erase(id);
        if (failed && !parent.stop_requested())
            co_await send(frame::cancel, id);
    }

    native::scheduler& io_;
    S& wire_;
    const config::server& local_;
    handoff transfer_;
    std::unordered_map<std::uint32_t, std::shared_ptr<channel>> streams_;
    std::chrono::steady_clock::time_point renewed_ = std::chrono::steady_clock::now();
    bool draining_ = false;
};

auto connect(native::scheduler& io, const binding& route, const config::server& local, const std::string& storage, handoff transfer) -> coroutine::task<> {
    using http::operator co_await;
    const auto address = tls::address::parse(route.gateway);
    auto endpoint = co_await resolver::resolve(io, address.host, util::parse_number<std::uint16_t>(address.port).value());
    auto socket = co_await io::connect(io, endpoint);
    web::stream transport{socket};
    http::tls::context certificates{false};
    certificates.trust("");
    http::tls::stream secure{transport, certificates, "http/1.1"};
    secure.hostname(address.host);
    const std::size_t max_message = body_limit + header_limit + 9;
    const http::websocket::limits limits{.frame_bytes = max_message, .message_bytes = max_message, .buffer_bytes = max_message + 14};
    auto handshake = [&]() -> coroutine::task<web::ws::stream<decltype(secure)>> {
        co_await secure.handshake(false, "http/1.1");
        http::headers headers{{"x-fughetta-storage", storage}};
        co_return co_await web::ws::open_tunnel(secure, "https", address.authority, address.target, "fughetta-core", route.credential, limits,
                                                std::move(headers));
    };
    auto wire = co_await coroutine::deadline(io, std::chrono::seconds{15}, handshake());
    if (!wire)
        throw std::runtime_error("Core tunnel handshake timed out");
    connection relay{io, *wire, local, transfer};
    co_await relay.run();
    co_await secure.close();
}
} // namespace reverse

export namespace reverse {
auto run(native::scheduler& io, const binding& route, const config::server& local, std::string storage, handoff transfer) -> coroutine::task<> {
    auto retry = std::chrono::seconds{1};
    for (;;) {
        try {
            co_await connect(io, route, local, storage, transfer);
            retry = std::chrono::seconds{1};
        } catch (const std::exception& error) {
            logging::warn(std::format("Core tunnel: {}", error.what()));
        }
        co_await execution::schedule_after(io, retry);
        retry = std::min(retry * 2, std::chrono::seconds{30});
    }
}
} // namespace reverse
