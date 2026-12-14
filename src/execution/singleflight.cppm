export module singleflight;
import std;
export import coroutine;

export namespace coroutine {

template <class key_type, class payload_type>
    requires(std::is_void_v<payload_type> || std::copy_constructible<payload_type>)
class singleflight {

    template <class node_type> using link = std::optional<std::reference_wrapper<node_type>>;

    struct table;
    struct flight;
    struct drain_awaiter_base {
        std::shared_ptr<table> owner;
        std::reference_wrapper<void(drain_awaiter_base&) noexcept> dispatch;
        std::coroutine_handle<> handle{};
        link<drain_awaiter_base> next{};
        std::atomic<bool> completed{false};

        void wake() noexcept {
            completed.store(true, std::memory_order_release);
            dispatch.get()(*this);
        }
    };

    struct table {
        std::mutex mutex;
        std::unordered_map<key_type, std::shared_ptr<flight>> flights;
        std::size_t live = 0;
        bool closed = false;
        decltype(drain_awaiter_base::next) drainers;
    };

    struct stopped_t {};
    using outcome = std::variant<std::monostate, detail::stored<payload_type>, std::exception_ptr, stopped_t>;

    enum class claim { none, value, stopped };

    struct awaiter_base {
        struct on_stop {
            awaiter_base& self;
            void operator()() const noexcept { singleflight::abandon(self, true); }
        };
        enum class phase { starting, suspended, completed };

        std::shared_ptr<flight> node;
        stop_token token;
        std::reference_wrapper<void(awaiter_base&) noexcept> dispatch;
        std::coroutine_handle<> handle{};
        link<awaiter_base> prev{};
        link<awaiter_base> next{};
        claim claimed = claim::none;
        std::atomic<phase> state{phase::starting};

        void wake() noexcept {
            if (state.exchange(phase::completed, std::memory_order_acq_rel) == phase::suspended)
                dispatch.get()(*this);
        }
    };

    template <execution::scheduler scheduler_type, class factory_type> struct awaiter : awaiter_base {
        using base = awaiter_base;
        struct resume_handle {
            awaiter& self;
            void operator()() const noexcept { self.handle.resume(); }
        };
        using notifier = cores::detail::notification<scheduler_type, resume_handle>;

        link<factory_type> pending_make;
        [[no_unique_address]] notifier message;
        std::optional<execution::stop_callback_for_t<stop_token, typename base::on_stop>> callback{};

        awaiter(std::shared_ptr<flight> n, stop_token t, scheduler_type scheduler, link<factory_type> make = {})
            : base{std::move(n), t, deliver}, pending_make(make), message(std::move(scheduler), resume_handle{*this}) {}
        awaiter(const awaiter&) = delete;
        ~awaiter() {
            callback.reset();
            if (this->state.load(std::memory_order_acquire) != base::phase::completed)
                singleflight::abandon(*this, false);
        }

        static void deliver(awaiter_base& raw) noexcept { static_cast<awaiter&>(raw).message.start(); }

        auto await_ready() const noexcept -> bool { return false; }
        auto await_suspend(std::coroutine_handle<> h) -> bool {
            this->handle = h;
            base& self = *this;
            {
                std::lock_guard lock(this->node->owner->mutex);
                if (this->node->done) {
                    this->claimed = claim::value;
                    this->state.store(base::phase::completed, std::memory_order_relaxed);
                    return false;
                }
                this->prev = this->node->tail;
                (this->node->tail ? this->node->tail->get().next : this->node->head) = self;
                this->node->tail = self;
            }
            callback.emplace(this->token, typename base::on_stop{self});
            if (pending_make)
                singleflight::launch(this->node, pending_make->get());
            return this->state.exchange(base::phase::suspended, std::memory_order_acq_rel) != base::phase::completed;
        }
        auto await_resume() const noexcept -> claim { return this->claimed; }
    };

    template <execution::scheduler scheduler_type> struct drain_awaiter : drain_awaiter_base {
        using base = drain_awaiter_base;
        struct resume_handle {
            drain_awaiter& self;
            void operator()() const noexcept { self.handle.resume(); }
        };
        using notifier = cores::detail::notification<scheduler_type, resume_handle>;

        [[no_unique_address]] notifier message;

        drain_awaiter(std::shared_ptr<table> o, scheduler_type scheduler) : base{std::move(o), deliver}, message(std::move(scheduler), resume_handle{*this}) {}
        drain_awaiter(const drain_awaiter&) = delete;
        ~drain_awaiter() {
            if (this->completed.load(std::memory_order_acquire))
                return;
            const base& self = *this;
            std::lock_guard lock(this->owner->mutex);
            link<base> previous;
            for (auto at = this->owner->drainers; at; previous = at, at = at->get().next) {
                if (std::addressof(at->get()) == std::addressof(self)) {
                    (previous ? previous->get().next : this->owner->drainers) = this->next;
                    break;
                }
            }
        }

        static void deliver(drain_awaiter_base& raw) noexcept { static_cast<drain_awaiter&>(raw).message.start(); }

        auto await_ready() const noexcept -> bool { return false; }
        auto await_suspend(std::coroutine_handle<> h) noexcept -> bool {
            this->handle = h;
            std::lock_guard lock(this->owner->mutex);
            if (this->owner->live == 0) {
                this->completed.store(true, std::memory_order_relaxed);
                return false;
            }
            this->next = std::exchange(this->owner->drainers, link<base>{*this});
            return true;
        }
        void await_resume() const noexcept {}
    };

    struct receiver {
        using receiver_concept = execution::receiver_t;
        flight& self;

        auto get_env() const noexcept -> detail::env { return {self.source.get_token()}; }
        template <class... mapped_types> void set_value(mapped_types&&... vs) noexcept {
            try {
                self.result.template emplace<1>(std::forward<mapped_types>(vs)...);
            } catch (...) {
                self.result.template emplace<2>(util::capture_current_exception());
            }
            singleflight::finish(self);
        }
        void set_error(std::exception_ptr e) noexcept {
            self.result.template emplace<2>(std::move(e));
            singleflight::finish(self);
        }
        void set_stopped() noexcept {
            self.result.template emplace<3>();
            singleflight::finish(self);
        }
    };

    struct driver {
        execution::connect_result_t<task<payload_type>, receiver> op;
        driver(task<payload_type> work, receiver r) : op(execution::connect(std::move(work), r)) {}
    };

    struct flight {
        flight(std::shared_ptr<table> t, key_type k) : owner(std::move(t)), key(std::move(k)) {}

        std::shared_ptr<table> owner;
        key_type key;
        stop_source source;
        std::size_t observers = 0;
        bool done = false;
        outcome result{};
        decltype(awaiter_base::next) head;
        decltype(awaiter_base::next) tail;
        std::shared_ptr<flight> running;
        std::optional<driver> work;
    };

public:
    singleflight() : table_(std::make_shared<table>()) {}

    template <execution::scheduler scheduler_type, class factory_type, class observer_type = std::monostate>
        requires std::same_as<std::invoke_result_t<factory_type&>, task<payload_type>>
    auto run(key_type key, scheduler_type scheduler, factory_type make, observer_type joined = {}) const -> task<payload_type> {
        return join(table_, std::move(key), std::move(scheduler), std::move(make), std::move(joined));
    }

    template <execution::scheduler scheduler_type> auto shutdown(scheduler_type scheduler) const -> task<> { return drain(table_, std::move(scheduler)); }

    auto observers(const key_type& key) const -> std::size_t {
        std::lock_guard lock(table_->mutex);
        auto found = table_->flights.find(key);
        return found == table_->flights.end() ? 0 : found->second->observers;
    }

    auto size() const -> std::size_t {
        std::lock_guard lock(table_->mutex);
        return table_->flights.size();
    }

private:
    template <execution::scheduler scheduler_type, class factory_type, class observer_type>
    static auto join(std::shared_ptr<table> owner, key_type key, scheduler_type scheduler, factory_type make, observer_type joined) -> task<payload_type> {
        auto token = co_await current_token;
        if (token.stop_requested())
            co_await stop;
        std::shared_ptr<flight> node;
        bool fresh = false;
        {
            std::lock_guard lock(owner->mutex);
            if (!owner->closed) {
                auto found = owner->flights.find(key);
                if (found == owner->flights.end()) {
                    auto created = std::make_shared<flight>(owner, key);
                    found = owner->flights.emplace(std::move(key), std::move(created)).first;
                    ++owner->live;
                    fresh = true;
                }
                node = found->second;
                ++node->observers;
            }
        }
        if (!node)
            co_await stop;
        if constexpr (!std::same_as<observer_type, std::monostate>) {
            static_assert(std::is_nothrow_invocable_v<observer_type&>);
            if (!fresh)
                joined();
        }
        if (co_await awaiter<scheduler_type, factory_type>{node, token, std::move(scheduler), fresh ? link<factory_type>{make} : std::nullopt} ==
            claim::stopped)
            co_await stop;
        auto& result = node->result;
        if (result.index() == 2)
            std::rethrow_exception(std::get<2>(result));
        if (result.index() == 3)
            co_await stop;
        if constexpr (!std::is_void_v<payload_type>)
            co_return std::get<1>(result);
    }

    template <execution::scheduler scheduler_type> static auto drain(std::shared_ptr<table> owner, scheduler_type scheduler) -> task<> {
        std::vector<std::shared_ptr<flight>> pending;
        {
            std::lock_guard lock(owner->mutex);
            owner->closed = true;
            pending.reserve(owner->flights.size());
            for (auto& [_, f] : owner->flights)
                pending.push_back(std::move(f));
            owner->flights.clear();
        }
        for (auto& f : pending)
            f->source.request_stop();
        pending.clear();
        co_await drain_awaiter<scheduler_type>{std::move(owner), std::move(scheduler)};
    }

    template <class factory_type> static auto compute(factory_type make) -> task<payload_type> {
        if constexpr (std::is_void_v<payload_type>)
            co_await std::invoke(make);
        else
            co_return co_await std::invoke(make);
    }

    template <class factory_type> static void launch(const std::shared_ptr<flight>& node, factory_type& make) noexcept {
        if (node->source.stop_requested()) {
            node->result.template emplace<3>();
            finish(*node);
            return;
        }
        try {
            node->work.emplace(compute(std::move(make)), receiver{*node});
        } catch (...) {
            node->result.template emplace<2>(util::capture_current_exception());
            finish(*node);
            return;
        }
        node->running = node;
        execution::start(node->work->op);
    }

    static void forget(flight& f) noexcept {
        auto& flights = f.owner->flights;
        auto found = flights.find(f.key);
        if (found != flights.end() && std::addressof(*found->second) == std::addressof(f))
            flights.erase(found);
    }

    static void release_live(table& t) noexcept {
        link<drain_awaiter_base> ready;
        {
            std::lock_guard lock(t.mutex);
            if (--t.live == 0)
                ready = std::exchange(t.drainers, {});
        }
        while (ready) {
            const auto next = ready->get().next;
            ready->get().wake();
            ready = next;
        }
    }

    static void finish(flight& f) noexcept {
        auto keep = std::move(f.running);
        auto owner = f.owner;
        link<awaiter_base> ready;
        {
            std::lock_guard lock(owner->mutex);
            f.done = true;
            forget(f);
            ready = std::exchange(f.head, {});
            f.tail.reset();
            for (auto w = ready; w; w = w->get().next)
                w->get().claimed = claim::value;
        }
        while (ready) {
            const auto next = ready->get().next;
            ready->get().wake();
            ready = next;
        }
        f.work.reset();
        keep.reset();
        release_live(*owner);
    }

    static void abandon(awaiter_base& w, bool resume) noexcept {
        auto node = w.node;
        bool cancel = false;
        {
            std::lock_guard lock(node->owner->mutex);
            if (w.claimed != claim::none)
                return;
            w.claimed = claim::stopped;
            (w.prev ? w.prev->get().next : node->head) = w.next;
            (w.next ? w.next->get().prev : node->tail) = w.prev;
            if (--node->observers == 0) {
                forget(*node);
                cancel = true;
            }
        }
        if (cancel)
            node->source.request_stop();
        if (resume)
            w.wake();
    }

    std::shared_ptr<table> table_;
};

}
