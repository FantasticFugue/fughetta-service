export module native;
import utility;
import number;
import std;
export import httpant.io;
import async;
import coroutine;
import affinity;
import process;
export import mpmc;

export namespace net = http::io::net;
export namespace io {
inline auto parse_endpoint(std::string_view text, std::optional<std::uint16_t> port = {}) -> net::ip::tcp::endpoint {
    auto invalid = [&] { return std::invalid_argument(std::format("expected endpoint '{}' as host:port", text)); };
    auto host = text;
    if (!port) {
        auto colon = text.rfind(':');
        if (colon == text.npos)
            throw invalid();
        const auto value = util::parse_number<std::uint16_t>(text.substr(colon + 1));
        if (!value)
            throw invalid();
        port = *value;
        host = text.substr(0, colon);
    }
    if (host.starts_with('[') && host.ends_with(']'))
        host = host.substr(1, host.size() - 2);
    std::error_code error;
    auto address = net::ip::make_address(host, error);
    if (error)
        throw invalid();
    return {address, *port};
}

using http::io::net::async_accept;
using http::io::net::async_connect;
using http::io::net::async_read;
using http::io::net::async_read_at;
using http::io::net::async_read_some;
using http::io::net::async_receive;
using http::io::net::async_receive_from;
using http::io::net::async_send;
using http::io::net::async_send_to;
using http::io::net::async_write;
using http::io::net::async_write_at;
using http::io::net::async_write_some;
using http::io::net::closed;
using http::io::net::open_file;

template <class source_type>
concept process_scheduler =
    execution::scheduler<source_type> && requires(source_type sch, const command& cmd, process_t<source_type>& p, std::span<std::byte> b) {
        requires std::move_constructible<process_t<source_type>>;
        { async_read_some(p, b) } -> execution::sender_of<std::size_t>;
        { async_wait(p) } -> execution::sender_of<std::int32_t>;
        { p.kill() } noexcept -> std::same_as<void>;
    };

template <class source_type>
concept stream = std::movable<source_type> && requires(source_type& s, std::span<std::byte> b, std::span<const std::byte> cb) {
    { async_read_some(s, net::buffer(b)) } -> execution::sender_of<std::size_t>;
    { async_write_some(s, net::buffer(cb)) } -> execution::sender_of<std::size_t>;
};

template <class scheduler_type> using socket_t = typename scheduler_type::socket_type;
template <class scheduler_type> using listener_t = typename scheduler_type::acceptor_type;
template <class source_type>
concept network_scheduler = execution::scheduler<source_type> && requires(source_type sch, socket_t<source_type>& sock, listener_t<source_type>& l) {
    requires stream<socket_t<source_type>>;
    requires std::movable<listener_t<source_type>>;
    { async_connect(sock, net::ip::tcp::endpoint{}) } -> execution::sender_of<>;
    { async_accept(l) } -> execution::sender_of<socket_t<source_type>, net::ip::tcp::endpoint>;
    { sock.get_scheduler() } -> std::same_as<source_type>;
    { l.get_scheduler() } -> std::same_as<source_type>;
    { sock.close() } noexcept -> std::same_as<void>;
    { l.close() } noexcept -> std::same_as<void>;
    { l.local_endpoint().port() } -> std::same_as<std::uint16_t>;
};

template <class source_type> using file_t = decltype(open_file(std::declval<source_type>(), std::declval<const std::filesystem::path&>()));
template <class source_type>
concept file_scheduler =
    execution::scheduler<source_type> && requires(source_type sch, file_t<source_type>& file, std::span<std::byte> b, std::span<const std::byte> cb) {
        requires std::movable<file_t<source_type>>;
        { async_read_at(file, b, std::uint64_t{}) } -> execution::sender_of<std::size_t>;
        { async_write_at(file, cb, std::uint64_t{}) } -> execution::sender_of<std::size_t>;
        { file.close() } noexcept -> std::same_as<void>;
    };
}

export namespace native {
using socket = http::io::net::basic_stream_socket<http::io::net::ip::tcp, concurrent::queue>;
using listener = http::io::net::basic_socket_acceptor<http::io::net::ip::tcp, concurrent::queue>;
using file = http::io::net::basic_file<concurrent::queue>;
using scheduler = http::io::net::basic_scheduler<concurrent::queue>;
using count_sender = http::io::net::detail::sender<concurrent::queue, std::size_t, http::io::net::detail::count_result>;

class process {
    struct waiting;

public:
    process(process&&) noexcept = default;
    auto operator=(process&&) noexcept -> process& = default;
    ~process() = default;
    auto pid() const noexcept -> std::int32_t { return s_->child.id(); }
    auto read_some(std::span<std::byte> into) -> count_sender {
        const auto& owner = s_->child.output();
        return {{.kind = native_io::operation::read,
                 .resource = {std::addressof(s_->engine.get())},
                 .file = owner->value,
                 .buffer = into.data(),
                 .size = into.size(),
                 .owner = owner},
                {}};
    }
    auto write_some(std::span<const std::byte> from) -> count_sender {
        const auto& owner = s_->child.input();
        return {{.kind = native_io::operation::write,
                 .resource = {std::addressof(s_->engine.get())},
                 .file = owner ? owner->value : native_io::invalid_handle,
                 .buffer = const_cast<std::byte*>(from.data()),
                 .size = from.size(),
                 .owner = owner},
                {}};
    }
    void close_input() noexcept { s_->child.close_input(); }
    auto wait() -> waiting { return waiting{*s_}; }
    void terminate() noexcept { s_->child.terminate(); }
    void kill() noexcept { s_->child.kill(); }
    static auto spawn(const http::io::net::basic_scheduler<concurrent::queue>& on, const io::command& command) -> process {
        return process{std::make_unique<state>(*on.engine(), native_process::child::spawn(*on.engine(), command))};
    }

private:
    struct state {
        std::reference_wrapper<native_io::engine<concurrent::queue>> engine;
        native_process::child child;
        std::atomic<bool> waiting{false};
    };
    explicit process(std::unique_ptr<state> state) : s_(std::move(state)) {}
    struct waiting {
        using sender_concept = execution::sender_t;
        using completion_signatures = execution::completion_signatures<execution::set_value_t(std::int32_t), execution::set_error_t(std::error_code),
                                                                       execution::set_error_t(std::exception_ptr), execution::set_stopped_t()>;
        std::reference_wrapper<state> s;
        auto get_env() const noexcept -> execution::completes_on<scheduler, execution::set_value_t>;
        template <class receiver_type> struct op : native_io::request {
            using operation_state_concept = execution::operation_state_t;
            receiver_type receiver;
            state& s;
            std::atomic<bool> killed{false};
            struct on_stop {
                op& self;
                void operator()() const noexcept {
                    self.killed.store(true, std::memory_order_release);
                    self.s.child.kill();
                }
            };
            using token = execution::stop_token_of_t<execution::env_of_t<receiver_type>>;
            std::optional<execution::stop_callback_for_t<token, on_stop>> watch;
            op(receiver_type r, state& state) : receiver(std::move(r)), s(state) {
                this->complete = [](native_io::request& request, std::int64_t, std::error_code error) noexcept {
                    auto& self = static_cast<op&>(request);
                    self.watch.reset();
                    if (error) {
                        self.s.waiting = false;
                        execution::set_error(std::move(self.receiver), error);
                        return;
                    }
                    auto code = self.s.child.reap();
                    self.s.waiting = false;
                    if (self.killed.load(std::memory_order_acquire))
                        execution::set_stopped(std::move(self.receiver));
                    else
                        execution::set_value(std::move(self.receiver), code);
                };
            }
            op(op&&) = delete;
            void start() & noexcept {
                if (s.waiting.exchange(true)) {
                    execution::set_error(std::move(receiver), std::make_error_code(std::errc::operation_in_progress));
                    return;
                }
                if (s.child.reaped()) {
                    s.waiting = false;
                    execution::set_error(std::move(receiver), std::make_error_code(std::errc::no_child_process));
                    return;
                }
                try {
                    watch.emplace(execution::get_stop_token(execution::get_env(receiver)), on_stop{*this});
                } catch (...) {
                    s.waiting = false;
                    execution::set_error(std::move(receiver), util::capture_current_exception());
                    return;
                }
                s.child.begin_wait(*this);
            }
        };
        template <execution::receiver receiver_type> auto connect(receiver_type receiver) const -> op<receiver_type> { return {std::move(receiver), s}; }
    };
    std::unique_ptr<state> s_;
};

inline auto process::waiting::get_env() const noexcept -> execution::completes_on<scheduler, execution::set_value_t> {
    return {scheduler{{std::addressof(s.get().engine.get())}}};
}

class context : public http::io::net::basic_io_context<concurrent::queue> {
public:
    context() = default;
    explicit context(cores::core_index core) { affinity::bind_current(core); }
};

static_assert(io::stream<socket>);
static_assert(io::context<context>);
static_assert(io::network_scheduler<scheduler>);
static_assert(io::file_scheduler<scheduler>);
static_assert(execution::timed_scheduler<scheduler>);
}

export template <> struct io::spawner<native::scheduler> {
    static auto spawn(const native::scheduler& on, const io::command& command) -> native::process { return native::process::spawn(on, command); }
};
static_assert(io::process_scheduler<native::scheduler>);
