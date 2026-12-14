export module metrics;
import std;
import utility;
import coroutine;
import async;
import cas;
import process;
import durability;

export namespace metrics {
#ifdef FUGHETTA_LIMITS
struct limit_exceeded : std::runtime_error, util::retained_exception {
    using std::runtime_error::runtime_error;
    auto retain() const noexcept -> std::exception_ptr override;
};
auto limit_exceeded::retain() const noexcept -> std::exception_ptr { return util::copy_current_exception(*this); }

struct usage {
    std::uint64_t accepted{}, rejected{}, used{};
    std::int64_t resets_at{};
    std::optional<std::uint64_t> limit{};
};

class window {
public:
    auto admit(std::optional<std::uint64_t> limit) -> bool {
        std::lock_guard lock(mutex_);
        advance();
        if (limit && current_.used >= *limit) {
            ++current_.rejected;
            return false;
        }
        ++current_.used;
        ++current_.accepted;
        return true;
    }

    auto snapshot(std::optional<std::uint64_t> limit) -> usage {
        std::lock_guard lock(mutex_);
        advance();
        auto copy = current_;
        copy.limit = limit;
        return copy;
    }

private:
    void advance() {
        const auto now = std::chrono::floor<std::chrono::minutes>(std::chrono::system_clock::now());
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
        if (seconds >= current_.resets_at) {
            current_.resets_at = seconds + 60;
            current_.used = 0;
        }
    }
    std::mutex mutex_;
    usage current_{};
};

struct admission {
    std::optional<std::reference_wrapper<window>> compiler{};
    std::optional<std::uint64_t> limit{};
    void start() const {
        if (compiler && !compiler->get().admit(limit))
            throw limit_exceeded("expected fewer workspace compilations this minute: retry next minute");
    }
};

#else
struct usage {
    std::uint64_t accepted{};
};

class volume {
public:
    void add() noexcept { count_.fetch_add(1, std::memory_order_relaxed); }
    auto snapshot() const noexcept -> usage { return {.accepted = count_.load(std::memory_order_relaxed)}; }

private:
    std::atomic<std::uint64_t> count_{};
};

struct admission {
    std::optional<std::reference_wrapper<volume>> compiler{};
    void start() const noexcept {
        if (compiler)
            compiler->get().add();
    }
};
#endif

struct invalidations {
    std::uint64_t inputs{}, dependencies{}, missing_results{};
};

struct activity {
    std::uint64_t calls{}, total_ns{}, busy_ns{}, longest_ns{};
};

struct action {
    std::uint64_t demands{}, roots{}, cache_hits{}, validation_reuses{}, candidate_attempts{}, validated_reads{}, shared_reads{}, joined{}, cross_world_reuse{},
        executions{}, completed{}, cancelled{}, aborted{}, active{};
    std::uint64_t diagnostics{}, read_edges{}, immutable_reads{}, result_bytes{}, elapsed_ns{}, run_ns{}, result_store_ns{}, record_store_ns{}, validation_ns{},
        peak_active{};
    std::uint64_t product_count{}, product_bytes{}, reused_declarations{}, demand_ns{}, max_demand_ns{};
    invalidations invalidated{};
    cas::cache_statistics values{};
    activity native{};
};

using actions = std::map<std::string, action, std::less<>>;

struct report {
    usage tool_calls, compiler_runs;
    actions evaluations{};
    cas::cache_statistics records{};
    cas::store_statistics content_store{};
    execution::pool_statistics workers{};
    native_process::resource_sample process{};
    std::optional<durability::storage_sample> storage{};
};

struct counter {
    std::atomic<std::uint64_t> value{};
    void add(std::uint64_t n = 1) noexcept { value.fetch_add(n, std::memory_order_relaxed); }
    void maximize(std::uint64_t n) noexcept {
        auto previous = get();
        while (previous < n && !value.compare_exchange_weak(previous, n, std::memory_order_relaxed)) {
        }
    }
    auto get() const noexcept -> std::uint64_t { return value.load(std::memory_order_relaxed); }
};

class intervals {
    using clock = std::chrono::steady_clock;
    static auto nanos(clock::duration duration) -> std::uint64_t { return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count(); }
    mutable std::mutex mutex_;
    activity totals_;
    std::size_t active_{};
    clock::time_point first_{};

public:
    class scope {
        intervals& owner_;
        clock::time_point start_;

    public:
        explicit scope(intervals& owner) : owner_(owner) {
            std::lock_guard held(owner_.mutex_);
            start_ = clock::now();
            if (owner_.active_++ == 0)
                owner_.first_ = start_;
        }
        scope(const scope&) = delete;
        auto operator=(const scope&) -> scope& = delete;
        ~scope() {
            std::lock_guard held(owner_.mutex_);
            const auto end = clock::now();
            const auto elapsed = nanos(end - start_);
            auto& totals = owner_.totals_;
            ++totals.calls;
            totals.total_ns += elapsed;
            totals.longest_ns = std::max(totals.longest_ns, elapsed);
            if (--owner_.active_ == 0)
                totals.busy_ns += nanos(end - owner_.first_);
        }
    };

    auto snapshot() const -> activity {
        std::lock_guard held(mutex_);
        auto result = totals_;
        if (active_)
            result.busy_ns += nanos(clock::now() - first_);
        return result;
    }
};

struct measurements {
    counter count, bytes, reused_declarations;
    intervals native;
    void add(std::uint64_t size) noexcept {
        count.add();
        bytes.add(size);
    }
};

class timer {
    using clock = std::chrono::steady_clock;
    clock::time_point start_ = clock::now();

public:
    auto record(counter& destination) noexcept -> std::uint64_t {
        const auto now = clock::now();
        const auto duration = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - start_).count());
        destination.add(duration);
        start_ = now;
        return duration;
    }
};

struct duration {
    timer elapsed;
    counter& total;
    std::optional<std::reference_wrapper<counter>> maximum{};
    ~duration() {
        const auto ns = elapsed.record(total);
        if (maximum)
            maximum->get().maximize(ns);
    }
};

struct untimed {
    void ran() const noexcept {}
    void stored() const noexcept {}
    void finish(std::size_t, std::size_t, std::size_t) const noexcept {}
};

template <class action_type> struct counters {
    counter demands, roots, cache_hits, validation_reuses, candidate_attempts, validated_reads, shared_reads, joined, cross_world_reuse, executions, completed,
        cancelled, aborted, active;
    counter diagnostics, read_edges, immutable_reads, result_bytes, elapsed_ns, run_ns, result_store_ns, record_store_ns, validation_ns, peak_active;
    counter changed_inputs, changed_dependencies, missing_results, demand_ns, max_demand_ns;
    measurements work;

    auto snapshot() const -> action {
        return {.demands = demands.get(),
                .roots = roots.get(),
                .cache_hits = cache_hits.get(),
                .validation_reuses = validation_reuses.get(),
                .candidate_attempts = candidate_attempts.get(),
                .validated_reads = validated_reads.get(),
                .shared_reads = shared_reads.get(),
                .joined = joined.get(),
                .cross_world_reuse = cross_world_reuse.get(),
                .executions = executions.get(),
                .completed = completed.get(),
                .cancelled = cancelled.get(),
                .aborted = aborted.get(),
                .active = active.get(),
                .diagnostics = diagnostics.get(),
                .read_edges = read_edges.get(),
                .immutable_reads = immutable_reads.get(),
                .result_bytes = result_bytes.get(),
                .elapsed_ns = elapsed_ns.get(),
                .run_ns = run_ns.get(),
                .result_store_ns = result_store_ns.get(),
                .record_store_ns = record_store_ns.get(),
                .validation_ns = validation_ns.get(),
                .peak_active = peak_active.get(),
                .product_count = work.count.get(),
                .product_bytes = work.bytes.get(),
                .reused_declarations = work.reused_declarations.get(),
                .demand_ns = demand_ns.get(),
                .max_demand_ns = max_demand_ns.get(),
                .invalidated = {changed_inputs.get(), changed_dependencies.get(), missing_results.get()},
                .native = work.native.snapshot()};
    }

    class execution {
    public:
        void begin(counters& counts, coroutine::stop_token token) noexcept {
            counts_ = counts;
            token_ = token;
            start_ = std::chrono::steady_clock::now();
            counts.executions.add();
            counts.peak_active.maximize(counts.active.value.fetch_add(1, std::memory_order_relaxed) + 1);
        }
        void ran() noexcept { phase_.record(counts_->get().run_ns); }
        void stored() noexcept { phase_.record(counts_->get().result_store_ns); }
        void finish(std::size_t issues, std::size_t reads, std::size_t bytes) noexcept {
            phase_.record(counts_->get().record_store_ns);
            counts_->get().diagnostics.add(issues);
            counts_->get().read_edges.add(reads);
            counts_->get().result_bytes.add(bytes);
            counts_->get().completed.add();
            finished_ = true;
        }
        ~execution() {
            if (!counts_)
                return;
            const auto elapsed = std::chrono::steady_clock::now() - start_;
            counts_->get().elapsed_ns.add(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
            counts_->get().active.value.fetch_sub(1, std::memory_order_relaxed);
            if (!finished_)
                (token_.stop_requested() ? counts_->get().cancelled : counts_->get().aborted).add();
        }

    private:
        timer phase_;
        std::optional<std::reference_wrapper<counters>> counts_{};
        coroutine::stop_token token_{};
        std::chrono::steady_clock::time_point start_{};
        bool finished_{};
    };
};
}
