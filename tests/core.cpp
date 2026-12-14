import boost.ut;
import std;
import meta;
import fields;
import json;
import difference;
import mpmc;
import coroutine;
import singleflight;
import async;
import utility;

namespace core_test {
enum class color : std::uint8_t { red, green, blue };

struct sample_record {
    std::string name{};
    std::int64_t count = 0;
    color tint = color::red;
    std::optional<std::string> note{};
    friend auto operator==(const sample_record&, const sample_record&) -> bool = default;
};

struct finish_receiver {
    using receiver_concept = execution::receiver_t;
    std::reference_wrapper<execution::run_loop> loop;
    void set_value() noexcept { loop.get().finish(); }
    void set_error(std::exception_ptr) noexcept { loop.get().finish(); }
    void set_stopped() noexcept { loop.get().finish(); }
};

inline void drive(execution::run_loop& loop, coroutine::task<> work) {
    auto op = execution::connect(std::move(work), finish_receiver{loop});
    execution::start(op);
    loop.run();
}

struct flight_fixture {
    execution::run_loop loop;
    std::stop_source gate;
    std::int32_t calls = 0;
    bool stopped = false;

    auto compute() -> coroutine::task<std::int32_t> {
        auto call = ++calls;
        if (!co_await coroutine::stop_point(coroutine::when_signalled(loop.get_scheduler(), gate.get_token()))) {
            stopped = true;
            co_await coroutine::stop;
        }
        co_return call;
    }
    auto yield() -> execution::sender auto { return execution::schedule(loop.get_scheduler()); }
};
}

auto main() -> int {
    using namespace boost::ut;
    using namespace core_test;

    "nested file batches finish and the pool remains usable after a failed batch"_test = [] {
        execution::thread_pool pool{2};
        std::array<std::atomic<std::int32_t>, 24> visits{};
        auto batch = [&] { pool.parallel_for(6, [&](std::size_t group) { pool.parallel_for(4, [&](std::size_t i) { ++visits[group * 4 + i]; }); }); };
        expect(throws<std::runtime_error>([&] {
            pool.parallel_for(12, [](std::size_t i) {
                if (i == 3)
                    throw std::runtime_error("expected the file write to succeed");
            });
        }));
        batch();
        expect(std::ranges::all_of(visits, [](const auto& n) { return n.load() == 1; }));
    };

    "meta fixed_string and enum reflection"_test = [] {
        constexpr meta::fixed_string a{"hello"};
        constexpr meta::fixed_string b{"hello"};
        constexpr meta::fixed_string c{"world"};
        expect(a == b);
        expect(!(a == c));
        expect(a.view() == "hello");
        expect(meta::name(color::green) == "green");
        expect(meta::parse<color>("blue") == color::blue);
        expect(!meta::parse<color>("yellow").has_value());
        expect(meta::member_name<sample_record, 0>() == "name");
        expect(meta::member_name<sample_record, 2>() == "tint");
    };

    "json static reflection round-trip"_test = [] {
        sample_record in{.name = "fughetta", .count = 42, .tint = color::blue, .note = "音乐\n\"\\\x01"};
        const auto encoded = json::write(in);
        std::array<char, 4096> buffer;
        std::string overflow;
        auto view = json::write_to(buffer, overflow, in);
        expect(view.data() == buffer.data() && view == encoded);
        auto decoded = json::read<sample_record, json::strict>(view);
        expect(decoded.has_value());
        expect(*decoded == in);
        const auto parsed = json::read_padded<sample_record, json::strict>(std::span{buffer}.first(view.size() + 4));
        expect(parsed && *parsed == in);
        in.name.assign(buffer.size(), 'x');
        view = json::write_to(buffer, overflow, in);
        expect(view.data() == overflow.data() && view == json::write(in));
    };

    "difference unified and changed lines"_test = [] {
        const std::string before = "a\nb\nc\n";
        const std::string after = "a\nB\nc\nd\n";
        const auto u = difference::unified(before, after, "f.txt", "f.txt");
        expect(u.find("-b") != std::string::npos);
        expect(u.find("+B") != std::string::npos);
        expect(u.find("+d") != std::string::npos);
        const auto ranges = difference::changed_lines(before, after);
        expect(!ranges.empty());
    };

    "full submissions preserve disjoint edits and render correctly numbered local hunks"_test = [] {
        const std::string middle = "one\r\ntwo\rthree\nfour\nfive\nsix\nseven\neight\nnine\nten\n";
        auto check = [&](std::string old, std::string next, std::size_t groups) {
            auto edits = difference::byte_edits(old, next);
            auto projected = old;
            for (auto e : edits)
                projected.replace(e.start, e.end - e.start, e.text);
            expect(projected == next);
            expect(edits.size() >= groups);
            expect(difference::unified(old, edits, "x", "x") == difference::unified(old, next, "x", "x"));
        };
        check("café\r\n" + middle + "last", "café!\r\nextra\n" + middle + "尾", 2);
        const std::string long_line(500, 'q');
        check("A" + long_line + "尾", "BB" + long_line + "新", 2);
        check("", "new\r\n", 1);
        check("removed", "", 1);
        check(middle, middle, 0);
        const std::string old = "ab cd\r\nef";
        const std::array edits{difference::replacement{5, 6, ""}, difference::replacement{3, 5, "XY"}, difference::replacement{0, 2, "Z"}};
        expect(difference::unified(old, edits, "x", "x") == difference::unified(old, "Z XY\nef", "x", "x"));
    };

    "mpmc concurrent queue 4P4C"_test = [] {
        concurrent::queue<std::uint64_t, 64> q;
        std::uint64_t probe = 0;
        expect(!q.try_pop(probe));
        constexpr std::uint64_t per_producer = 5000;
        constexpr std::int32_t producers = 4;
        constexpr std::int32_t consumers = 4;
        std::atomic<std::uint64_t> sum_pushed{0};
        std::atomic<std::uint64_t> sum_popped{0};
        std::atomic<std::uint64_t> popped_count{0};

        std::vector<std::jthread> threads;
        for (int p = 0; p < producers; ++p) {
            threads.emplace_back([&, p] {
                for (std::uint64_t i = 1; i <= per_producer; ++i) {
                    const std::uint64_t v = static_cast<std::uint64_t>(p) * per_producer + i;
                    while (!q.push(v))
                        std::this_thread::yield();
                    sum_pushed.fetch_add(v, std::memory_order_relaxed);
                }
            });
        }
        for (int c = 0; c < consumers; ++c) {
            threads.emplace_back([&] {
                std::uint64_t v = 0;
                while (popped_count.load(std::memory_order_relaxed) < producers * per_producer) {
                    if (q.try_pop(v)) {
                        sum_popped.fetch_add(v, std::memory_order_relaxed);
                        popped_count.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        std::this_thread::yield();
                    }
                }
            });
        }
        threads.clear();
        expect(popped_count.load() == producers * per_producer);
        expect(sum_popped.load() == sum_pushed.load());
        expect(!q.try_pop(probe));
    };

    "io::blocking propagates stop tokens and coroutine::mutex queues the next owner"_test = [] {
        execution::thread_pool pool{1};
        execution::run_loop loop;
        auto sch = loop.get_scheduler();
        std::atomic<std::int32_t> ran{0};
        coroutine::stop_source cancel;
        cancel.request_stop();
        auto work = [&]() -> coroutine::task<std::int32_t> {
            co_return co_await io::blocking(sch, pool, [&] {
                ran.fetch_add(1);
                return 42;
            });
        };
        auto check = [&]() -> coroutine::task<> {
            auto res = co_await coroutine::under(cancel.get_token(), work());
            expect(!res.has_value());
            coroutine::mutex m{sch};
            coroutine::scope children;
            bool acquired = false;
            const auto next = [&]() -> coroutine::task<> {
                const auto held = co_await m.lock();
                acquired = true;
            };
            {
                const auto held = co_await m.lock();
                expect(!m.try_lock().has_value());
                children.spawn(next());
            }
            expect(!acquired);
            co_await children.join();
            expect(acquired);
        };
        drive(loop, check());
        expect(ran.load() == 0);
    };

    "when_all joins a range, stops the rest after a failure, and semaphore bounds admission"_test = [] {
        execution::run_loop loop;
        auto sch = loop.get_scheduler();
        coroutine::semaphore limit{2};
        std::size_t active = 0, peak = 0, finished = 0;
        const auto work = [&](std::size_t) -> coroutine::task<> {
            const auto admitted = co_await limit.acquire(sch);
            peak = std::max(peak, ++active);
            co_await execution::schedule(sch);
            --active;
            ++finished;
        };
        drive(loop, coroutine::when_all(std::views::iota(0uz, 5uz) | std::views::transform(work)));
        expect(finished == 5 && peak == 2);
        drive(loop, coroutine::when_all(std::views::iota(0uz, 0uz) | std::views::transform(work)));
        expect(finished == 5);

        coroutine::stop_source abandon;
        bool reached = false, abandoned = false, later = false;
        const auto impatient = [&]() -> coroutine::task<> {
            const auto admitted = co_await limit.acquire(sch);
            reached = true;
        };
        const auto watcher = [&]() -> coroutine::task<> { abandoned = !co_await coroutine::under(abandon.get_token(), impatient()); };
        const auto patient = [&]() -> coroutine::task<> {
            const auto admitted = co_await limit.acquire(sch);
            later = true;
        };
        const auto contend = [&]() -> coroutine::task<> {
            coroutine::scope children;
            {
                const auto first = co_await limit.acquire(sch);
                const auto second = co_await limit.acquire(sch);
                children.spawn(watcher());
                children.spawn(patient());
                abandon.request_stop();
                co_await execution::schedule(sch);
                expect(abandoned && !reached && !later);
            }
            co_await children.join();
            expect(later && !reached);
        };
        drive(loop, contend());

        bool failed = false, survived = false;
        const auto broken = [&](std::size_t index) -> coroutine::task<> {
            if (index == 1)
                throw std::runtime_error("expected an unbroken task");
            co_await execution::schedule(sch);
            co_await execution::schedule(sch);
            survived = true;
        };
        drive(loop, [&]() -> coroutine::task<> {
            try {
                co_await coroutine::when_all(std::views::iota(0uz, 2uz) | std::views::transform(broken));
            } catch (const std::runtime_error&) {
                failed = true;
            }
        }());
        expect(failed && !survived);
    };

    "singleflight merges concurrent observers into one computation"_test = [] {
        flight_fixture f;
        coroutine::singleflight<std::int32_t, std::int32_t> flights;
        std::vector<std::int32_t> seen;
        auto observe = [&]() -> coroutine::task<> { seen.push_back(co_await flights.run(1, f.loop.get_scheduler(), [&] { return f.compute(); })); };
        drive(f.loop, [&]() -> coroutine::task<> {
            coroutine::scope children;
            for (int i = 0; i < 3; ++i)
                children.spawn(observe());
            expect(f.calls == 1);
            expect(flights.observers(1) == 3);
            f.gate.request_stop();
            co_await children.join();
        }());
        expect(seen == std::vector{1, 1, 1});
        expect(flights.size() == 0);
        expect(!f.stopped);
    };

    "singleflight stops the computation when its last observer leaves"_test = [] {
        flight_fixture f;
        coroutine::singleflight<std::int32_t, std::int32_t> flights;
        std::vector<std::optional<std::int32_t>> seen;
        auto observe = [&](coroutine::stop_source& leave) -> coroutine::task<> {
            seen.push_back(co_await coroutine::under(leave.get_token(), flights.run(7, f.loop.get_scheduler(), [&] { return f.compute(); })));
        };
        coroutine::stop_source first, second, third;
        drive(f.loop, [&]() -> coroutine::task<> {
            coroutine::scope children;
            children.spawn(observe(first));
            children.spawn(observe(second));
            expect(flights.observers(7) == 2);
            first.request_stop();
            expect(flights.observers(7) == 1);
            co_await f.yield();
            expect(!f.stopped);
            second.request_stop();
            expect(flights.size() == 0);
            co_await f.yield();
            expect(f.stopped);
            children.spawn(observe(third));
            expect(f.calls == 2);
            f.gate.request_stop();
            co_await children.join();
        }());
        expect(seen == std::vector<std::optional<std::int32_t>>{std::nullopt, std::nullopt, 2});
    };

    "singleflight delivers synchronous values, failures and void"_test = [] {
        execution::run_loop loop;
        coroutine::singleflight<std::int32_t, std::int32_t> flights;
        coroutine::singleflight<std::int32_t, void> signals;
        std::int32_t value = 0;
        bool failed = false;
        bool signalled = false;
        drive(loop, [&]() -> coroutine::task<> {
            value = co_await flights.run(1, loop.get_scheduler(), []() -> coroutine::task<std::int32_t> { co_return 5; });
            try {
                co_await flights.run(2, loop.get_scheduler(), []() -> coroutine::task<std::int32_t> {
                    throw std::runtime_error("expected the computation to succeed");
                    co_return 0;
                });
            } catch (const std::runtime_error&) {
                failed = true;
            }
            co_await signals.run(3, loop.get_scheduler(), []() -> coroutine::task<> { co_return; });
            signalled = true;
        }());
        expect(value == 5);
        expect(failed);
        expect(signalled);
        expect(flights.size() == 0);
    };

    "singleflight keeps the factory alive after its observer leaves"_test = [] {
        flight_fixture f;
        coroutine::singleflight<std::int32_t, std::string> flights;
        std::vector<std::optional<std::string>> seen;
        auto observe = [&](coroutine::stop_source& leave) -> coroutine::task<> {
            auto make = [&f, suffix = std::string(64, 'x')]() -> coroutine::task<std::string> { co_return std::to_string(co_await f.compute()) + suffix; };
            seen.push_back(co_await coroutine::under(leave.get_token(), flights.run(1, f.loop.get_scheduler(), std::move(make))));
        };
        coroutine::stop_source first, second;
        drive(f.loop, [&]() -> coroutine::task<> {
            coroutine::scope children;
            children.spawn(observe(first));
            children.spawn(observe(second));
            first.request_stop();
            co_await f.yield();
            f.gate.request_stop();
            co_await children.join();
        }());
        expect(seen == std::vector<std::optional<std::string>>{std::nullopt, "1" + std::string(64, 'x')});
    };

    "singleflight runs from a temporary and stores results that cannot be assigned"_test = [] {
        execution::run_loop loop;
        std::pair<const std::int32_t, std::int32_t> value{0, 0};
        drive(loop, [&]() -> coroutine::task<> {
            auto work = coroutine::singleflight<std::int32_t, std::pair<const std::int32_t, std::int32_t>>{}.run(
                1, loop.get_scheduler(), []() -> coroutine::task<std::pair<const std::int32_t, std::int32_t>> { co_return {1, 2}; });
            auto result = co_await std::move(work);
            value.second = result.first + result.second;
        }());
        expect(value.second == 3);
    };

    "singleflight resumes observers on their own schedulers across threads"_test = [] {
        execution::thread_pool pool{2};
        execution::run_loop loop_a, loop_b;
        std::atomic<std::thread::id> tid_a{}, tid_b{}, resumed_a{}, resumed_b{}, cancelled_b{};
        std::atomic<std::int32_t> value_a{0}, value_b{0}, runs{0};
        std::latch started{2}, both_joined{2}, unblock_work{1};
        coroutine::singleflight<std::int32_t, std::int32_t> flights;

        auto work = [&]() -> coroutine::task<std::int32_t> {
            std::int32_t n = ++runs;
            co_return co_await io::blocking(pool.get_scheduler(), pool, [&] {
                unblock_work.wait();
                return n * 10;
            });
        };

        std::jthread thread_a([&] {
            tid_a.store(std::this_thread::get_id());
            started.count_down();
            drive(loop_a, [&]() -> coroutine::task<> {
                auto task = flights.run(42, loop_a.get_scheduler(), work);
                both_joined.count_down();
                value_a.store(co_await std::move(task));
                resumed_a.store(std::this_thread::get_id());
            }());
        });

        std::jthread thread_b([&] {
            tid_b.store(std::this_thread::get_id());
            started.count_down();
            drive(loop_b, [&]() -> coroutine::task<> {
                auto task = flights.run(42, loop_b.get_scheduler(), work);
                both_joined.count_down();
                value_b.store(co_await std::move(task));
                resumed_b.store(std::this_thread::get_id());
            }());
        });

        started.wait();
        both_joined.wait();
        while (flights.observers(42) < 2)
            std::this_thread::yield();
        unblock_work.count_down();
        thread_a.join();
        thread_b.join();

        expect(runs.load() == 1);
        expect(value_a.load() == 10);
        expect(value_b.load() == 10);
        expect(resumed_a.load() == tid_a.load());
        expect(resumed_b.load() == tid_b.load());

        execution::run_loop cancel_loop;
        std::stop_source never;
        coroutine::stop_source cancel_obs;
        std::atomic<std::thread::id> cancel_tid{};
        std::atomic<bool> observed_stop{false};
        std::latch ready{1};
        std::jthread thread_c([&] {
            cancel_tid.store(std::this_thread::get_id());
            drive(cancel_loop, [&]() -> coroutine::task<> {
                auto result =
                    co_await coroutine::under(cancel_obs.get_token(), flights.run(99, cancel_loop.get_scheduler(), [&]() -> coroutine::task<std::int32_t> {
                        ready.count_down();
                        co_await coroutine::when_signalled(pool.get_scheduler(), never.get_token());
                        co_return 1;
                    }));
                cancelled_b.store(std::this_thread::get_id());
                observed_stop.store(!result.has_value());
            }());
        });
        ready.wait();
        while (flights.observers(99) == 0)
            std::this_thread::yield();
        cancel_obs.request_stop();
        thread_c.join();
        expect(observed_stop.load());
        expect(cancelled_b.load() == cancel_tid.load());

        execution::run_loop drain_loop;
        drive(drain_loop, flights.shutdown(drain_loop.get_scheduler()));
        expect(flights.size() == 0);
    };

    "singleflight handles concurrent observers, cancellations and shutdown across threads"_test = [] {
        execution::thread_pool pool{4};
        coroutine::singleflight<std::int32_t, std::int32_t> flights;
        std::atomic<std::int32_t> completed{0};
        std::atomic<std::int32_t> stopped{0};
        constexpr std::int32_t workers = 4;
        constexpr std::int32_t iterations = 40;
        std::vector<std::jthread> threads;
        for (int w = 0; w < workers; ++w) {
            threads.emplace_back([&, w] {
                execution::run_loop loop;
                auto sch = loop.get_scheduler();
                auto cancel_after = [&](coroutine::stop_source& leave) -> coroutine::task<> {
                    co_await io::blocking(sch, pool, [] { std::this_thread::sleep_for(std::chrono::microseconds(30)); });
                    leave.request_stop();
                };
                auto worker = [&](std::int32_t key, bool cancel) -> coroutine::task<> {
                    coroutine::stop_source leave;
                    auto make = [&pool, key]() -> coroutine::task<std::int32_t> {
                        co_return co_await io::blocking(pool.get_scheduler(), pool, [key] {
                            std::this_thread::sleep_for(std::chrono::microseconds(100));
                            return key + 1;
                        });
                    };
                    coroutine::scope race;
                    if (cancel)
                        race.spawn(cancel_after(leave));
                    auto res = co_await coroutine::under(leave.get_token(), flights.run(key, sch, make));
                    co_await race.join();
                    if (res) {
                        expect(*res == key + 1);
                        completed.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        stopped.fetch_add(1, std::memory_order_relaxed);
                    }
                };
                drive(loop, [&]() -> coroutine::task<> {
                    coroutine::scope children;
                    for (int i = 0; i < iterations; ++i)
                        children.spawn(worker((i + w) % 4, ((i + w) % 3) == 0));
                    co_await children.join();
                }());
            });
        }
        threads.clear();
        execution::run_loop drain_loop;
        drive(drain_loop, flights.shutdown(drain_loop.get_scheduler()));
        expect(completed.load() + stopped.load() == workers * iterations);
        expect(flights.size() == 0);
    };

    "singleflight propagates cancellation during synchronous computation startup"_test = [] {
        coroutine::singleflight<std::int32_t, std::int32_t> flights;
        coroutine::stop_source cancel;
        std::latch entered{1};
        std::atomic<bool> saw_stop{false};
        std::optional<std::int32_t> result = 1;
        std::jthread stopper([&] {
            entered.wait();
            cancel.request_stop();
        });
        execution::run_loop loop;
        drive(loop, [&]() -> coroutine::task<> {
            result = co_await coroutine::under(cancel.get_token(), flights.run(1, loop.get_scheduler(), [&]() -> coroutine::task<std::int32_t> {
                auto token = co_await coroutine::current_token;
                entered.count_down();
                while (!token.stop_requested())
                    std::this_thread::yield();
                saw_stop.store(true);
                co_await coroutine::stop;
                co_return 1;
            }));
        }());
        stopper.join();
        expect(saw_stop.load());
        expect(!result.has_value());
        expect(flights.size() == 0);
    };

    "singleflight cleans up and drains when moving a factory throws"_test = [] {
        struct throwing_factory {
            bool& armed;
            explicit throwing_factory(bool& a) : armed(a) {}
            throwing_factory(throwing_factory&& other) : armed(other.armed) {
                if (armed)
                    throw std::runtime_error("expected the factory move to succeed");
            }
            auto operator()() -> coroutine::task<std::int32_t> { co_return 7; }
        };
        coroutine::singleflight<std::int32_t, std::int32_t> flights;
        execution::run_loop loop;
        bool armed = false;
        bool failed = false;
        std::int32_t recovered = 0;
        drive(loop, [&]() -> coroutine::task<> {
            try {
                auto task = flights.run(1, loop.get_scheduler(), throwing_factory{armed});
                armed = true;
                (void)co_await std::move(task);
            } catch (const std::runtime_error&) {
                failed = true;
            }
            expect(flights.size() == 0);
            recovered = co_await flights.run(1, loop.get_scheduler(), []() -> coroutine::task<std::int32_t> { co_return 9; });
            co_await flights.shutdown(loop.get_scheduler());
        }());
        expect(failed);
        expect(recovered == 9);
        expect(flights.size() == 0);
    };

    "an ordered log hands concurrent writers every change once, in the order it was pushed"_test = [] {
        util::ordered_log<std::uint32_t> log;
        std::mutex order;
        std::uint32_t next = 0, batches = 0;
        std::vector<std::uint32_t> seen;
        {
            std::vector<std::jthread> threads;
            for (int thread = 0; thread < 8; ++thread)
                threads.emplace_back([&] {
                    for (int round = 0; round < 500; ++round) {
                        {
                            std::lock_guard held(order);
                            log.push(next++);
                        }
                        log.drain(false, [&](std::span<const std::uint32_t> batch) {
                            ++batches;
                            seen.append_range(batch);
                        });
                    }
                });
        }
        log.drain(true, [&](std::span<const std::uint32_t> batch) { seen.append_range(batch); });
        expect(!log.busy() && seen.size() == 4000 && batches <= 4000);
        expect(std::ranges::equal(seen, std::views::iota(std::uint32_t{0}, std::uint32_t{4000})));
    };

    "an ordered log keeps a batch whose write failed ahead of later changes"_test = [] {
        util::ordered_log<std::uint32_t> log;
        log.push(1);
        log.push(2);
        expect(throws([&] { log.drain(true, [](std::span<const std::uint32_t>) { throw std::runtime_error("write must succeed"); }); }));
        log.push(3);
        std::vector<std::uint32_t> seen;
        log.drain(true, [&](std::span<const std::uint32_t> batch) { seen.append_range(batch); });
        expect(!log.busy() && seen == std::vector<std::uint32_t>{1, 2, 3});
    };

    return 0;
}
