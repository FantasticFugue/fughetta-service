export module coroutine;
import std;
export import async;

export namespace coroutine {
using stop_token = execution::inplace_stop_token;
using stop_source = execution::inplace_stop_source;

template <class element_type = void> class task;
class scope;

struct current_token_t {};
inline constexpr current_token_t current_token{};
struct current_allocator_t {};
inline constexpr current_allocator_t current_allocator{};

struct stop_t {};
inline constexpr stop_t stop{};

template <class source_type> struct expect_t {
    source_type sender;
};
template <class source_type> auto expect(source_type&& s) -> expect_t<std::remove_cvref_t<source_type>> { return {std::forward<source_type>(s)}; }

template <class awaitable_type> struct stop_point_t {
    awaitable_type inner;
};
template <class awaitable_type> auto stop_point(awaitable_type&& a) -> stop_point_t<std::remove_cvref_t<awaitable_type>> {
    return {std::forward<awaitable_type>(a)};
}

template <class element_type> struct under_t {
    stop_token token;
    task<element_type> inner;
};
template <class element_type> auto under(stop_token token, task<element_type> t) -> under_t<element_type> { return {token, std::move(t)}; }

namespace detail {
template <class> inline constexpr bool is_task = false;
template <class element_type> inline constexpr bool is_task<task<element_type>> = true;

template <class element_type> using stored = std::conditional_t<std::is_void_v<element_type>, std::monostate, element_type>;

struct env;

struct stop_handler {
    std::reference_wrapper<std::coroutine_handle<>(stop_handler&) noexcept> stopped;
};

struct completion_handler {
    std::reference_wrapper<std::coroutine_handle<>(completion_handler&) noexcept> completed;
};

struct promise_base : stop_handler {
    static auto operator new(std::size_t n) -> void* { return http::memory::frame_allocation::allocate(n); }
    static void operator delete(void* p, std::size_t n) noexcept { http::memory::frame_allocation::deallocate(p, n); }

    promise_base() noexcept : stop_handler{forward_stopped} {}

    auto get_env() const noexcept -> env;
    auto initial_suspend() noexcept -> std::suspend_always { return {}; }
    void unhandled_exception() noexcept { error_ = util::capture_current_exception(); }

    auto unhandled_stopped() noexcept -> std::coroutine_handle<> {
        auto& handler = on_stopped_->get();
        return handler.stopped.get()(handler);
    }

    static auto forward_stopped(stop_handler& parent) noexcept -> std::coroutine_handle<> { return static_cast<promise_base&>(parent).unhandled_stopped(); }

    std::coroutine_handle<> continuation_{};
    std::optional<std::reference_wrapper<completion_handler>> complete_{};
    std::optional<std::reference_wrapper<stop_handler>> on_stopped_{};
    stop_token stop_{};
    std::pmr::memory_resource* resource_{execution::task_allocator().resource()};
    std::exception_ptr error_{};
};

struct final_awaiter {
    auto await_ready() const noexcept -> bool { return false; }
    template <class parameter_type> auto await_suspend(std::coroutine_handle<parameter_type> h) const noexcept -> std::coroutine_handle<> {
        auto& p = h.promise();
        if (p.complete_) {
            auto& handler = p.complete_->get();
            return handler.completed.get()(handler);
        }
        return p.continuation_;
    }
    void await_resume() const noexcept {}
};

struct stopped_awaiter {
    promise_base& promise;
    auto await_ready() const noexcept -> bool { return false; }
    auto await_suspend(std::coroutine_handle<>) const noexcept -> std::coroutine_handle<> { return promise.unhandled_stopped(); }
    [[noreturn]] void await_resume() const noexcept { std::unreachable(); }
};

template <class element_type> struct result {
    std::optional<element_type> value_{};
    template <class mapped_type = element_type>
        requires std::constructible_from<element_type, mapped_type>
    void return_value(mapped_type&& v) {
        value_.emplace(std::forward<mapped_type>(v));
    }
};
template <> struct result<void> {
    void return_void() noexcept {}
};

struct env {
    stop_token stop;
    std::pmr::memory_resource* resource{execution::task_allocator().resource()};
    auto query(execution::get_stop_token_t) const noexcept -> stop_token { return stop; }
    auto query(execution::get_allocator_t) const noexcept -> execution::allocator { return execution::allocator{resource}; }
};

inline auto promise_base::get_env() const noexcept -> env { return {stop_, resource_}; }

template <class... element_types> using decayed_tuple = std::tuple<std::decay_t<element_types>...>;

template <class tuple_type> struct unwrap {
    using type = tuple_type;
};
template <class mapped_type> struct unwrap<std::tuple<mapped_type>> {
    using type = mapped_type;
};
template <> struct unwrap<std::tuple<>> {
    using type = void;
};

template <class... failure_types> struct error_list {
    using variant = std::variant<failure_types...>;
    static constexpr std::size_t size = sizeof...(failure_types);
    using expected_error = variant;
};
template <class failure_type> struct error_list<failure_type> {
    using variant = std::variant<failure_type>;
    static constexpr std::size_t size = 1;
    using expected_error = failure_type;
};
template <> struct error_list<> {
    using variant = std::monostate;
    static constexpr std::size_t size = 0;
    using expected_error = std::error_code;
};

template <class... tuples_type> struct single_value {
    static_assert(sizeof...(tuples_type) <= 1, "an awaited sender completes with at most one value signature");
    using type = std::tuple<>;
};
template <class tuple_type> struct single_value<tuple_type> {
    using type = tuple_type;
};

enum class mode { plain, expect, stop_point, joining };

template <class value_type> using stop_point_result = std::conditional_t<std::is_void_v<value_type>, bool, std::optional<value_type>>;

template <class source_type>
concept tagged_sender = requires { typename source_type::sender_concept; };

template <class awaitable_type>
concept awaitable = requires(awaitable_type a) { a.await_ready(); } || requires(awaitable_type a) { std::move(a).operator co_await(); };

template <class tuple_type, class error_storage_type, mode await_mode> struct sender_state {
    promise_base& promise_;
    std::coroutine_handle<> self_{};
    std::variant<std::monostate, tuple_type, error_storage_type, std::monostate> result_{};
    std::exception_ptr boundary_error_{};
    enum class phase { starting, suspended, completed };
    std::atomic<phase> phase_{phase::starting};

    struct receiver {
        using receiver_concept = execution::receiver_t;
        sender_state& self;
        env context;

        auto get_env() const noexcept -> env { return context; }

        template <class... mapped_types> void set_value(mapped_types&&... vs) noexcept {
            try {
                self.result_.template emplace<1>(std::forward<mapped_types>(vs)...);
            } catch (...) {
                self.boundary_error_ = util::capture_current_exception();
            }
            self.resume();
        }
        template <class failure_type> void set_error(failure_type&& e) noexcept {
            try {
                self.result_.template emplace<2>(std::in_place_type<std::decay_t<failure_type>>, std::forward<failure_type>(e));
            } catch (...) {
                self.boundary_error_ = util::capture_current_exception();
            }
            self.resume();
        }
        void set_stopped() noexcept {
            self.result_.template emplace<3>();
            self.resume();
        }
    };

    void resume() noexcept {
        auto continuation = self_;
        auto& promise = promise_;
        auto stopped = result_.index() == 3;
        if (phase_.exchange(phase::completed, std::memory_order_acq_rel) == phase::suspended) {
            if constexpr (await_mode != mode::stop_point) {
                if (stopped) {
                    promise.unhandled_stopped().resume();
                    return;
                }
            }
            continuation.resume();
        }
    }
};

template <class source_type, mode await_mode> class sender_awaiter {
    using values = execution::value_types_of_t<source_type, env, decayed_tuple, single_value>;
    using tuple = typename values::type;
    using errors = execution::error_types_of_t<source_type, env, error_list>;

public:
    using value_type = typename unwrap<tuple>::type;

private:
    static constexpr bool has_errors_ = errors::size != 0;
    using error_storage = std::conditional_t<has_errors_, typename errors::variant, std::monostate>;

    using expected_error = typename errors::expected_error;
    using resumed_type = std::conditional_t<await_mode == mode::stop_point, stop_point_result<value_type>,
                                            std::conditional_t<await_mode == mode::expect, std::expected<value_type, expected_error>, value_type>>;

    using state = sender_state<tuple, error_storage, await_mode>;
    using receiver = typename state::receiver;

    using op_t = execution::connect_result_t<source_type, receiver>;

public:
    template <class operand_type> sender_awaiter(operand_type&& s, promise_base& p) : sender_(std::forward<operand_type>(s)), state_{p} {}
    sender_awaiter(const sender_awaiter&) = delete;

    auto await_ready() const noexcept -> bool { return false; }

    auto await_suspend(std::coroutine_handle<> self) noexcept -> std::coroutine_handle<> {
        state_.self_ = self;
        if (await_mode != mode::joining && state_.promise_.stop_.stop_requested()) {
            state_.result_.template emplace<3>();
        } else {
            try {
                struct connecting {
                    sender_awaiter& self;
                    operator op_t() {
                        auto context = self.state_.promise_.get_env();
                        if constexpr (await_mode == mode::joining)
                            context.stop = {};
                        return execution::connect(std::move(self.sender_), receiver{self.state_, context});
                    }
                };
                op_.emplace(connecting{*this});
            } catch (...) {
                state_.boundary_error_ = util::capture_current_exception();
                return self;
            }
            execution::start(*op_);
            if (state_.phase_.exchange(state::phase::suspended, std::memory_order_acq_rel) != state::phase::completed)
                return std::noop_coroutine();
        }
        if (await_mode != mode::stop_point && state_.result_.index() == 3)
            return state_.promise_.unhandled_stopped();
        return self;
    }

    auto await_resume() -> resumed_type {
        if (state_.boundary_error_)
            std::rethrow_exception(state_.boundary_error_);
        if constexpr (await_mode == mode::stop_point) {
            if (state_.result_.index() == 3)
                return resumed_type{};
            if (state_.result_.index() == 2)
                raise();
            if constexpr (std::is_void_v<value_type>)
                return true;
            else
                return resumed_type{take()};
        } else if constexpr (await_mode == mode::expect) {
            if (state_.result_.index() == 2) {
                if constexpr (errors::size == 1)
                    return resumed_type{std::unexpect, std::move(std::get<0>(std::get<2>(state_.result_)))};
                else if constexpr (has_errors_)
                    return resumed_type{std::unexpect, std::move(std::get<2>(state_.result_))};
            }
            if constexpr (std::is_void_v<value_type>)
                return resumed_type{};
            else
                return resumed_type{take()};
        } else {
            if (state_.result_.index() == 2)
                raise();
            if constexpr (!std::is_void_v<value_type>)
                return take();
        }
    }

private:
    auto take() -> value_type {
        auto& t = std::get<1>(state_.result_);
        if constexpr (std::tuple_size_v<tuple> == 1)
            return std::move(std::get<0>(t));
        else
            return std::move(t);
    }

    [[noreturn]] void raise() {
        if constexpr (has_errors_) {
            std::visit(
                []<class failure_type>(failure_type& e) {
                    if constexpr (std::same_as<failure_type, std::exception_ptr>)
                        std::rethrow_exception(e);
                    else if constexpr (std::same_as<failure_type, std::error_code>)
                        throw std::system_error(e);
                    else
                        throw std::move(e);
                },
                std::get<2>(state_.result_));
        }
        std::unreachable();
    }

    source_type sender_;
    state state_;
    std::optional<op_t> op_;
};

static_assert(std::same_as<typename sender_awaiter<decltype(execution::just_stopped()), mode::plain>::value_type, void>);

template <class sender_type> struct joining {
    sender_type sender;
    auto as_awaitable(promise_base& promise) && -> sender_awaiter<sender_type, mode::joining> {
        return sender_awaiter<sender_type, mode::joining>{std::move(sender), promise};
    }
};

template <class element_type, mode await_mode> class task_awaiter : stop_handler {
public:
    using handle = std::coroutine_handle<typename task<element_type>::promise_type>;

    task_awaiter(handle child, promise_base& parent, std::optional<stop_token> token = {}) noexcept
        : stop_handler{caught}, child_(child), parent_(parent), token_(token) {}
    task_awaiter(const task_awaiter&) = delete;
    ~task_awaiter() {
        if (child_)
            child_.destroy();
    }

    auto await_ready() const noexcept -> bool { return false; }

    auto await_suspend(std::coroutine_handle<> self) noexcept -> std::coroutine_handle<> {
        if (!child_)
            return self;
        auto& p = child_.promise();
        p.continuation_ = self;
        p.stop_ = token_ ? *token_ : parent_.stop_;
        p.resource_ = parent_.resource_;
        if constexpr (await_mode == mode::stop_point) {
            self_ = self;
            stop_handler& catcher = *this;
            p.on_stopped_ = catcher;
        } else {
            stop_handler& forwarder = parent_;
            p.on_stopped_ = forwarder;
        }
        return child_;
    }

    auto await_resume() -> std::conditional_t<await_mode == mode::stop_point, stop_point_result<element_type>, element_type> {
        if (!child_)
            throw std::logic_error("expected a coroutine task to await");
        auto& p = child_.promise();
        if constexpr (await_mode == mode::stop_point) {
            if (stopped_)
                return stop_point_result<element_type>{};
            if (p.error_)
                std::rethrow_exception(p.error_);
            if constexpr (std::is_void_v<element_type>)
                return true;
            else
                return stop_point_result<element_type>{std::move(*p.value_)};
        } else {
            if (p.error_)
                std::rethrow_exception(p.error_);
            if constexpr (!std::is_void_v<element_type>)
                return std::move(*p.value_);
        }
    }

private:
    static auto caught(stop_handler& handler) noexcept -> std::coroutine_handle<> {
        auto& self = static_cast<task_awaiter&>(handler);
        self.stopped_ = true;
        return self.self_;
    }

    handle child_;
    promise_base& parent_;
    std::optional<stop_token> token_;
    std::coroutine_handle<> self_{};
    bool stopped_ = false;
};

template <class token_type> struct stop_bridge {
    struct forward {
        stop_source& source;
        void operator()() const noexcept { source.request_stop(); }
    };
    stop_source source;
    std::optional<execution::stop_callback_for_t<token_type, forward>> callback;

    auto attach(token_type outer) -> stop_token {
        callback.emplace(std::move(outer), forward{source});
        return source.get_token();
    }
    void detach() noexcept { callback.reset(); }
};
template <> struct stop_bridge<stop_token> {
    auto attach(stop_token outer) noexcept -> stop_token { return outer; }
    void detach() noexcept {}
};
template <execution::unstoppable_token token_type> struct stop_bridge<token_type> {
    auto attach(token_type) noexcept -> stop_token { return {}; }
    void detach() noexcept {}
};

}

template <class element_type> class [[clang::coro_await_elidable]] task {
public:
    using value_type = element_type;

    struct promise_type : detail::promise_base, detail::result<element_type> {
        auto get_return_object() noexcept -> task { return task{std::coroutine_handle<promise_type>::from_promise(*this)}; }
        auto final_suspend() noexcept -> detail::final_awaiter { return {}; }

        template <class awaitable_type> decltype(auto) await_transform(awaitable_type&& a) {
            using awaited_type = std::remove_cvref_t<awaitable_type>;
            if constexpr (detail::is_task<awaited_type>)
                return detail::task_awaiter<typename awaited_type::value_type, detail::mode::plain>{std::exchange(a.h_, {}), *this};
            else if constexpr (requires { std::forward<awaitable_type>(a).as_awaitable(*this); })
                return std::forward<awaitable_type>(a).as_awaitable(*this);
            else if constexpr (requires { typename awaited_type::promise_type; })
                static_assert(sizeof(awaited_type) == 0, "a coroutine task must provide promise-aware as_awaitable");
            else if constexpr (detail::tagged_sender<awaited_type>)
                return detail::sender_awaiter<awaited_type, detail::mode::plain>{std::forward<awaitable_type>(a), *this};
            else if constexpr (detail::awaitable<awaited_type>)
                return std::forward<awaitable_type>(a);
            else if constexpr (execution::sender<awaited_type>)
                return detail::sender_awaiter<awaited_type, detail::mode::plain>{std::forward<awaitable_type>(a), *this};
            else
                return std::forward<awaitable_type>(a);
        }
        template <class source_type> auto await_transform(expect_t<source_type>&& e) {
            return detail::sender_awaiter<source_type, detail::mode::expect>{std::move(e.sender), *this};
        }
        auto await_transform(stop_t) noexcept -> detail::stopped_awaiter { return {*this}; }
        template <class other_type> auto await_transform(under_t<other_type>&& u) {
            return detail::task_awaiter<other_type, detail::mode::stop_point>{std::exchange(u.inner.h_, {}), *this, u.token};
        }
        template <class awaitable_type> auto await_transform(stop_point_t<awaitable_type>&& s) {
            if constexpr (detail::is_task<awaitable_type>)
                return detail::task_awaiter<typename awaitable_type::value_type, detail::mode::stop_point>{std::exchange(s.inner.h_, {}), *this};
            else
                return detail::sender_awaiter<awaitable_type, detail::mode::stop_point>{std::move(s.inner), *this};
        }
        struct token_reader {
            stop_token stop;
            auto await_ready() const noexcept -> bool { return true; }
            void await_suspend(std::coroutine_handle<>) const noexcept {}
            auto await_resume() const noexcept -> stop_token { return stop; }
        };
        auto await_transform(const current_token_t&) noexcept -> token_reader { return {stop_}; }
        struct allocator_reader {
            std::pmr::memory_resource* resource;
            auto await_ready() const noexcept -> bool { return true; }
            void await_suspend(std::coroutine_handle<>) const noexcept {}
            auto await_resume() const noexcept -> execution::allocator { return execution::allocator{resource}; }
        };
        auto await_transform(const current_allocator_t&) noexcept -> allocator_reader { return {resource_}; }
    };

    task(task&& o) noexcept : h_(std::exchange(o.h_, {})) {}
    auto operator=(task&& o) noexcept -> task& {
        if (this != &o) {
            if (h_)
                h_.destroy();
            h_ = std::exchange(o.h_, {});
        }
        return *this;
    }
    ~task() {
        if (h_)
            h_.destroy();
    }

    using sender_concept = execution::sender_t;
    using completion_signatures = execution::completion_signatures<
        std::conditional_t<std::is_void_v<element_type>, execution::set_value_t(), execution::set_value_t(detail::stored<element_type>)>,
        execution::set_error_t(std::exception_ptr), execution::set_stopped_t()>;

    template <class receiver_type> class operation : detail::completion_handler, detail::stop_handler {
    public:
        using operation_state_concept = execution::operation_state_t;

        operation(std::coroutine_handle<promise_type> h, receiver_type r)
            : detail::completion_handler{complete}, detail::stop_handler{stopped}, allocator_(http::memory::allocator_of(execution::get_env(r))), h_(h),
              rcvr_(std::move(r)) {}
        operation(operation&&) = delete;
        ~operation() {
            if (h_)
                h_.destroy();
        }

        void start() & noexcept {
            try {
                if (!h_)
                    throw std::logic_error("expected a coroutine task to start");
                h_.promise().stop_ = bridge_.attach(execution::get_stop_token(execution::get_env(rcvr_)));
                h_.promise().resource_ = allocator_.resource();
            } catch (...) {
                auto failure = util::capture_current_exception();
                bridge_.detach();
                auto receiver = std::move(rcvr_);
                execution::set_error(std::move(receiver), std::move(failure));
                return;
            }
            auto& p = h_.promise();
            detail::completion_handler& completion = *this;
            detail::stop_handler& stopping = *this;
            p.complete_ = completion;
            p.on_stopped_ = stopping;
            h_.resume();
        }

    private:
        using token = execution::stop_token_of_t<execution::env_of_t<receiver_type>>;

        static auto complete(detail::completion_handler& handler) noexcept -> std::coroutine_handle<> {
            auto& self = static_cast<operation&>(handler);
            auto& p = self.h_.promise();
            self.bridge_.detach();
            auto receiver = std::move(self.rcvr_);
            if (p.error_) {
                auto failure = p.error_;
                execution::set_error(std::move(receiver), std::move(failure));
            } else if constexpr (std::is_void_v<element_type>) {
                execution::set_value(std::move(receiver));
            } else {
                try {
                    auto value = std::move(*p.value_);
                    execution::set_value(std::move(receiver), std::move(value));
                } catch (...) {
                    execution::set_error(std::move(receiver), util::capture_current_exception());
                }
            }
            return std::noop_coroutine();
        }

        static auto stopped(detail::stop_handler& handler) noexcept -> std::coroutine_handle<> {
            auto& self = static_cast<operation&>(handler);
            self.bridge_.detach();
            auto receiver = std::move(self.rcvr_);
            execution::set_stopped(std::move(receiver));
            return std::noop_coroutine();
        }

        http::memory::context_allocator<receiver_type> allocator_;
        std::coroutine_handle<promise_type> h_;
        receiver_type rcvr_;
        detail::stop_bridge<token> bridge_{};
    };

    template <execution::receiver receiver_type> auto connect(receiver_type r) && -> operation<receiver_type> {
        return operation<receiver_type>{std::exchange(h_, {}), std::move(r)};
    }

private:
    explicit task(std::coroutine_handle<promise_type> h) noexcept : h_(h) {}

    friend struct promise_type;
    template <class> friend class task;

    std::coroutine_handle<promise_type> h_;
};

inline auto finally(task<> work, task<> cleanup) -> task<> {
    std::exception_ptr failure;
    bool finished = false;
    try {
        finished = co_await stop_point(std::move(work));
    } catch (...) {
        failure = util::capture_current_exception();
    }
    try {
        co_await under(stop_token{}, std::move(cleanup));
    } catch (...) {
        if (!failure)
            throw;
    }
    if (failure)
        std::rethrow_exception(failure);
    if (!finished)
        co_await stop;
}

class scope {
    struct rethrow_failure {
        std::reference_wrapper<scope> owner;
        void operator()() const;
    };
    using joined_sender = decltype(execution::then(
        execution::write_env(std::declval<execution::counting_scope&>().join(), execution::prop{execution::get_start_scheduler, execution::inline_scheduler{}}),
        std::declval<rethrow_failure>()));

public:
    explicit scope(execution::allocator allocator = execution::task_allocator()) noexcept : allocator_(allocator) {}

    void spawn(task<> child) {
        execution::spawn(execution::upon_error(std::move(child),
                                               [this](std::exception_ptr e) noexcept {
                                                   std::lock_guard lock(failure_mutex_);
                                                   if (!failure_)
                                                       failure_ = std::move(e);
                                               }),
                         scope_.get_token(), execution::prop{execution::get_allocator, allocator_});
    }

    void request_stop() noexcept { scope_.request_stop(); }

    auto join() -> detail::joining<joined_sender> {
        auto joined = execution::write_env(scope_.join(), execution::prop{execution::get_start_scheduler, execution::inline_scheduler{}});
        return {execution::then(std::move(joined), rethrow_failure{*this})};
    }

private:
    execution::allocator allocator_;
    execution::counting_scope scope_;
    std::mutex failure_mutex_;
    std::exception_ptr failure_{};
};

inline void scope::rethrow_failure::operator()() const {
    std::exception_ptr e;
    {
        std::lock_guard lock(owner.get().failure_mutex_);
        e = std::exchange(owner.get().failure_, {});
    }
    if (e)
        std::rethrow_exception(e);
}

template <class body_type>
    requires detail::is_task<std::invoke_result_t<body_type&, scope&>>
auto with_scope(body_type body) -> std::invoke_result_t<body_type&, scope&> {
    using element_type = typename std::invoke_result_t<body_type&, scope&>::value_type;
    scope children{co_await current_allocator};
    struct forward {
        scope& children;
        void operator()() const noexcept { children.request_stop(); }
    };
    auto parent = co_await current_token;
    std::optional<execution::stop_callback_for_t<stop_token, forward>> link;
    if (parent.stop_possible())
        link.emplace(parent, forward{children});
    std::conditional_t<std::is_void_v<element_type>, bool, std::optional<element_type>> outcome{};
    std::exception_ptr failure;
    try {
        outcome = co_await stop_point(body(children));
    } catch (...) {
        failure = util::capture_current_exception();
    }
    children.request_stop();
    try {
        co_await children.join();
    } catch (...) {
        if (!failure)
            failure = util::capture_current_exception();
    }
    if (failure)
        std::rethrow_exception(failure);
    if (!outcome || parent.stop_requested())
        co_await coroutine::stop;
    if constexpr (!std::is_void_v<element_type>)
        co_return std::move(*outcome);
}

template <std::ranges::input_range range_type>
    requires std::same_as<std::ranges::range_value_t<range_type>, task<>>
auto when_all(range_type work) -> task<> {
    co_await with_scope([&](scope& children) -> task<> {
        const auto guarded = [&](task<> child) -> task<> {
            try {
                co_await std::move(child);
            } catch (...) {
                children.request_stop();
                throw;
            }
        };
        for (auto&& child : work)
            children.spawn(guarded(std::move(child)));
        co_await children.join();
    });
}

namespace detail {
template <execution::scheduler scheduler_type, class function_type> class wakeup {
public:
    wakeup(scheduler_type scheduler, function_type function) : message_(std::move(scheduler), std::move(function)) {}

    auto wait() noexcept -> bool {
        auto expected = phase::arming;
        return phase_.compare_exchange_strong(expected, phase::waiting, std::memory_order_acq_rel);
    }
    void wake() noexcept {
        if (phase_.exchange(phase::woken, std::memory_order_acq_rel) == phase::waiting)
            message_.start();
    }

private:
    enum class phase { arming, waiting, woken };
    std::atomic<phase> phase_{phase::arming};
    cores::detail::notification<scheduler_type, function_type> message_;
};

template <execution::scheduler scheduler_type> struct signal_sender {
    using sender_concept = execution::sender_t;
    using completion_signatures = execution::completion_signatures<execution::set_value_t(), execution::set_stopped_t()>;

    template <class receiver_type> class operation {
    public:
        using operation_state_concept = execution::operation_state_t;

        operation(scheduler_type scheduler, std::stop_token signal, receiver_type receiver)
            : signal_(std::move(signal)), receiver_(std::move(receiver)), wake_(std::move(scheduler), finish{*this}) {}
        operation(operation&&) = delete;

        void start() & noexcept {
            cancelled_.emplace(execution::get_stop_token(execution::get_env(receiver_)), cancel{*this});
            signalled_.emplace(signal_, release{*this});
            if (!wake_.wait())
                complete();
        }

    private:
        struct cancel {
            operation& self;
            void operator()() const noexcept {
                self.stopped_.store(true, std::memory_order_release);
                self.wake_.wake();
            }
        };
        struct release {
            operation& self;
            void operator()() const noexcept { self.wake_.wake(); }
        };
        struct finish {
            operation& self;
            void operator()() const noexcept { self.complete(); }
        };
        using token = execution::stop_token_of_t<execution::env_of_t<receiver_type>>;

        void complete() noexcept {
            signalled_.reset();
            cancelled_.reset();
            const auto stopped = stopped_.load(std::memory_order_acquire);
            auto receiver = std::move(receiver_);
            if (stopped)
                execution::set_stopped(std::move(receiver));
            else
                execution::set_value(std::move(receiver));
        }

        std::stop_token signal_;
        receiver_type receiver_;
        wakeup<scheduler_type, finish> wake_;
        std::atomic<bool> stopped_{false};
        std::optional<execution::stop_callback_for_t<token, cancel>> cancelled_;
        std::optional<std::stop_callback<release>> signalled_;
    };

    template <execution::receiver receiver_type> auto connect(receiver_type receiver) && -> operation<receiver_type> {
        return {std::move(scheduler), std::move(signal), std::move(receiver)};
    }

    scheduler_type scheduler;
    std::stop_token signal;
};
}

template <execution::scheduler scheduler_type> auto when_signalled(scheduler_type scheduler, std::stop_token signal) -> detail::signal_sender<scheduler_type> {
    return {std::move(scheduler), std::move(signal)};
}

class semaphore {
    struct waiter {
        enum class state { idle, queued, granted, stopped };
        std::reference_wrapper<void(waiter&) noexcept> wake;
        std::optional<std::reference_wrapper<waiter>> next{};
        state at{state::idle};
    };

public:
    explicit semaphore(std::size_t permits) : free_(permits) {}
    semaphore(const semaphore&) = delete;

    class permit {
    public:
        explicit permit(semaphore& owner) noexcept : owner_(owner) {}
        permit(permit&& other) noexcept : owner_(std::exchange(other.owner_, {})) {}
        ~permit() {
            if (owner_)
                owner_->get().release();
        }

    private:
        std::optional<std::reference_wrapper<semaphore>> owner_;
    };

    template <execution::scheduler scheduler_type, class receiver_type> class operation : waiter {
    public:
        using operation_state_concept = execution::operation_state_t;

        operation(semaphore& owner, scheduler_type scheduler, receiver_type receiver)
            : waiter{woken}, owner_(owner), receiver_(std::move(receiver)), wake_(std::move(scheduler), finish{*this}) {}
        operation(operation&&) = delete;

        void start() & noexcept {
            cancelled_.emplace(execution::get_stop_token(execution::get_env(receiver_)), cancel{*this});
            if (owner_.enter(*this) || !wake_.wait())
                complete();
        }

    private:
        friend semaphore;
        struct cancel {
            operation& self;
            void operator()() const noexcept {
                if (self.owner_.leave(self))
                    self.wake_.wake();
            }
        };
        struct finish {
            operation& self;
            void operator()() const noexcept { self.complete(); }
        };
        using token = execution::stop_token_of_t<execution::env_of_t<receiver_type>>;

        static void woken(waiter& base) noexcept { static_cast<operation&>(base).wake_.wake(); }

        void complete() noexcept {
            cancelled_.reset();
            auto& owner = owner_;
            const auto granted = this->at == waiter::state::granted;
            auto receiver = std::move(receiver_);
            if (granted)
                execution::set_value(std::move(receiver), permit{owner});
            else
                execution::set_stopped(std::move(receiver));
        }

        semaphore& owner_;
        receiver_type receiver_;
        detail::wakeup<scheduler_type, finish> wake_;
        std::optional<execution::stop_callback_for_t<token, cancel>> cancelled_;
    };

    template <execution::scheduler scheduler_type> struct acquire_sender {
        using sender_concept = execution::sender_t;
        using completion_signatures = execution::completion_signatures<execution::set_value_t(permit), execution::set_stopped_t()>;

        template <execution::receiver receiver_type> auto connect(receiver_type receiver) && -> operation<scheduler_type, receiver_type> {
            return {owner.get(), std::move(scheduler), std::move(receiver)};
        }

        std::reference_wrapper<semaphore> owner;
        scheduler_type scheduler;
    };

    template <execution::scheduler scheduler_type> auto acquire(scheduler_type scheduler) -> acquire_sender<scheduler_type> {
        return {*this, std::move(scheduler)};
    }
    auto try_acquire() noexcept -> std::optional<permit> {
        std::lock_guard held(mutex_);
        if (free_ == 0)
            return std::nullopt;
        --free_;
        return permit{*this};
    }

private:
    auto enter(waiter& arriving) noexcept -> bool {
        std::lock_guard held(mutex_);
        if (arriving.at == waiter::state::stopped)
            return true;
        if (free_ > 0) {
            --free_;
            arriving.at = waiter::state::granted;
            return true;
        }
        (tail_ ? tail_->get().next : head_) = arriving;
        tail_ = arriving;
        arriving.at = waiter::state::queued;
        return false;
    }

    auto leave(waiter& leaving) noexcept -> bool {
        std::lock_guard held(mutex_);
        if (leaving.at == waiter::state::idle)
            leaving.at = waiter::state::stopped;
        if (leaving.at != waiter::state::queued)
            return false;
        decltype(head_) previous;
        auto at = head_;
        for (; std::addressof(at->get()) != std::addressof(leaving); at = at->get().next)
            previous = at;
        (previous ? previous->get().next : head_) = leaving.next;
        if (std::addressof(tail_->get()) == std::addressof(leaving))
            tail_ = previous;
        leaving.at = waiter::state::stopped;
        return true;
    }

    void release() noexcept {
        decltype(head_) next;
        {
            std::lock_guard held(mutex_);
            next = head_;
            if (!next) {
                ++free_;
                return;
            }
            head_ = next->get().next;
            if (!head_)
                tail_.reset();
            next->get().at = waiter::state::granted;
        }
        next->get().wake.get()(next->get());
    }

    std::mutex mutex_;
    std::size_t free_;
    decltype(waiter::next) head_{};
    decltype(waiter::next) tail_{};
};

template <execution::scheduler scheduler_type> class mutex {
public:
    explicit mutex(scheduler_type scheduler) : scheduler_(std::move(scheduler)) {}
    using guard = semaphore::permit;

    auto lock() -> semaphore::acquire_sender<scheduler_type> { return owner_.acquire(scheduler_); }
    auto try_lock() noexcept -> std::optional<guard> { return owner_.try_acquire(); }

private:
    scheduler_type scheduler_;
    semaphore owner_{1};
};

namespace detail {
template <class payload_type> struct deadline_state {
    enum class winner { pending, work, timer };
    std::atomic<winner> first{winner::pending};
    std::optional<payload_type> out;
    stop_source source;
    std::mutex mutex;
    std::exception_ptr failure;
    void fail(std::exception_ptr error) {
        std::lock_guard lock(mutex);
        if (!failure)
            failure = std::move(error);
    }
    template <winner branch, class sender_type> auto run(sender_type sender) {
        auto finish = [this]<class tag_type, class... values_type>(tag_type, values_type&&... values) noexcept {
            if constexpr (std::same_as<tag_type, execution::set_error_t>) {
                fail(cores::detail::exception(std::forward<values_type>(values)...));
            } else if constexpr (std::same_as<tag_type, execution::set_value_t>) {
                auto pending = winner::pending;
                if (first.compare_exchange_strong(pending, branch)) {
                    if constexpr (branch == winner::work) {
                        try {
                            out.emplace(std::forward<values_type>(values)...);
                        } catch (...) {
                            fail(util::capture_current_exception());
                        }
                    }
                }
            }
            source.request_stop();
        };
        return execution::write_env(execution::then(execution::materialize(std::move(sender)), finish),
                                    execution::prop{execution::get_stop_token, source.get_token()});
    }
};
}

template <execution::timed_scheduler io_type, execution::sender sender_type>
auto deadline(io_type& io, std::chrono::nanoseconds limit, sender_type work)
    -> task<std::optional<detail::stored<typename detail::sender_awaiter<sender_type, detail::mode::plain>::value_type>>> {
    using value = typename detail::sender_awaiter<sender_type, detail::mode::plain>::value_type;
    using race_type = detail::deadline_state<detail::stored<value>>;
    race_type race;
    using winner = typename race_type::winner;
    struct forward {
        stop_source& source;
        void operator()() const noexcept { source.request_stop(); }
    };
    auto parent = co_await current_token;
    std::optional<execution::stop_callback_for_t<stop_token, forward>> link;
    if (parent.stop_possible())
        link.emplace(parent, forward{race.source});

    co_await execution::when_all(race.template run<winner::work>(std::move(work)), race.template run<winner::timer>(execution::schedule_after(io, limit)));
    if (race.failure)
        std::rethrow_exception(race.failure);
    if (race.first.load(std::memory_order_acquire) == winner::pending)
        co_await coroutine::stop;
    co_return std::move(race.out);
}
}
