export module utility;

import std;
export import :exceptions;

export namespace util {
template <class ref_type, class mapped_type = void> class generator : public std::ranges::view_interface<generator<ref_type, mapped_type>> {
    using value = std::conditional_t<std::is_void_v<mapped_type>, std::remove_cvref_t<ref_type>, mapped_type>;
    using reference = std::conditional_t<std::is_void_v<mapped_type>, ref_type&&, ref_type>;

public:
    using yielded = std::conditional_t<std::is_reference_v<reference>, reference, const reference&>;

    struct promise_type {
        std::optional<std::reference_wrapper<std::remove_reference_t<yielded>>> current;
        std::exception_ptr failure;
        auto get_return_object() noexcept -> generator { return generator{std::coroutine_handle<promise_type>::from_promise(*this)}; }
        auto initial_suspend() const noexcept -> std::suspend_always { return {}; }
        auto final_suspend() const noexcept -> std::suspend_always { return {}; }
        auto yield_value(yielded value) noexcept -> std::suspend_always {
            current = value;
            return {};
        }
        struct copied {
            std::remove_cvref_t<yielded> value;
            auto await_ready() const noexcept -> bool { return false; }
            void await_suspend(std::coroutine_handle<promise_type> handle) noexcept { handle.promise().current = value; }
            void await_resume() const noexcept {}
        };
        auto yield_value(const std::remove_reference_t<yielded>& value) -> copied
            requires std::is_rvalue_reference_v<yielded> && std::constructible_from<std::remove_cvref_t<yielded>, const std::remove_reference_t<yielded>&>
        {
            return copied{value};
        }
        template <class other_type> auto await_transform(other_type&&) -> std::suspend_never = delete;
        void return_void() const noexcept {}
        void unhandled_exception() noexcept { failure = capture_current_exception(); }
    };

    class iterator {
    public:
        using value_type = value;
        using difference_type = std::ptrdiff_t;
        iterator(iterator&& other) noexcept : handle_(std::exchange(other.handle_, {})) {}
        auto operator=(iterator&& other) noexcept -> iterator& {
            handle_ = std::exchange(other.handle_, {});
            return *this;
        }
        auto operator*() const noexcept(std::is_nothrow_copy_constructible_v<reference>) -> reference {
            return static_cast<reference>(handle_.promise().current->get());
        }
        auto operator++() -> iterator& {
            advance(handle_);
            return *this;
        }
        void operator++(int) { ++*this; }
        friend auto operator==(const iterator& it, std::default_sentinel_t) noexcept -> bool { return it.handle_.done(); }

    private:
        friend generator;
        explicit iterator(std::coroutine_handle<promise_type> handle) noexcept : handle_(handle) {}
        std::coroutine_handle<promise_type> handle_;
    };

    generator(const generator&) = delete;
    generator(generator&& other) noexcept : handle_(std::exchange(other.handle_, {})) {}
    ~generator() {
        if (handle_)
            handle_.destroy();
    }
    auto operator=(generator other) noexcept -> generator& {
        std::swap(handle_, other.handle_);
        return *this;
    }

    auto begin() -> iterator {
        advance(handle_);
        return iterator{handle_};
    }
    auto end() const noexcept -> std::default_sentinel_t { return {}; }

private:
    static void advance(std::coroutine_handle<promise_type> handle) {
        handle.resume();
        if (const auto& failure = handle.promise().failure)
            std::rethrow_exception(failure);
    }
    explicit generator(std::coroutine_handle<promise_type> handle) noexcept : handle_(handle) {}
    std::coroutine_handle<promise_type> handle_;
};

template <class range_type>
concept byte_range = std::ranges::contiguous_range<range_type> && std::ranges::sized_range<range_type> && sizeof(std::ranges::range_value_t<range_type>) == 1;

template <class element_type, class range_type>
using bytes_view =
    std::span<std::conditional_t<std::is_const_v<std::remove_reference_t<std::ranges::range_reference_t<range_type>>>, const element_type, element_type>>;

template <class element_type, byte_range range_type>
    requires(sizeof(element_type) == 1)
auto bytes_as(range_type&& bytes) noexcept -> bytes_view<element_type, range_type> {
    return {reinterpret_cast<typename bytes_view<element_type, range_type>::pointer>(std::ranges::data(bytes)), std::ranges::size(bytes)};
}

template <byte_range range_type> auto text_of(const range_type& bytes) noexcept -> std::string_view {
    const auto chars = bytes_as<const char>(bytes);
    return {chars.data(), chars.size()};
}

template <class change_type> class ordered_log {
    std::mutex mutex_;
    std::condition_variable idle_;
    std::vector<change_type> pending_;
    bool draining_{};

    struct turn {
        ordered_log& log;
        std::unique_lock<std::mutex>& lock;
        ~turn() {
            if (!lock.owns_lock())
                lock.lock();
            log.draining_ = false;
            log.idle_.notify_all();
        }
    };

public:
    void push(change_type item) {
        std::lock_guard lock(mutex_);
        pending_.push_back(std::move(item));
    }

    auto busy() -> bool {
        std::lock_guard lock(mutex_);
        return draining_ || !pending_.empty();
    }

    template <std::invocable<std::span<const change_type>> write_type> void drain(bool wait, write_type write) {
        std::unique_lock lock(mutex_);
        if (!wait && draining_)
            return;
        idle_.wait(lock, [&] { return !draining_; });
        draining_ = true;
        const turn taken{*this, lock};
        while (!pending_.empty()) {
            auto batch = std::exchange(pending_, {});
            lock.unlock();
            try {
                write(std::span<const change_type>{batch});
            } catch (...) {
                lock.lock();
                pending_.insert(pending_.begin(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
                throw;
            }
            lock.lock();
        }
    }
};

struct transparent_string_hash {
    using is_transparent = void;
    auto operator()(std::string_view s) const noexcept -> std::size_t { return std::hash<std::string_view>{}(s); }
    auto operator()(const std::string& s) const noexcept -> std::size_t { return std::hash<std::string_view>{}(s); }
};
}
