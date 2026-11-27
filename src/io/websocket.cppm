export module websocket;
import utility;
import std;
import coroutine;
import http;
import native;
import constants;

export namespace web::ws {
using http::operator co_await;
auto random_mask() -> http::websocket::mask;
auto random_key() -> std::string;

// One reader and one writer share a scheduler. A write waits for the peer's
// transport; there is no detached output queue. Message boundaries disappear
// here so the jobs channel continues to consume a plain byte stream.
template <http::byte_stream S> class stream {
public:
    stream(S& socket, http::websocket::side side, std::span<const std::byte> pending = {}, http::websocket::limits limits = {})
        : state_(std::make_unique<state>(socket, side, limits)) {
        state_->decoder_.feed(pending);
    }

    auto read_some(std::span<std::byte> into) -> coroutine::task<std::size_t> {
        if (into.empty())
            co_return 0;
        for (;;) {
            if (state_->offset_ < state_->payload_.size()) {
                auto count = std::min(into.size(), state_->payload_.size() - state_->offset_);
                std::ranges::copy(std::span{state_->payload_}.subspan(state_->offset_, count), into.begin());
                state_->offset_ += count;
                co_return count;
            }
            auto frame = co_await read_frame();
            if (!frame)
                co_return 0;
            state_->payload_ = std::move(frame->payload);
            state_->offset_ = 0;
        }
    }

    auto read_message() -> coroutine::task<std::optional<std::vector<std::byte>>> {
        auto first = co_await read_frame();
        if (!first)
            co_return std::nullopt;
        auto message = std::move(first->payload);
        while (!first->final) {
            first = co_await read_frame();
            if (!first)
                co_return std::nullopt;
            message.append_range(first->payload);
        }
        co_return message;
    }

    auto write_message(std::span<const std::byte> payload) -> coroutine::task<> { co_await send(http::websocket::opcode::binary, payload); }

private:
    auto read_frame() -> coroutine::task<std::optional<http::websocket::frame>> {
        while (!state_->received_close_) {
            std::optional<http::websocket::frame> frame;
            std::exception_ptr failed;
            std::uint16_t status = 1002;
            try {
                frame = state_->decoder_.next();
            } catch (const http::websocket::failure& e) {
                status = e.status;
                failed = util::capture_current_exception();
            }
            if (failed) {
                std::array reason{std::byte(status >> 8), std::byte(status & 255)};
                co_await send(http::websocket::opcode::close, reason);
                std::rethrow_exception(failed);
            }
            if (!frame) {
                std::array<std::byte, 16384> bytes;
                auto count = co_await read(std::span{bytes}.first(std::min(bytes.size(), state_->decoder_.available())));
                if (!count)
                    throw std::runtime_error("WebSocket transport ended without a close frame");
                state_->decoder_.feed(std::span{bytes}.first(count));
                continue;
            }
            using enum http::websocket::opcode;
            if (frame->kind != pong)
                state_->received_at_ = std::chrono::steady_clock::now();
            if (frame->kind == ping) {
                co_await send(pong, frame->payload);
                continue;
            }
            if (frame->kind == pong) {
                if (state_->ping_nonce_ && std::ranges::equal(frame->payload, *state_->ping_nonce_)) {
                    state_->received_at_ = std::chrono::steady_clock::now();
                    state_->ping_nonce_.reset();
                }
                continue;
            }
            if (frame->kind == close) {
                state_->received_close_ = true;
                co_await send(close, frame->payload);
                break;
            }
            co_return frame;
        }
        co_return std::nullopt;
    }

public:
    auto write_some(std::span<const std::byte> from) -> coroutine::task<std::size_t> {
        if (from.empty())
            co_return 0;
        auto count = std::min<std::size_t>(from.size(), 16384);
        co_await send(http::websocket::opcode::binary, from.first(count));
        co_return count;
    }

    auto close(std::uint16_t status = 1000) -> coroutine::task<> {
        std::array reason{std::byte(status >> 8), std::byte(status & 255)};
        co_await send(http::websocket::opcode::close, reason);
    }
    auto received_at() const noexcept -> std::chrono::steady_clock::time_point { return state_->received_at_; }
    auto ping() -> coroutine::task<> {
        auto held = state_->output_.try_lock();
        if (!held)
            co_return;
        std::array<std::byte, 8> nonce;
        auto first = random_mask(), second = random_mask();
        std::ranges::copy(first, nonce.begin());
        std::ranges::copy(second, nonce.begin() + 4);
        state_->ping_nonce_ = nonce;
        co_await send_frame(http::websocket::opcode::ping, nonce);
    }

private:
    auto read(std::span<std::byte> bytes) -> http::task<std::size_t> {
        auto& stop = co_await http::current_stop_token();
        co_return co_await state_->socket_.async_read(bytes, stop);
    }
    auto write(std::span<const std::byte> bytes) -> http::task<std::size_t> {
        auto& stop = co_await http::current_stop_token();
        co_return co_await state_->socket_.async_write(bytes, stop);
    }
    auto send(http::websocket::opcode kind, std::span<const std::byte> payload) -> coroutine::task<> {
        auto held = co_await state_->output_.lock();
        co_await send_frame(kind, payload);
    }
    auto send_frame(http::websocket::opcode kind, std::span<const std::byte> payload) -> coroutine::task<> {
        if (state_->sent_close_) {
            if (kind == http::websocket::opcode::close)
                co_return;
            throw std::runtime_error("WebSocket is closing");
        }
        if (state_->received_close_ && kind != http::websocket::opcode::close)
            throw std::runtime_error("WebSocket peer has closed");
        if (kind == http::websocket::opcode::close)
            state_->sent_close_ = true;
        auto masking = state_->side_ == http::websocket::side::client ? std::optional{random_mask()} : std::nullopt;
        auto bytes = http::websocket::encode(kind, payload, true, masking);
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            auto count = co_await write(std::span<const std::byte>{bytes}.subspan(offset));
            if (!count)
                throw std::runtime_error("WebSocket write made no progress");
            offset += count;
        }
    }
    struct state {
        S& socket_;
        http::websocket::side side_;
        http::websocket::decoder decoder_;
        coroutine::mutex output_;
        std::vector<std::byte> payload_;
        std::size_t offset_ = 0;
        std::chrono::steady_clock::time_point received_at_ = std::chrono::steady_clock::now();
        bool sent_close_ = false, received_close_ = false;
        std::optional<std::array<std::byte, 8>> ping_nonce_;
        state(S& socket, http::websocket::side side, http::websocket::limits limits) : socket_(socket), side_(side), decoder_(side, limits) {}
    };
    std::unique_ptr<state> state_;
};

template <http::byte_stream S>
auto open_tunnel(S& transport, std::string scheme, std::string authority, std::string target, std::string_view protocol, std::optional<std::string> token = {},
                 http::websocket::limits limits = {}, http::headers headers = {}) -> coroutine::task<stream<S>> {
    http::v1::client client{transport};
    auto key = random_key();
    http::request head{.method = http::method::GET,
                       .target = std::move(target),
                       .scheme = std::move(scheme),
                       .authority = std::move(authority),
                       .fields = {{"connection", "Upgrade"},
                                  {"upgrade", "websocket"},
                                  {"sec-websocket-key", key},
                                  {"sec-websocket-version", "13"},
                                  {"sec-websocket-protocol", std::string{protocol}}}};
    if (token)
        head.fields.push_back({"authorization", "Bearer " + *token});
    head.fields.append_range(std::move(headers));
    auto response = co_await http::coroutine::upgrade(client, std::move(head));
    http::websocket::check_response(response.head, key, protocol);
    co_return stream<S>{transport, http::websocket::side::client, response.pending, limits};
}

template <http::byte_stream S>
auto open_worker_tunnel(S& transport, std::string scheme, std::string authority, std::string target, std::optional<std::string> token = {})
    -> coroutine::task<stream<S>> {
    co_return co_await open_tunnel(transport, std::move(scheme), std::move(authority), std::move(target), constants::worker_tunnel_protocol, std::move(token));
}

class worker_tunnel {
public:
    explicit worker_tunnel(native::socket peer) : peer_(std::move(peer)), transport_(peer_) {}
    worker_tunnel(const worker_tunnel&) = delete;
    auto operator=(const worker_tunnel&) -> worker_tunnel& = delete;

    void start(http::websocket::side side, std::span<const std::byte> pending) { stream_.emplace(transport_, side, pending); }

    auto handshake(std::string authority, std::optional<std::string> token) -> coroutine::task<> {
        stream_.emplace(co_await open_worker_tunnel(transport_, "http", std::move(authority), std::string{constants::worker_tunnel_path}, token));
    }

    auto watch(native::scheduler io) -> coroutine::task<> {
        struct disconnect {
            native::socket& peer;
            ~disconnect() { peer.close(); }
        } on_exit{peer_};
        using clock = std::chrono::steady_clock;
        auto next_ping = clock::now() + constants::worker_tunnel_idle / 2;
        while (peer_.is_open()) {
            auto now = clock::now();
            auto expires = stream_->received_at() + constants::worker_tunnel_idle;
            if (now >= expires)
                break;
            if (now >= next_ping) {
                if (!co_await coroutine::deadline(io, expires - now, stream_->ping()))
                    break;
                next_ping = clock::now() + constants::worker_tunnel_idle / 2;
                continue;
            }
            co_await execution::schedule_after(io, std::min(next_ping, expires) - now);
        }
    }

    auto socket() -> native::socket& { return peer_; }
    auto transport() -> web::stream<native::socket>& { return transport_; }
    auto bytes() -> stream<web::stream<native::socket>>& { return *stream_; }

private:
    native::socket peer_;
    web::stream<native::socket> transport_;
    std::optional<stream<web::stream<native::socket>>> stream_;
};
} // namespace web::ws
