export module async;
import std;
import spdlog;
import number;
export import httpant.dependencies.stdexec;
export import httpant.memory;
export import utility;

export namespace execution {
using stdexec::completion_signatures;
using stdexec::completion_signatures_of_t;
using stdexec::connect_result_t;
using stdexec::env_of_t;
using stdexec::error_types_of_t;
using stdexec::operation_state_t;
using stdexec::receiver;
using stdexec::receiver_t;
using stdexec::scheduler;
using stdexec::scheduler_t;
using stdexec::sender;
using stdexec::sender_t;
using stdexec::set_error_t;
using stdexec::set_stopped_t;
using stdexec::set_value_t;
using stdexec::value_types_of_t;

using stdexec::as_awaitable;
using stdexec::connect;
using stdexec::env;
using stdexec::forward_progress_guarantee;
using stdexec::forwarding_query;
using stdexec::forwarding_query_t;
using stdexec::get_allocator;
using stdexec::get_allocator_t;
using allocator = std::pmr::polymorphic_allocator<std::byte>;
inline auto task_allocator() noexcept -> allocator { return allocator{http::memory::frame_resource()}; }
using stdexec::get_completion_scheduler;
using stdexec::get_completion_scheduler_t;
using stdexec::get_completion_signatures;
using stdexec::get_env;
using stdexec::get_forward_progress_guarantee;
using stdexec::get_forward_progress_guarantee_t;
using stdexec::get_start_scheduler;
using stdexec::get_start_scheduler_t;
using stdexec::get_stop_token;
using stdexec::get_stop_token_t;
using stdexec::into_variant;
using stdexec::prop;
using stdexec::read_env;
using stdexec::sender_adaptor_closure;
using stdexec::set_error;
using stdexec::set_stopped;
using stdexec::set_value;
using stdexec::start;
using stdexec::write_env;

using stdexec::continues_on;
using stdexec::just;
using stdexec::just_error;
using stdexec::just_stopped;
using stdexec::let_value;
using stdexec::on;
using stdexec::schedule;
using stdexec::starts_on;
using stdexec::then;
using stdexec::upon_error;
using stdexec::upon_stopped;
using stdexec::when_all;

using experimental::execution::decay_arguments;
using experimental::execution::ignore_completion;
using experimental::execution::transform_completion_signatures;
using httpant::stdexec_ext::materialize;
using httpant::stdexec_ext::now;
using httpant::stdexec_ext::schedule_after;
using httpant::stdexec_ext::schedule_at;
using httpant::stdexec_ext::timed_scheduler;
using stdexec::associate;
using stdexec::counting_scope;
using stdexec::inline_scheduler;
using stdexec::run_loop;
using stdexec::simple_counting_scope;
using stdexec::spawn;

using stdexec::sync_wait;

using stdexec::inplace_stop_source;
using stdexec::inplace_stop_token;
using stdexec::never_stop_token;
using stdexec::stop_callback_for_t;
using stdexec::stop_token_of_t;
using stdexec::unstoppable_token;

template <class source_type, class... element_type>
concept sender_of = stdexec::sender_of<source_type, stdexec::set_value_t(element_type...)>;

template <class schedule_type, class... tags_type> struct completes_on {
    schedule_type scheduler;
    template <class tag_parameter>
        requires(std::same_as<tag_parameter, tags_type> || ...)
    auto query(get_completion_scheduler_t<tag_parameter>) const noexcept -> schedule_type {
        return scheduler;
    }
};

struct pool_statistics {
    std::uint64_t workers{}, busy{}, queued{}, peak_queued{}, started{}, queue_ns{}, max_queue_ns{};
};

class thread_pool {
    using clock = std::chrono::steady_clock;

    struct task {
        std::optional<std::reference_wrapper<task>> next;
        std::reference_wrapper<void(task&) noexcept> run;
        clock::time_point queued_at{};
    };

    void append(task& work, clock::time_point now) noexcept {
        work.queued_at = now;
        if (tail_)
            tail_->get().next = work;
        else
            head_ = work;
        tail_ = work;
        ++statistics_.queued;
        statistics_.peak_queued = std::max(statistics_.peak_queued, statistics_.queued);
    }

    void enqueue(task& work) noexcept {
        {
            std::lock_guard held{mutex_};
            append(work, clock::now());
        }
        ready_.notify_one();
    }

    void run() noexcept {
        std::unique_lock held{mutex_};
        for (;;) {
            ++idle_;
            ready_.wait(held, [this] { return head_.has_value() || stopping_; });
            --idle_;
            if (!head_)
                return;
            auto& work = head_->get();
            head_ = work.next;
            if (!head_)
                tail_.reset();
            const auto delay = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - work.queued_at).count());
            --statistics_.queued;
            ++statistics_.busy;
            ++statistics_.started;
            statistics_.queue_ns += delay;
            statistics_.max_queue_ns = std::max(statistics_.max_queue_ns, delay);
            held.unlock();
            work.run.get()(work);
            held.lock();
            --statistics_.busy;
        }
    }

public:
    explicit thread_pool(std::size_t count) : statistics_{.workers = count} {
        try {
            for (std::size_t i = 0; i < count; ++i)
                workers_.emplace_back([this] { run(); });
        } catch (...) {
            stop();
            throw;
        }
    }
    ~thread_pool() { stop(); }

    struct scheduler {
        using scheduler_concept = scheduler_t;
        std::reference_wrapper<thread_pool> pool;
        auto operator==(const scheduler& other) const -> bool { return std::addressof(pool.get()) == std::addressof(other.pool.get()); }

        struct sender {
            using sender_concept = sender_t;
            using completion_signatures = execution::completion_signatures<set_value_t(), set_stopped_t()>;
            std::reference_wrapper<thread_pool> pool;

            auto get_env() const noexcept -> completes_on<scheduler, set_value_t, set_stopped_t>;

            template <class receiver_type> struct operation : task {
                using operation_state_concept = operation_state_t;
                thread_pool& pool;
                receiver_type receiver;

                static void complete(task& work) noexcept {
                    auto& self = static_cast<operation&>(work);
                    if (get_stop_token(execution::get_env(self.receiver)).stop_requested())
                        set_stopped(std::move(self.receiver));
                    else
                        set_value(std::move(self.receiver));
                }

                operation(thread_pool& owner, receiver_type out) : task{{}, complete}, pool(owner), receiver(std::move(out)) {}

                void start() noexcept { pool.enqueue(*this); }
            };

            template <class receiver_type> auto connect(receiver_type receiver) const -> operation<receiver_type> { return {pool, std::move(receiver)}; }
        };

        auto schedule() const noexcept -> sender { return {pool}; }
        auto query(get_forward_progress_guarantee_t) const noexcept -> forward_progress_guarantee { return forward_progress_guarantee::parallel; }
    };

    template <class callable_type> void parallel_for(std::size_t count, callable_type&& fn) {
        if (count < 2) {
            if (count)
                fn(0);
            return;
        }
        std::atomic<std::size_t> next{0};
        std::exception_ptr failure;
        auto drain = [&] {
            try {
                for (auto i = next.fetch_add(1); i < count; i = next.fetch_add(1))
                    fn(i);
            } catch (...) {
                next.store(count);
                std::lock_guard held{mutex_};
                if (!failure)
                    failure = util::capture_current_exception();
            }
        };
        std::condition_variable joined;
        std::size_t pending = 0;
        auto assist = [&] {
            drain();
            std::lock_guard held{mutex_};
            if (!--pending)
                joined.notify_one();
        };
        struct helper : task {
            std::reference_wrapper<decltype(assist)> action;
            static void invoke(task& item) noexcept { static_cast<helper&>(item).action.get()(); }
        };
        const auto make = [&] { return helper{task{{}, helper::invoke}, assist}; };
        std::vector<helper> helpers;
        {
            std::lock_guard held{mutex_};
            if (!stopping_ && idle_ > statistics_.queued)
                pending = std::min(idle_ - static_cast<std::size_t>(statistics_.queued), count - 1);
            helpers.reserve(pending);
            const auto queued_at = clock::now();
            for (std::size_t i = 0; i < pending; ++i)
                append(helpers.emplace_back(make()), queued_at);
        }
        for (std::size_t i = 0; i < helpers.size(); ++i)
            ready_.notify_one();
        drain();
        std::unique_lock held{mutex_};
        joined.wait(held, [&] { return !pending; });
        if (failure)
            std::rethrow_exception(failure);
    }

    auto get_scheduler() noexcept -> scheduler { return {*this}; }
    auto available_parallelism() const noexcept -> std::uint32_t { return static_cast<std::uint32_t>(workers_.size()); }
    auto statistics() const -> pool_statistics {
        std::lock_guard held{mutex_};
        return statistics_;
    }

private:
    void stop() noexcept {
        {
            std::lock_guard held{mutex_};
            stopping_ = true;
        }
        ready_.notify_all();
        for (auto& worker : workers_)
            worker.join();
    }

    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::size_t idle_ = 0;
    pool_statistics statistics_;
    std::optional<std::reference_wrapper<task>> head_;
    std::optional<std::reference_wrapper<task>> tail_;
    bool stopping_ = false;
    std::vector<std::thread> workers_;
};

inline auto thread_pool::scheduler::sender::get_env() const noexcept -> completes_on<scheduler, set_value_t, set_stopped_t> {
    return completes_on<scheduler, set_value_t, set_stopped_t>{scheduler{pool}};
}
}

export namespace io {
struct process_usage {
    std::uint64_t resident_bytes = 0;
    std::uint64_t cpu_nanoseconds = 0;
    std::uint32_t threads = 0;
    std::uint32_t processes = 0;
};
struct process_record {
    std::mutex mutex;
    bool live = true;
    std::int32_t pid = 0;
    std::uintptr_t handle = 0;
};
struct process_group {
    std::mutex mutex;
    std::map<std::int32_t, std::shared_ptr<process_record>> children;
};

enum class process_stdio { captured, blocking, asynchronous, merged };

struct command {
    std::vector<std::string> argv;
    std::filesystem::path cwd{};
    std::optional<std::map<std::string, std::string, std::less<>>> env{};
    std::optional<std::uint64_t> max_memory_bytes{};
    std::optional<std::uint32_t> max_cpu_seconds{};
    process_stdio stdio = process_stdio::captured;
    bool inherit_standard_error = false;
    std::optional<std::filesystem::path> standard_output{};
    std::string standard_input{};
    std::shared_ptr<process_group> processes{};
    bool kill_group_on_owner_exit = false;
    bool cooperative_stop = false;
};

template <class schedule_type> struct spawner;

struct spawn_process_t {
    template <execution::scheduler schedule_type>
    auto operator()(const schedule_type& sch, const command& cmd) const -> decltype(spawner<schedule_type>::spawn(sch, cmd)) {
        return spawner<schedule_type>::spawn(sch, cmd);
    }
};
inline constexpr spawn_process_t spawn_process{};

struct async_wait_t {
    template <class process_type> auto operator()(process_type& process) const noexcept(noexcept(process.wait())) -> decltype(process.wait()) {
        return process.wait();
    }
};
inline constexpr async_wait_t async_wait{};

template <class schedule_type> using process_t = decltype(spawn_process(std::declval<schedule_type>(), std::declval<const command&>()));

template <class component_type>
concept context = std::default_initializable<component_type> && requires(component_type& c) {
    { c.get_scheduler() } -> execution::scheduler;
    { c.run() } -> std::same_as<void>;
    { c.stop() } noexcept -> std::same_as<void>;
};
template <context context_type> using scheduler_of_t = decltype(std::declval<context_type&>().get_scheduler());

template <class payload_type> struct blocking_value {
    using stored = std::decay_t<payload_type>;
    using signature = execution::set_value_t(stored);
};
template <> struct blocking_value<void> {
    using stored = std::monostate;
    using signature = execution::set_value_t();
};

template <execution::scheduler schedule_type, class callable_type> struct blocking_sender {
    using payload_type = std::invoke_result_t<callable_type&>;
    using sender_concept = execution::sender_t;
    using completion_signatures = execution::completion_signatures<typename blocking_value<payload_type>::signature, execution::set_error_t(std::error_code),
                                                                   execution::set_error_t(std::exception_ptr), execution::set_stopped_t()>;
    schedule_type scheduler;
    std::reference_wrapper<execution::thread_pool> pool;
    callable_type work;
    auto get_env() const noexcept -> execution::completes_on<schedule_type, execution::set_value_t, execution::set_error_t, execution::set_stopped_t> {
        return {scheduler};
    }

    template <class receiver_type> struct operation {
        using operation_state_concept = execution::operation_state_t;
        using caller_env = execution::env_of_t<receiver_type>;
        using return_env = decltype(execution::env{execution::prop{execution::get_stop_token, execution::never_stop_token{}}, std::declval<caller_env>()});
        receiver_type receiver;
        callable_type work;
        std::optional<typename blocking_value<payload_type>::stored> value;
        std::variant<std::monostate, std::error_code, std::exception_ptr> error;
        bool stopped = false;

        struct returning {
            using receiver_concept = execution::receiver_t;
            operation& self;
            auto get_env() const noexcept -> return_env {
                return {execution::prop{execution::get_stop_token, execution::never_stop_token{}}, execution::get_env(self.receiver)};
            }
            void set_value() noexcept { self.complete(); }
            template <class failure_type> void set_error(failure_type e) noexcept {
                self.fail(std::move(e));
                self.complete();
            }
            void set_stopped() noexcept {
                self.stopped = true;
                self.complete();
            }
        };
        struct running {
            using receiver_concept = execution::receiver_t;
            operation& self;
            auto get_env() const noexcept -> caller_env { return execution::get_env(self.receiver); }
            void set_value() noexcept { self.run(); }
            template <class failure_type> void set_error(failure_type e) noexcept {
                self.fail(std::move(e));
                execution::start(self.back);
            }
            void set_stopped() noexcept {
                self.stopped = true;
                execution::start(self.back);
            }
        };
        using back_sender = decltype(execution::schedule(std::declval<schedule_type>()));
        using pool_sender = decltype(execution::schedule(std::declval<execution::thread_pool::scheduler>()));
        execution::connect_result_t<back_sender, returning> back;
        execution::connect_result_t<pool_sender, running> on_pool;

        operation(schedule_type scheduler, execution::thread_pool& pool, callable_type function, receiver_type out)
            : receiver(std::move(out)), work(std::move(function)), back(execution::connect(execution::schedule(scheduler), returning{*this})),
              on_pool(execution::connect(execution::schedule(pool.get_scheduler()), running{*this})) {}
        operation(operation&&) = delete;
        void start() noexcept { execution::start(on_pool); }
        template <class failure_type> void fail(failure_type e) noexcept {
            if constexpr (std::same_as<failure_type, std::error_code>)
                error.template emplace<1>(e);
            else if constexpr (std::same_as<failure_type, std::exception_ptr>)
                error.template emplace<2>(std::move(e));
            else
                error.template emplace<2>(util::make_exception_ptr(std::move(e)));
        }
        void run() noexcept {
            try {
                if constexpr (std::is_void_v<payload_type>) {
                    work();
                    value.emplace();
                } else
                    value.emplace(work());
            } catch (...) {
                fail(util::capture_current_exception());
            }
            execution::start(back);
        }
        void complete() noexcept {
            auto out = std::move(receiver);
            if (error.index() == 1)
                execution::set_error(std::move(out), std::get<1>(error));
            else if (error.index() == 2)
                execution::set_error(std::move(out), std::move(std::get<2>(error)));
            else if (stopped)
                execution::set_stopped(std::move(out));
            else if constexpr (std::is_void_v<payload_type>)
                execution::set_value(std::move(out));
            else
                execution::set_value(std::move(out), std::move(*value));
        }
    };
    template <class receiver_type> auto connect(receiver_type receiver) && -> operation<receiver_type> {
        return {scheduler, pool.get(), std::move(work), std::move(receiver)};
    }
};

template <execution::scheduler schedule_type, class callable_type>
    requires std::invocable<callable_type&>
auto blocking(schedule_type sch, execution::thread_pool& pool, callable_type fn) -> blocking_sender<schedule_type, callable_type> {
    return {std::move(sch), pool, std::move(fn)};
}
}

export namespace cores {
struct core_index {
    std::size_t value;
};

namespace detail {
template <class... tuples_type> struct single_values {
    static_assert(sizeof...(tuples_type) <= 1, "run requires one value signature; use into_variant for alternatives");
    using type = std::tuple<>;
};
template <class tuple_type> struct single_values<tuple_type> {
    using type = tuple_type;
};
template <class tuple_type> struct unwrap {
    using type = tuple_type;
};
template <class element_type> struct unwrap<std::tuple<element_type>> {
    using type = element_type;
};
template <> struct unwrap<std::tuple<>> {
    using type = void;
};
template <class... values_type> using decayed_tuple = std::tuple<std::decay_t<values_type>...>;
template <class... tuples_type> using value_variant = std::variant<std::monostate, tuples_type...>;

template <class failure_type> auto exception(failure_type&& e) noexcept -> std::exception_ptr {
    try {
        if constexpr (std::same_as<std::decay_t<failure_type>, std::exception_ptr>)
            return std::forward<failure_type>(e);
        else if constexpr (std::same_as<std::decay_t<failure_type>, std::error_code>)
            return util::make_exception_ptr(std::system_error(e));
        else
            return util::make_exception_ptr(std::forward<failure_type>(e));
    } catch (...) {
        return util::capture_current_exception();
    }
}

inline void report(std::exception_ptr error, std::string_view where) noexcept {
    try {
        std::rethrow_exception(error);
    } catch (const std::exception& e) {
        spdlog::error("{}: {}", where, e.what());
    } catch (...) {
        spdlog::error("{}", where);
    }
}

template <class schedule_type, class token_type>
using start_environment =
    execution::env<execution::prop<execution::get_start_scheduler_t, schedule_type>, execution::prop<execution::get_stop_token_t, token_type>,
                   execution::prop<execution::get_allocator_t, execution::allocator>>;

struct control_error {
    template <class failure_type> void operator()(failure_type&& e) const noexcept {
        report(exception(std::forward<failure_type>(e)), "execution resource cannot schedule control work");
        std::terminate();
    }
};

template <execution::scheduler schedule_type, class function_type> class notification {
    struct receiver {
        using receiver_concept = execution::receiver_t;
        schedule_type scheduler;
        function_type function;
        auto get_env() const noexcept -> start_environment<schedule_type, execution::never_stop_token> {
            return execution::env{execution::prop{execution::get_start_scheduler, scheduler},
                                  execution::prop{execution::get_stop_token, execution::never_stop_token{}},
                                  execution::prop{execution::get_allocator, execution::task_allocator()}};
        }
        void set_value() noexcept { function(); }
        template <class failure_type> void set_error(failure_type&& e) noexcept { control_error{}(std::forward<failure_type>(e)); }
        void set_stopped() noexcept { std::terminate(); }
    };
    using sender = decltype(execution::schedule(std::declval<schedule_type>()));
    execution::connect_result_t<sender, receiver> operation_;

public:
    notification(schedule_type scheduler, function_type function)
        : operation_(execution::connect(execution::schedule(scheduler), receiver{scheduler, std::move(function)})) {}
    notification(notification&&) = delete;
    void start() noexcept { execution::start(operation_); }
};

template <class owner_type, void (owner_type::*function_type)() noexcept> struct invoke {
    owner_type& owner;
    void operator()() const noexcept { (owner.*function_type)(); }
};

template <class... values_type> using call_value = execution::set_value_t(std::decay_t<values_type>...);
template <class... values_type>
using call_signatures = execution::completion_signatures<values_type..., execution::set_error_t(std::exception_ptr), execution::set_stopped_t()>;

template <execution::scheduler schedule_type, class make_type, bool check_stop> struct call_sender;
template <class sender_type> struct make_sender {
    sender_type sender;
    auto operator()() && -> sender_type { return std::move(sender); }
};

template <class context_type, class stored_type, class token_type> struct run_state {
    using scheduler_type = io::scheduler_of_t<context_type>;
    std::optional<stored_type> value{};
    std::exception_ptr error{};
    context_type& context;
    scheduler_type scheduler;
    token_type stop;
    execution::allocator allocator;
};

template <class context_type, class stored_type, class token_type> struct run_receiver {
    using receiver_concept = execution::receiver_t;
    run_state<context_type, stored_type, token_type>& state;
    auto get_env() const noexcept -> start_environment<io::scheduler_of_t<context_type>, token_type> {
        return execution::env{execution::prop{execution::get_start_scheduler, state.scheduler}, execution::prop{execution::get_stop_token, state.stop},
                              execution::prop{execution::get_allocator, state.allocator}};
    }
    template <class... values_type> void set_value(values_type&&... values) noexcept {
        try {
            state.value.emplace(std::forward<values_type>(values)...);
        } catch (...) {
            state.error = util::capture_current_exception();
        }
        state.context.stop();
    }
    template <class failure_type> void set_error(failure_type&& e) noexcept {
        state.error = exception(std::forward<failure_type>(e));
        state.context.stop();
    }
    void set_stopped() noexcept { state.context.stop(); }
};

template <class context_type, class sender_type, class token_type>
using run_value = typename unwrap<
    typename execution::value_types_of_t<call_sender<io::scheduler_of_t<context_type>, make_sender<sender_type>, false>,
                                         start_environment<io::scheduler_of_t<context_type>, token_type>, std::tuple, single_values>::type>::type;
template <class value_type> using run_result = std::conditional_t<std::is_void_v<value_type>, bool, std::optional<value_type>>;
}

template <io::context context_type, execution::sender sender_type, class token_type = execution::never_stop_token>
auto run(context_type& context, sender_type sender, token_type stop = {}, execution::allocator allocator = execution::task_allocator())
    -> detail::run_result<detail::run_value<context_type, sender_type, token_type>> {
    using work_sender = detail::call_sender<io::scheduler_of_t<context_type>, detail::make_sender<sender_type>, false>;
    using value = detail::run_value<context_type, sender_type, token_type>;
    using stored = std::conditional_t<std::is_void_v<value>, std::monostate, value>;
    detail::run_state<context_type, stored, token_type> state{.context = context, .scheduler = context.get_scheduler(), .stop = stop, .allocator = allocator};
    auto operation = execution::connect(work_sender{state.scheduler, state.scheduler, detail::make_sender<sender_type>{std::move(sender)}},
                                        detail::run_receiver<context_type, stored, token_type>{state});
    execution::start(operation);
    context.run();
    if (state.error)
        std::rethrow_exception(state.error);
    if constexpr (std::is_void_v<value>)
        return state.value.has_value();
    else
        return std::move(state.value);
}

namespace detail {
template <class schedule_type>
using call_environment = decltype(execution::env{execution::prop{execution::get_start_scheduler, std::declval<schedule_type>()},
                                                 execution::prop{execution::get_stop_token, execution::inplace_stop_token{}}});
template <class schedule_type, class make_type>
using call_work = decltype(execution::write_env(std::declval<std::invoke_result_t<make_type>>(), std::declval<call_environment<schedule_type>>()));

template <execution::scheduler schedule_type, class make_type, class receiver_type, bool check_stop> class call_op {
    using work_sender = call_work<schedule_type, make_type>;
    using values = execution::value_types_of_t<work_sender, execution::env_of_t<receiver_type>, decayed_tuple, value_variant>;
    struct inner_receiver {
        using receiver_concept = execution::receiver_t;
        call_op& self;
        auto get_env() const noexcept -> execution::env_of_t<receiver_type> { return execution::get_env(self.receiver_); }
        template <class... values_type> void set_value(values_type&&... value) noexcept {
            try {
                self.result_.template emplace<1>(std::in_place_type<std::tuple<std::decay_t<values_type>...>>, std::forward<values_type>(value)...);
            } catch (...) {
                self.result_.template emplace<2>(util::capture_current_exception());
            }
            self.inner_done();
        }
        template <class failure_type> void set_error(failure_type&& e) noexcept {
            self.result_.template emplace<2>(exception(std::forward<failure_type>(e)));
            self.inner_done();
        }
        void set_stopped() noexcept {
            self.result_.template emplace<3>();
            self.inner_done();
        }
    };
    using inner_op = execution::connect_result_t<work_sender, inner_receiver>;
    struct on_stop {
        call_op& self;
        void operator()() const noexcept { self.forward_stop(); }
    };
    using token = execution::stop_token_of_t<execution::env_of_t<receiver_type>>;
    template <void (call_op::*function_type)() noexcept> using message = notification<schedule_type, invoke<call_op, function_type>>;

public:
    using operation_state_concept = execution::operation_state_t;
    call_op(schedule_type here, schedule_type there, make_type make, receiver_type receiver)
        : here_(std::move(here)), there_(std::move(there)), make_(std::move(make)), receiver_(std::move(receiver)), begin_(there_, {*this}),
          stop_(there_, {*this}), ack_(here_, {*this}), done_(here_, {*this}) {}
    call_op(call_op&&) = delete;
    void start() & noexcept {
        auto stop = execution::get_stop_token(execution::get_env(receiver_));
        if constexpr (check_stop) {
            if (stop.stop_requested()) {
                execution::set_stopped(std::move(receiver_));
                return;
            }
        }
        stoppable_ = stop.stop_possible();
        if (stoppable_)
            on_stop_.emplace(std::move(stop), on_stop{*this});
        begin_.start();
    }

private:
    void begin() noexcept {
        try {
            struct connecting {
                call_op& self;
                operator inner_op() {
                    return execution::connect(
                        execution::write_env(
                            std::invoke(std::move(self.make_)),
                            call_environment<schedule_type>{
                                execution::prop{execution::get_start_scheduler, self.there_},
                                execution::prop{execution::get_stop_token, self.stoppable_ ? self.inner_stop_.get_token() : execution::inplace_stop_token{}}}),
                        inner_receiver{self});
                }
            };
            inner_.emplace(connecting{*this});
        } catch (...) {
            result_.template emplace<2>(util::capture_current_exception());
            inner_done();
            return;
        }
        execution::start(*inner_);
    }
    void stop_on_b() noexcept {
        if (!finished_on_b_.load(std::memory_order_acquire))
            inner_stop_.request_stop();
        ack_.start();
    }
    void inner_done() noexcept {
        finished_on_b_.store(true, std::memory_order_release);
        inner_.reset();
        done_.start();
    }
    void forward_stop() noexcept {
        stop_in_flight_.store(true, std::memory_order_release);
        stop_.start();
    }
    void done_on_a() noexcept {
        on_stop_.reset();
        done_arrived_.store(true, std::memory_order_release);
        try_finish();
    }
    void ack_on_a() noexcept {
        stop_in_flight_.store(false, std::memory_order_release);
        try_finish();
    }
    void try_finish() noexcept {
        if (done_arrived_.load(std::memory_order_acquire) && !stop_in_flight_.load(std::memory_order_acquire) &&
            !completed_.exchange(true, std::memory_order_acq_rel))
            finish();
    }
    void finish() noexcept {
        switch (result_.index()) {
        case 1:
            std::visit(
                [this](auto& tuple) noexcept {
                    if constexpr (!std::same_as<std::decay_t<decltype(tuple)>, std::monostate>)
                        std::apply([this](auto&... value) noexcept { execution::set_value(std::move(receiver_), std::move(value)...); }, tuple);
                },
                std::get<1>(result_));
            break;
        case 2:
            execution::set_error(std::move(receiver_), std::move(std::get<2>(result_)));
            break;
        default:
            execution::set_stopped(std::move(receiver_));
            break;
        }
    }
    schedule_type here_, there_;
    make_type make_;
    receiver_type receiver_;
    std::optional<execution::stop_callback_for_t<token, on_stop>> on_stop_;
    bool stoppable_ = false;
    std::atomic<bool> stop_in_flight_{false}, done_arrived_{false}, finished_on_b_{false}, completed_{false};
    execution::inplace_stop_source inner_stop_;
    std::optional<inner_op> inner_;
    std::variant<std::monostate, values, std::exception_ptr, std::monostate> result_;
    message<&call_op::begin> begin_;
    message<&call_op::stop_on_b> stop_;
    message<&call_op::ack_on_a> ack_;
    message<&call_op::done_on_a> done_;
};

template <execution::scheduler schedule_type, class make_type, bool check_stop> struct call_sender {
    using sender_concept = execution::sender_t;
    schedule_type here, there;
    make_type make;
    template <class self_type, class env_type>
    static consteval auto get_completion_signatures()
        -> execution::value_types_of_t<call_work<schedule_type, make_type>, env_type, call_value, call_signatures> {
        return {};
    }
    template <execution::receiver receiver_type> auto connect(receiver_type receiver) && -> call_op<schedule_type, make_type, receiver_type, check_stop> {
        return {here, there, std::move(make), std::move(receiver)};
    }
};
}

template <execution::scheduler schedule_type, class make_type>
    requires execution::sender<std::invoke_result_t<make_type>>
auto call(schedule_type here, schedule_type there, make_type make) -> detail::call_sender<schedule_type, make_type, true> {
    return {std::move(here), std::move(there), std::move(make)};
}

template <io::context resource_type> class context {
    using schedule_type = io::scheduler_of_t<resource_type>;

public:
    using scheduler_type = schedule_type;
    auto size() const noexcept -> std::size_t { return n_; }
    auto get_scheduler(std::size_t core) noexcept -> schedule_type& {
        auto& slot = schedulers_[core];
        if (!slot)
            std::terminate();
        return *slot;
    }

    void stop() {
        bool was_active = false;
        {
            std::lock_guard lock(lifecycle_);
            if (finishing_ || stopping_)
                return;
            stopping_ = true;
            was_active = active_;
        }
        for (std::size_t core = 0; core < n_; ++core)
            if (was_active)
                post(core, [this, core]() noexcept { stops_[core].root.request_stop(); });
            else
                stops_[core].root.request_stop();
    }

    template <std::invocable callable_type> void post(std::size_t core, callable_type f) {
        auto action = execution::upon_error(execution::then(execution::schedule(get_scheduler(core)), std::move(f)), detail::control_error{});
        auto required = execution::upon_stopped(std::move(action), []() noexcept { std::terminate(); });
        execution::spawn(std::move(required), operations_->get_token(),
                         execution::env{execution::prop{execution::get_start_scheduler, get_scheduler(core)},
                                        execution::prop{execution::get_stop_token, execution::never_stop_token{}},
                                        execution::prop{execution::get_allocator, execution::task_allocator()}});
    }

    template <execution::sender sender_type> void spawn(std::size_t core, sender_type sender) {
        auto handled = execution::upon_error(
            std::move(sender), [](auto&& e) noexcept { detail::report(detail::exception(std::forward<decltype(e)>(e)), "a background task failed"); });
        execution::spawn(std::move(handled), operations_->get_token(),
                         execution::env{execution::prop{execution::get_start_scheduler, get_scheduler(core)},
                                        execution::prop{execution::get_stop_token, stops_[core].root.get_token()},
                                        execution::prop{execution::get_allocator, execution::task_allocator()}});
    }

protected:
    explicit context(std::size_t n) : n_(n), schedulers_(n), stops_(std::make_unique<stop_state[]>(n)), resources_(n) {}
    context(const context&) = delete;
    void prepare() {
        std::lock_guard lock(lifecycle_);
        join_.reset();
        operations_.emplace();
        active_ = false;
        finishing_ = false;
        failure_ = {};
        roots_.store(n_);
    }
    void publish(std::size_t core, schedule_type scheduler) {
        std::lock_guard lock(lifecycle_);
        schedulers_[core].emplace(std::move(scheduler));
    }
    void activate() {
        std::lock_guard lock(lifecycle_);
        join_ = std::make_unique<join_state>(*this);
        active_ = true;
    }
    void release_join() noexcept { join_.reset(); }
    void rethrow_failure() {
        if (failure_)
            std::rethrow_exception(failure_);
    }
    void unpublish(std::size_t core) {
        std::lock_guard lock(lifecycle_);
        schedulers_[core].reset();
    }
    void attach(std::size_t core, resource_type& resource) { resources_[core] = resource; }
    void detach(std::size_t core) { resources_[core].reset(); }
    auto root_environment(std::size_t core) const noexcept -> detail::start_environment<schedule_type, execution::inplace_stop_token> {
        return execution::env{execution::prop{execution::get_start_scheduler, *schedulers_[core]},
                              execution::prop{execution::get_stop_token, stops_[core].root.get_token()},
                              execution::prop{execution::get_allocator, execution::task_allocator()}};
    }
    struct root_result {
        context& owner;
        std::size_t core;
        template <class... values_type> void operator()(execution::set_value_t, values_type&&...) const noexcept { owner.root_done(); }
        template <class failure_type> void operator()(execution::set_error_t, failure_type&& e) const noexcept {
            auto error = detail::exception(std::forward<failure_type>(e));
            {
                std::lock_guard lock(owner.lifecycle_);
                if (!owner.failure_)
                    owner.failure_ = error;
            }
            detail::report(error, std::format("core {} failed", core));
            owner.stop();
            owner.root_done();
        }
        void operator()(execution::set_stopped_t) const noexcept { owner.root_done(); }
    };
    auto token() noexcept { return operations_->get_token(); }

private:
    void stop_all() noexcept {
        for (auto& resource : resources_)
            if (resource)
                resource->get().stop();
    }
    void root_done() noexcept {
        if (roots_.fetch_sub(1) != 1)
            return;
        bool joining = false;
        {
            std::lock_guard lock(lifecycle_);
            finishing_ = true;
            active_ = false;
            joining = static_cast<bool>(join_);
        }
        if (joining)
            join_->start();
    }
    struct join_receiver {
        using receiver_concept = execution::receiver_t;
        using environment = decltype(execution::env{execution::prop{execution::get_start_scheduler, std::declval<schedule_type>()},
                                                    execution::prop{execution::get_stop_token, execution::never_stop_token{}},
                                                    execution::prop{execution::get_allocator, execution::task_allocator()}});
        context& owner;
        schedule_type scheduler;
        auto get_env() const noexcept -> environment {
            return execution::env{execution::prop{execution::get_start_scheduler, scheduler},
                                  execution::prop{execution::get_stop_token, execution::never_stop_token{}},
                                  execution::prop{execution::get_allocator, execution::task_allocator()}};
        }
        void set_value() noexcept { owner.stop_all(); }
        template <class failure_type> void set_error(failure_type&& e) noexcept { detail::control_error{}(std::forward<failure_type>(e)); }
        void set_stopped() noexcept { std::terminate(); }
    };
    struct join_operation {
        virtual ~join_operation() = default;
        virtual void start() noexcept = 0;
    };
    struct join_state final : join_operation {
        using sender = decltype(std::declval<execution::simple_counting_scope&>().join());
        execution::connect_result_t<sender, join_receiver> operation;
        explicit join_state(context& owner) : operation(execution::connect(owner.operations_->join(), join_receiver{owner, owner.get_scheduler(0)})) {}
        void start() noexcept override { execution::start(operation); }
    };
    struct stop_state {
        execution::inplace_stop_source root;
    };
    std::size_t n_;
    std::vector<std::optional<schedule_type>> schedulers_;
    std::unique_ptr<stop_state[]> stops_;
    std::optional<execution::simple_counting_scope> operations_;
    std::unique_ptr<join_operation> join_;
    std::atomic<std::size_t> roots_{0};
    bool stopping_ = false, finishing_ = false, active_ = false;
    std::exception_ptr failure_;
    std::mutex lifecycle_;
    std::vector<std::optional<std::reference_wrapper<resource_type>>> resources_;
};

template <io::context resource_type>
    requires std::constructible_from<resource_type, core_index>
class io_context : public context<resource_type> {
    using base = context<resource_type>;
    template <class body_type> struct make_root {
        body_type& body;
        typename base::scheduler_type& scheduler;
        std::size_t core;
        auto operator()() const -> std::invoke_result_t<body_type&, typename base::scheduler_type&, std::size_t> { return body(scheduler, core); }
    };

public:
    using typename base::scheduler_type;
    explicit io_context(std::size_t n = std::thread::hardware_concurrency()) : base(std::max<std::size_t>(n, 1)) {}

    template <class body_type>
        requires execution::sender<std::invoke_result_t<body_type&, scheduler_type&, std::size_t>>
    void run(body_type body) {
        this->prepare();
        std::latch ready(static_cast<std::ptrdiff_t>(this->size()));
        std::latch activated(static_cast<std::ptrdiff_t>(this->size()));
        std::latch finished(static_cast<std::ptrdiff_t>(this->size()));
        std::exception_ptr startup_error;
        std::mutex errors;
        auto remember = [&] {
            std::lock_guard lock(errors);
            if (!startup_error)
                startup_error = util::capture_current_exception();
        };
        {
            std::vector<std::jthread> threads;
            try {
                for (std::size_t core = 0; core < this->size(); ++core) {
                    threads.emplace_back([&, core] {
                        std::optional<resource_type> resource;
                        try {
                            resource.emplace(core_index{core});
                            this->attach(core, *resource);
                            this->publish(core, resource->get_scheduler());
                        } catch (...) {
                            remember();
                        }
                        ready.arrive_and_wait();
                        if (core == 0 && !startup_error) {
                            try {
                                this->activate();
                            } catch (...) {
                                remember();
                            }
                        }
                        activated.arrive_and_wait();
                        if (startup_error) {
                            this->unpublish(core);
                            this->detach(core);
                            return;
                        }
                        {
                            auto& scheduler = this->get_scheduler(core);
                            auto work = execution::let_value(execution::just(), make_root<body_type>{body, scheduler, core});
                            execution::spawn(execution::then(execution::materialize(std::move(work)), typename base::root_result{*this, core}), this->token(),
                                             this->root_environment(core));
                            resource->run();
                        }
                        if (core == 0)
                            this->release_join();
                        finished.arrive_and_wait();
                        this->unpublish(core);
                        this->detach(core);
                    });
                }
            } catch (...) {
                remember();
                auto missing = static_cast<std::ptrdiff_t>(this->size() - threads.size());
                ready.count_down(missing);
                activated.count_down(missing);
            }
        }
        if (startup_error)
            std::rethrow_exception(startup_error);
        this->rethrow_failure();
    }
};

}
