export module http;
import ada;
import std;
import utility;
import number;
import coroutine;
import native;
import async;
import meta;
import constants;
export import httpant;

export namespace web {
enum class verb : std::uint8_t { get, post, put, patch, delete_, options, head, unknown };

constexpr auto verb_name(verb v) noexcept -> std::string_view {
    switch (v) {
    case verb::get:
        return "GET";
    case verb::post:
        return "POST";
    case verb::put:
        return "PUT";
    case verb::patch:
        return "PATCH";
    case verb::delete_:
        return "DELETE";
    case verb::options:
        return "OPTIONS";
    case verb::head:
        return "HEAD";
    case verb::unknown:
        return "";
    }
    return "";
}

constexpr auto parse_verb(std::string_view m) noexcept -> verb {
    if (m == "GET")
        return verb::get;
    if (m == "POST")
        return verb::post;
    if (m == "PUT")
        return verb::put;
    if (m == "PATCH")
        return verb::patch;
    if (m == "DELETE")
        return verb::delete_;
    if (m == "OPTIONS")
        return verb::options;
    if (m == "HEAD")
        return verb::head;
    return verb::unknown;
}

template <io::stream source_type> using stream = http::stream<source_type>;

namespace detail {
inline constexpr std::size_t block_size = 16 * 1024;
using blocks = http::memory::block_pool<block_size, 1024>;
}

template <http::window_body Body, std::invocable<std::string_view, bool> Consumer>
auto consume_body(Body& body, std::size_t limit, Consumer consume) -> http::task<void> {
    auto& stop = co_await http::current_stop_token();
    while (!body.consumed()) {
        const auto bytes = co_await body.async_window(std::min(limit, detail::block_size - 1) + 1, stop);
        if (bytes.size() > limit)
            throw std::length_error("expected a request body within the size limit");
        if (bytes.empty())
            break;
        limit -= bytes.size();
        const auto chunk = util::text_of(bytes);
        if constexpr (std::is_void_v<std::invoke_result_t<Consumer&, std::string_view, bool>>)
            consume(chunk, body.consumed());
        else
            co_await consume(chunk, body.consumed());
    }
}

class request_body {
public:
    request_body() = default;
    explicit request_body(std::string_view borrowed) : single_(borrowed), size_(borrowed.size()) {}

    auto size() const noexcept -> std::size_t { return size_; }
    auto chunks() const noexcept -> std::span<const std::string_view> {
        if (!parts_.empty())
            return parts_;
        return {&single_, size_ ? 1u : 0u};
    }

    auto text() -> std::string_view {
        if (parts_.size() == 1)
            return parts_.front();
        if (!parts_.empty()) {
            allocate(size_);
            auto* out = flat_.get();
            for (auto part : parts_) {
                std::memcpy(out, part.data(), part.size());
                out += part.size();
            }
            parts_.clear();
            blocks_.clear();
            retained_.clear();
            single_ = {flat_.get(), size_};
        }
        return single_;
    }

    auto padded() -> std::span<char> {
        if (parts_.size() == 1 && !blocks_.empty() && size_ <= detail::block_size - padding_)
            return {util::bytes_as<char>(blocks_.front().bytes()).data(), size_ + padding_};
        text();
        if (flat_)
            return {flat_.get(), size_ + padding_};
        return {};
    }

    template <http::window_body Body> auto read(Body& body, std::size_t limit, std::size_t contiguous = 0) -> http::task<void> {
        *this = request_body{};
        return consume_body(body, limit, [this, &body, contiguous = contiguous <= limit ? contiguous : 0](std::string_view chunk, bool last) {
            if constexpr (requires { body.retain_window(); }) {
                if (!contiguous && (!last || size_)) {
                    retained_.push_back(body.retain_window());
                    parts_.push_back(chunk);
                    size_ += chunk.size();
                    return;
                }
            }
            receive(chunk, last, contiguous);
        });
    }

private:
    static constexpr std::size_t padding_ = 4;
    void receive(std::string_view chunk, bool last, std::size_t contiguous) {
        if (!size_ && last) {
            single_ = chunk;
            size_ = chunk.size();
        } else if (contiguous > detail::block_size - padding_) {
            if (size_ + chunk.size() > contiguous)
                throw std::length_error("expected the request body within its content-length");
            if (!flat_)
                allocate(contiguous);
            std::memcpy(flat_.get() + size_, chunk.data(), chunk.size());
            size_ += chunk.size();
            single_ = {flat_.get(), size_};
        } else {
            append(chunk);
        }
    }

    void allocate(std::size_t n) {
        if (n > std::numeric_limits<std::size_t>::max() - padding_)
            throw std::length_error("expected a request body size that fits in memory");
        flat_ = std::make_unique_for_overwrite<char[]>(n + padding_);
    }

    void append(std::string_view chunk) {
        while (!chunk.empty()) {
            if (parts_.empty() || parts_.back().size() == detail::block_size) {
                auto& block = blocks_.emplace_back(detail::blocks::acquire());
                parts_.emplace_back(util::bytes_as<const char>(block.bytes()).data(), 0);
            }
            auto& part = parts_.back();
            auto output = blocks_.back().bytes().subspan(part.size());
            const auto n = std::min(output.size(), chunk.size());
            std::memcpy(output.data(), chunk.data(), n);
            part = {part.data(), part.size() + n};
            size_ += n;
            chunk.remove_prefix(n);
        }
    }

    std::string_view single_{};
    std::size_t size_{};
    std::vector<http::memory::block, http::memory::pool_allocator<http::memory::block>> blocks_;
    std::vector<http::v1::window_owner, http::memory::pool_allocator<http::v1::window_owner>> retained_;
    std::vector<std::string_view, http::memory::pool_allocator<std::string_view>> parts_;
    std::unique_ptr<char[]> flat_;
};

template <class server_type, class token_type, std::convertible_to<std::string_view> Text>
auto respond(server_type& server, token_type token, http::response head, Text storage) -> coroutine::task<> {
    const std::string_view text{storage};
    if (http::status_allows_body(head.status) && !http::find_header(head.fields, "content-length"))
        head.fields.push_back({"content-length", std::to_string(text.size())});
    auto bytes = std::as_bytes(std::span{text});
    http::span_body body{bytes};
    bool stopped = false;
    try {
        co_await http::coroutine::respond(server, std::move(token), std::move(head), body);
    } catch (const http::stopped&) {
        stopped = true;
    }
    if (stopped)
        co_await coroutine::stop;
}

template <class server_type, class token_type, http::body_stream body_type>
auto respond_stream(server_type& server, token_type token, http::response head, body_type& body) -> coroutine::task<> {
    bool stopped = false;
    try {
        co_await http::coroutine::respond(server, std::move(token), std::move(head), body);
    } catch (const http::stopped&) {
        stopped = true;
    }
    if (stopped)
        co_await coroutine::stop;
}

inline auto json(http::status status = 200) -> http::response { return {.status = status, .fields = {{"content-type", "application/json"}}}; }

class payload {
public:
    payload() = default;
    payload(std::string text) : data_(std::move(text)) {}
    payload(std::shared_ptr<const std::string> bytes) : data_(std::move(bytes)) {}

    auto view() const noexcept -> std::string_view {
        if (const auto* text = std::get_if<std::string>(&data_))
            return *text;
        const auto& bytes = std::get<std::shared_ptr<const std::string>>(data_);
        return bytes ? std::string_view{*bytes} : std::string_view{};
    }
    operator std::string_view() const noexcept { return view(); }

private:
    std::variant<std::string, std::shared_ptr<const std::string>> data_;
};

struct reply {
    http::response head;
    payload body{};
};

inline auto json_reply(http::status status, std::string body) -> reply { return {.head = json(status), .body = std::move(body)}; }

inline auto header(const http::request& req, std::string_view name) -> std::optional<std::string_view> { return http::find_header(req.fields, name); }

class event_stream {
    struct resume {
        std::coroutine_handle<> handle;
        void operator()() const noexcept { handle.resume(); }
    };
    using notification = cores::detail::notification<native::scheduler, resume>;
    static constexpr auto capacity_ = constants::event_stream_buffer_bytes;
    static constexpr auto slots_ = (capacity_ + detail::block_size - 1) / detail::block_size + 1;

    struct sink {
        event_stream& owner;
        void append(std::string_view text) {
            if (text.size() > owner.limit_ - owner.pending_)
                throw std::length_error("expected room in the event stream queue");
            while (!text.empty()) {
                const auto end = owner.offset_ + owner.pending_;
                auto& block = owner.queue_[(owner.first_ + end / detail::block_size) % slots_];
                if (!block)
                    block = detail::blocks::acquire();
                auto bytes = block.bytes().subspan(end % detail::block_size);
                const auto n = std::min(bytes.size(), text.size());
                std::memcpy(bytes.data(), text.data(), n);
                text.remove_prefix(n);
                owner.pending_ += n;
            }
        }
    };

    template <class writer_type> void publish(writer_type&& write) {
        std::optional<std::reference_wrapper<notification>> h;
        {
            std::lock_guard lock(mutex_);
            if (closed_)
                return;
            sink out{*this};
            try {
                write(out);
            } catch (...) {
                queue_ = {};
                pending_ = 0;
                closed_ = true;
                error_ = std::current_exception();
            }
            if (pending_ || closed_)
                h = std::exchange(waiter_, {});
        }
        if (h)
            h->get().start();
    }

    auto pop(std::size_t limit) -> std::span<const std::byte> {
        if (error_)
            std::rethrow_exception(error_);
        if (!pending_)
            return {};
        auto& block = queue_[first_];
        const auto n = std::min({limit, pending_, detail::block_size - offset_});
        auto bytes = block.bytes().subspan(offset_, n);
        pending_ -= n;
        offset_ += n;
        if (offset_ == detail::block_size || !pending_) {
            held_ = std::move(block);
            first_ = (first_ + 1) % slots_;
            offset_ = 0;
        }
        return bytes;
    }

public:
    explicit event_stream(native::scheduler scheduler, std::size_t max_pending_bytes = capacity_)
        : scheduler_(std::move(scheduler)), limit_(max_pending_bytes) {
        if (limit_ > capacity_)
            throw std::invalid_argument(std::format("expected an event stream limit of at most {} bytes", capacity_));
    }

    auto pending_bytes() const -> std::size_t {
        std::lock_guard lock(mutex_);
        return pending_;
    }

    void push(std::string_view text) {
        publish([&](sink& out) { out.append(text); });
    }

    template <class writer_type> void message(writer_type&& write) {
        publish([&](sink& out) {
            out.append("event: message\ndata: ");
            write(out);
            out.append("\n\n");
        });
    }

    void close() {
        publish([&](sink&) { closed_ = true; });
    }

    template <bool windowed> class read_awaiter {
    public:
        read_awaiter(event_stream& s, std::span<std::byte> into, std::stop_token stop) : s_(s), into_(into), stop_(std::move(stop)) {}
        ~read_awaiter() {
            on_stop_.reset();
            std::lock_guard lock(s_.mutex_);
            if (message_ && s_.waiter_ && std::addressof(s_.waiter_->get()) == std::addressof(*message_))
                s_.waiter_ = {};
        }

        auto await_ready() const noexcept -> bool {
            std::lock_guard lock(s_.mutex_);
            s_.held_ = {};
            return s_.pending_ || s_.closed_ || stop_.stop_requested() || (!windowed && into_.empty());
        }
        auto await_suspend(std::coroutine_handle<> h) -> bool {
            if (stop_.stop_possible())
                on_stop_.emplace(stop_, wake_on_stop{*this});
            {
                std::lock_guard lock(s_.mutex_);
                if (s_.pending_ || s_.closed_ || stop_.stop_requested())
                    return false;
                s_.waiter_ = message_.emplace(s_.scheduler_, resume{h});
            }
            return true;
        }
        auto await_resume() -> std::conditional_t<windowed, std::span<const std::byte>, std::size_t> {
            on_stop_.reset();
            if (stop_.stop_requested())
                throw http::stopped{};
            std::lock_guard lock(s_.mutex_);
            if constexpr (windowed) {
                return s_.pop(detail::block_size);
            } else {
                auto bytes = s_.pop(into_.size());
                std::ranges::copy(bytes, into_.begin());
                s_.held_ = {};
                return bytes.size();
            }
        }

    private:
        struct wake_on_stop {
            read_awaiter& self;
            void operator()() const noexcept {
                std::optional<std::reference_wrapper<notification>> h;
                {
                    std::lock_guard lock(self.s_.mutex_);
                    h = std::exchange(self.s_.waiter_, {});
                }
                if (h)
                    h->get().start();
            }
        };

        event_stream& s_;
        std::span<std::byte> into_;
        std::stop_token stop_;
        std::optional<notification> message_{};
        std::optional<std::stop_callback<wake_on_stop>> on_stop_;
    };

    auto async_read(std::span<std::byte> into, std::stop_token stop) -> read_awaiter<false> { return {*this, into, std::move(stop)}; }
    auto async_window(std::size_t, std::stop_token stop) -> read_awaiter<true> { return {*this, {}, std::move(stop)}; }
    auto consumed() const noexcept -> bool {
        std::lock_guard lock(mutex_);
        return closed_ && !pending_ && !error_;
    }

private:
    mutable std::mutex mutex_;
    native::scheduler scheduler_;
    std::array<http::memory::block, slots_> queue_{};
    http::memory::block held_;
    std::size_t limit_, first_{}, offset_{}, pending_{};
    bool closed_ = false;
    std::exception_ptr error_;
    std::optional<std::reference_wrapper<notification>> waiter_{};
};
static_assert(http::window_body<event_stream>);

template <meta::fixed_string pattern_type> struct path {
    static constexpr std::string_view pattern = pattern_type;

    static consteval auto count_params() -> std::size_t {
        std::size_t n = 0;
        for (char c : pattern)
            n += c == '{';
        return n;
    }
    static consteval auto well_formed() -> bool {
        if (pattern.empty() || pattern.front() != '/')
            return false;
        bool open = false;
        for (const auto [before, c] : pattern | std::views::adjacent<2>) {
            if (before == '}' && c != '/')
                return false;
            if (c == '{') {
                if (open || before != '/')
                    return false;
                open = true;
            } else if (c == '}') {
                if (!open)
                    return false;
                open = false;
            }
        }
        return !open;
    }
    static_assert(well_formed(), "a route is '/'-separated segments; {name} fills a whole segment");

    static constexpr std::size_t params = count_params();
    using values = std::array<std::string, params>;
    using views = std::array<std::string_view, params>;

private:
    struct segment {
        std::string_view text;
        bool parameter;
    };
    static constexpr auto segments = [] consteval {
        std::array<segment, static_cast<std::size_t>(std::ranges::count(pattern, '/'))> result{};
        auto remaining = pattern;
        for (auto& item : result) {
            auto text = remaining.substr(1, remaining.find('/', 1) - 1);
            item = {text, text.starts_with('{')};
            remaining.remove_prefix(text.size() + 1);
        }
        return result;
    }();

public:
    static auto match_views(std::string_view target) -> std::optional<views> {
        if constexpr (params == 0)
            return target == pattern ? std::optional{views{}} : std::nullopt;

        views captures;
        std::size_t n = 0;
        for (const auto& item : segments) {
            if (!target.starts_with('/'))
                return std::nullopt;
            const auto text = target.substr(1, target.find('/', 1) - 1);
            if (item.parameter) {
                if (text.empty())
                    return std::nullopt;
                captures[n++] = text;
            } else if (item.text != text) {
                return std::nullopt;
            }
            target.remove_prefix(text.size() + 1);
        }
        if (!target.empty())
            return std::nullopt;
        return captures;
    }

    static auto own(const views& captures) -> values {
        values out;
        std::ranges::copy(captures, out.begin());
        return out;
    }

    static auto match(std::string_view target) -> std::optional<values> { return match_views(target).transform(own); }
};

struct target {
    std::string path;
    std::map<std::string, std::string, std::less<>> query;

    static auto parse(std::string_view raw) -> target {
        target t;
        auto q = raw.find('?');
        t.path = raw.substr(0, q);
        if (q == std::string_view::npos)
            return t;
        const ada::url_search_params params{raw.substr(q + 1)};
        for (const auto& [key, value] : params)
            t.query.insert_or_assign(key, value);
        return t;
    }

    auto number(std::string_view key, std::uint64_t fallback, std::uint64_t max) const -> std::uint64_t {
        auto it = query.find(key);
        if (it == query.end())
            return fallback;
        const auto value = util::parse_number<std::uint64_t>(it->second);
        if (!value)
            throw std::invalid_argument(std::format("expected {} to be a nonnegative integer", key));
        return std::min(*value, max);
    }
    auto text(std::string_view key) const -> std::optional<std::string_view> {
        auto it = query.find(key);
        return it == query.end() ? std::nullopt : std::optional<std::string_view>{it->second};
    }
    static auto unescape(std::string_view segment) -> std::string {
        const auto first = segment.find('%');
        if (first == std::string_view::npos)
            return std::string{segment};
        for (auto i = first; i != std::string_view::npos; i = segment.find('%', i + 3))
            if (segment.size() - i < 3 || !std::isxdigit(static_cast<unsigned char>(segment[i + 1])) ||
                !std::isxdigit(static_cast<unsigned char>(segment[i + 2])))
                throw std::invalid_argument("expected a percent-encoded path with two hex digits after each %");
        return ada::unicode::percent_decode(segment, first);
    }
};
}
