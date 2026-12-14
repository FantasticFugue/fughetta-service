import std;
import spdlog;
import json;
import content;
import difference;
import mpmc;
import kernel;
import storage;
import async;
import coroutine;
import native;
import http;
import mcp;
import configuration;
import tools;
import front;
import principal;
import syntax;
import durability;
import process;
import workspace;
#include "../tests/storage_fixture.hpp"

namespace {
std::map<std::string, std::string> lines;
auto line_of(tools::services& svc, const std::string& project) -> const std::string& {
    auto& name = lines[project];
    if (name.empty())
        name = svc.create_worldlines(project, {}, 1).front();
    return name;
}

struct bench_row {
    std::string id;
    std::int64_t seq = 0;
    bool ok = true;
    std::string payload;
};

void report(std::string_view name, std::vector<double>& us, double seconds) {
    std::ranges::sort(us);
    const auto n = us.size();
    const auto tail = n < 100 ? us.back() : us[(99 * n - 1) / 100];
    console::print(
        std::format("{:<36} {:>6} iters | P50 {:>9.1f} us | {} {:>9.1f} us | {:>10.0f} ops/s", name, n, us[n / 2], n < 100 ? "max" : "P99", tail, n / seconds));
}

template <class callable_type> void measure(std::string_view name, std::size_t iterations, callable_type&& fn) {
    for (std::size_t i = 0; i < std::min<std::size_t>(iterations / 10 + 1, 50); ++i)
        fn(i);

    std::vector<double> us;
    us.reserve(iterations);
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < iterations; ++i) {
        const auto s = std::chrono::steady_clock::now();
        fn(i);
        const auto e = std::chrono::steady_clock::now();
        us.push_back(std::chrono::duration<double, std::micro>(e - s).count());
    }
    const auto total_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    report(name, us, total_s);
}
auto storage_change(const durability::storage_group& start, const durability::storage_group& end) -> std::string {
    if (!start.allocated_bytes || !end.allocated_bytes)
        return "unavailable";
    return std::to_string(static_cast<std::int64_t>(*end.allocated_bytes) - static_cast<std::int64_t>(*start.allocated_bytes));
}

auto stress_edits(tools::services& svc, tools::standard::bound& toolbox, const principals::actor& owner, mcp::notifier& note) -> coroutine::task<> {
    constexpr std::size_t lines = 16384, width = 64, edits_per_stage = 100;
    const std::string project = "edit-stress";
    const auto origin = svc.project_dir(project) / "large.cpp";
    std::string expected;
    expected.reserve(lines * width);
    for (std::size_t line = 0; line < lines; ++line) {
        auto function = std::format("char f_{:05}() {{ return 'A'; }}", line);
        function.resize(width - 1, ' ');
        expected += function;
        expected += '\n';
    }
    {
        std::ofstream file{origin, std::ios::binary};
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.write(expected.data(), expected.size());
        file.close();
    }
    const auto original = expected;
    const auto world = svc.workspace(project, line_of(svc, project));
    const auto initial = durability::storage_usage(svc.storage_root);
    const auto initial_rss = native_process::observe().resident_bytes;
    mcp::call_context context{.project = project, .agent = "stress"};
    const auto& worldline = line_of(svc, project);
    for (std::size_t stage = 0; stage < 3; ++stage) {
        std::vector<double> us;
        us.reserve(edits_per_stage);
        for (std::size_t i = 0; i < edits_per_stage; ++i) {
            const auto line = (i * 37 % edits_per_stage) * lines / edits_per_stage;
            constexpr auto letter_in_line = std::string_view{"char f_00000() { return '"}.size();
            const auto offset = line * width + letter_in_line;
            json::object args{{"worldline", worldline},
                              {"base_revision", world->revision()},
                              {"path", std::format("large.cpp:{}", line + 1)},
                              {"old_string", std::string(1, static_cast<char>('A' + stage))},
                              {"new_string", std::string(1, static_cast<char>('B' + stage))}};
            const auto start = std::chrono::steady_clock::now();
            auto result = co_await toolbox.call("edit", std::move(args), note, owner, context);
            us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
            if (result.error)
                throw std::runtime_error("expected the edit to succeed: " + result.text);
            ++expected[offset];
        }
        const auto revisions = (stage + 1) * edits_per_stage;
        const auto elapsed = std::accumulate(us.begin(), us.end(), 0.0) / 1e6;
        report(std::format("interface.edit_1MiB.rev_{}_{}", revisions - edits_per_stage + 1, revisions), us, elapsed);
        const auto disk = durability::storage_usage(svc.storage_root);
        console::print(std::format("  allocated byte change after {} edits: CAS {}, views {}, database {}, WAL {}, other {}", revisions,
                                   storage_change(initial.objects, disk.objects), storage_change(initial.views, disk.views),
                                   storage_change(initial.database, disk.database), storage_change(initial.wal, disk.wal),
                                   storage_change(initial.other, disk.other)));
        const auto memory = native_process::observe();
        if (memory.peak_resident_bytes)
            console::print(std::format("  peak RSS: {} bytes", *memory.peak_resident_bytes));
        const auto rss = memory.resident_bytes;
        if (initial_rss && rss)
            console::print(std::format("  process RSS change: {} bytes", static_cast<std::int64_t>(*rss) - static_cast<std::int64_t>(*initial_rss)));
    }
    auto contents = [](const std::filesystem::path& path) {
        std::ifstream input{path, std::ios::binary};
        input.exceptions(std::ios::badbit);
        return std::string{std::istreambuf_iterator<char>{input}, {}};
    };
    if (world->revision() != 3 * edits_per_stage || world->parsed(world->snapshot(), "large.cpp")->text() != expected || contents(origin) != original)
        throw std::runtime_error("expected continuous edits to produce the right revision and file contents");
}
auto agent_edits(tools::services& svc, tools::standard::bound& toolbox, const principals::actor& owner, mcp::notifier& note) -> coroutine::task<> {
    const std::string project = "agent-edits";
    const mcp::call_context context{.project = project, .agent = "bench"};
    const auto& worldline = line_of(svc, project);
    std::string base;
    std::vector<std::size_t> offsets;
    while (true) {
        auto function = std::format("int compute_{}(int value) {{\n", offsets.size());
        for (int step = 1; step <= 8; ++step)
            function += std::format("    value += {};\n", step);
        function += "    return value;\n}\n";
        if (base.size() + function.size() > (1u << 20))
            break;
        offsets.push_back(base.size());
        base += function;
    }
    base.resize(1u << 20, ' ');
    const auto middle = offsets.size() / 2;
    const auto lo = offsets[middle], hi = offsets[middle + 1];
    const auto original_function = base.substr(lo, hi - lo);
    const auto updated_function = std::format("int compute_{}(int value) {{\n    if (value < 0)\n        return -value;\n    return value * 3;\n}}\n", middle);
    const std::string old_token = "value += 8;";
    std::vector<std::size_t> sites;
    for (std::size_t i = 0; i < 8; ++i) {
        auto pos = base.find(old_token, offsets[(2 * i + 1) * offsets.size() / 16]);
        base.replace(pos, old_token.size(), "value += 9;");
        sites.push_back(pos);
    }
    const std::string marked = "value += 9;", changed = "value -= 9;";
    for (std::string name : {"function", "replace_all", "whole_file"}) {
        const auto file = name + ".cpp";
        std::string alternate = base;
        if (name == "function")
            alternate.replace(lo, hi - lo, updated_function);
        else if (name == "replace_all")
            for (auto pos : sites)
                alternate.replace(pos, marked.size(), changed);
        else
            for (auto pos : {sites.front(), sites.back()})
                alternate.replace(pos, marked.size(), changed);
        {
            std::ofstream out{svc.project_dir(project) / file, std::ios::binary};
            out.exceptions(std::ios::badbit | std::ios::failbit);
            out << base;
        }

        crdt::text_buffer<std::uint32_t> runs;
        runs.insert(1, {}, base);
        std::uint32_t id = 1;
        auto previous = runs.visible();
        syntax::parsed_file tree{file, base};
        std::vector<double> locate_us, kernel_us, parse_us, response_us, tool_us;
        const auto world = svc.workspace(project, line_of(svc, project));
        for (int i = 0; i <= 100; ++i) {
            const bool forward = i % 2 == 0;
            const auto& before = forward ? base : alternate;
            const auto& after = forward ? alternate : base;
            const auto& old_fn = forward ? original_function : updated_function;
            const auto& new_fn = forward ? updated_function : original_function;
            const auto& old_site = forward ? marked : changed;
            const auto& new_site = forward ? changed : marked;
            json::object args{{"worldline", worldline}, {"path", file}};
            std::vector<syntax::replacement> edits;
            const auto start = std::chrono::steady_clock::now();
            if (name == "function") {
                const auto pos = before.find(old_fn);
                edits.push_back({pos, pos + old_fn.size(), new_fn});
            } else if (name == "replace_all") {
                for (auto pos = before.find(old_site); pos != before.npos; pos = before.find(old_site, pos + old_site.size()))
                    edits.push_back({pos, pos + old_site.size(), new_site});
                std::ranges::reverse(edits);
            } else {
                edits = difference::byte_edits(before, after);
            }
            const auto located = std::chrono::steady_clock::now();
            if (name == "whole_file" &&
                (edits.size() != 2 || std::ranges::any_of(edits, [](const auto& e) { return e.end - e.start != 1 || e.text.size() != 1; })))
                throw std::runtime_error("expected the full submission to keep its two single-byte edits");
            for (const auto& e : edits)
                runs.apply(runs.replacement(++id, e.start, e.end, std::string{e.text}));
            auto current = runs.visible();
            const auto updated = std::chrono::steady_clock::now();
            tree = tree.changed(*current, edits);
            if (!tree.clean())
                throw std::runtime_error("expected a clean CST in " + name);
            const auto parsed = std::chrono::steady_clock::now();
            previous = std::move(current);
            if (name == "whole_file")
                args["content"] = after;
            else {
                args["old_string"] = name == "function" ? old_fn : old_site;
                args["new_string"] = name == "function" ? new_fn : new_site;
                args["replace_all"] = name == "replace_all";
            }
            args["base_revision"] = world->revision();
            const auto base_document = world->parsed(world->snapshot(), file);
            const auto called = std::chrono::steady_clock::now();
            auto result = co_await toolbox.call(name == "whole_file" ? "write" : "edit", std::move(args), note, owner, context);
            const auto done = std::chrono::steady_clock::now();
            if (result.error || result.text.contains("syntax errors on lines:"))
                throw std::runtime_error("expected the write to succeed without syntax errors: " + result.text);
            const auto reply_start = std::chrono::steady_clock::now();
            auto diff = tools::surface::files::describe_diff(file, *base_document, world->revision(), edits);
            auto reply = tools::surface::files::present_change(diff);
            const auto reply_end = std::chrono::steady_clock::now();
            if (reply.empty() || !diff.syntax_errors.empty())
                throw std::runtime_error("expected a change response without syntax errors");
            if (i > 0) {
                using micros = std::chrono::duration<double, std::micro>;
                locate_us.push_back(micros(located - start).count());
                kernel_us.push_back(micros(updated - located).count());
                parse_us.push_back(micros(parsed - updated).count());
                response_us.push_back(micros(reply_end - reply_start).count());
                tool_us.push_back(micros(done - called).count());
            }
        }
        if (world->parsed(world->snapshot(), file)->text() != alternate || previous->text() != alternate)
            throw std::runtime_error("expected a correct agent workload result: " + name);
        for (auto [stage, samples] :
             {std::pair{"locate", &locate_us}, {"crdt", &kernel_us}, {"cst", &parse_us}, {"response", &response_us}, {"tool", &tool_us}})
            report("agent." + name + "." + stage, *samples, std::accumulate(samples->begin(), samples->end(), 0.0) / 1e6);
    }
}

}

auto main() -> int {
    console::print("=== fughetta-service runtime benchmark ===");

    bench_row sample{.id = "run-42", .seq = 123456, .ok = true, .payload = "diagnostic line 1\ndiagnostic line 2\n"};
    measure("core.json.roundtrip", 10000, [&](std::size_t) {
        auto s = json::write(sample);
        auto v = json::read<bench_row>(s);
        if (!v)
            std::abort();
    });

    concurrent::queue<std::uint64_t, 4096> ring;
    std::uint64_t popped = 0;
    measure("core.mpmc.push_pop", 50000, [&](std::size_t i) {
        (void)ring.push(i);
        (void)ring.try_pop(popped);
    });

    const std::string block(4096, 'x');
    measure("model.sha256.4KiB", 5000, [&](std::size_t) {
        auto h = content::hash_of(block);
        if (h.view().empty())
            std::abort();
    });

    measure("kernel.crdt.splice_materialize", 1000, [&](std::size_t) {
        crdt::text_buffer<std::uint64_t> text;
        text.insert(0, {}, "int x = 1;");
        auto edit = text.replacement(1, 10, 10, " // ok");
        text.apply(edit);
        if (text.materialize().size() != 16)
            std::abort();
    });

    const auto db_path = std::filesystem::temp_directory_path() / std::format("fughetta-bench-{}.sqlite", std::random_device{}());
    std::error_code ec;
    std::filesystem::remove(db_path, ec);
    {
        storage::basic_database<storage::sqlite_backend> db{storage::options{.path = db_path.string()}};
        fixture::migrate_core_schema(db);
        db.upsert<fixture::projects_table>(
            {.name = "bench", .root = "/tmp/bench", .settings = sql::encoded{fixture::project_settings{}}, .revision = 1, .updated_at_ms = 1});

        std::vector<fixture::job_row> batch;
        batch.reserve(1000);
        for (int i = 0; i < 1000; ++i)
            batch.push_back({.id = std::format("b-{}", i),
                             .project = "bench",
                             .target = "build",
                             .status = fixture::job_status::passed,
                             .result = sql::encoded{fixture::job_result{true}},
                             .started_at_ms = 1000 + i,
                             .finished_at_ms = 2000 + i});

        measure("storage.sqlite.update_batch_1000", 5, [&](std::size_t) { db.batch_upsert<fixture::jobs_table>(batch); });
        if (const auto* dsn = std::getenv("FUGHETTA_TEST_POSTGRES_DSN")) {
            storage::basic_database<storage::postgres_backend> pg{{.dsn = dsn, .pool_size = 1}};
            fixture::migrate_core_schema(pg);
            const auto project = std::format("bench-{}", std::random_device{}());
            auto rows = batch;
            for (auto& row : rows) {
                row.project = project;
                row.id = project + row.id;
            }
            pg.upsert<fixture::projects_table>({.name = project, .settings = sql::encoded{fixture::project_settings{}}});
            measure("storage.postgres.update_batch_1000", 20, [&](std::size_t) { pg.batch_upsert<fixture::jobs_table>(rows); });
            pg.erase<fixture::projects_table>(project);
        }
        measure("storage.sqlite.find_pk", 2000, [&](std::size_t i) {
            auto r = db.find<fixture::jobs_table>(std::format("b-{}", i % 1000));
            if (!r)
                std::abort();
        });
        measure("storage.sqlite.select_proj_50", 500, [&](std::size_t) {
            auto rows = fixture::recent_job_summaries(db, "bench", 50);
            if (rows.size() != 50)
                std::abort();
        });
        measure("storage.sqlite.partial_update", 500,
                [&](std::size_t i) { fixture::mark_job_finished(db, std::format("b-{}", i % 1000), fixture::job_status::passed, 3000, {true}); });
    }
    std::filesystem::remove(db_path, ec);

    const auto root = std::filesystem::canonical(std::filesystem::temp_directory_path()) / std::format("fughetta-interface-bench-{}", std::random_device{}());
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "proj/src");
    std::filesystem::create_directories(root / "state");
    for (int i = 0; i < 200; ++i) {
        std::ofstream f{root / "proj/src" / std::format("file_{}.cpp", i)};
        f << "int fn_" << i << "(int x) {\n    return x + " << i << ";\n}\n";
    }

    {
        std::ofstream large{root / "proj/large.txt"};
        for (int i = 0; i < 65536; ++i)
            large << "An ordinary line of fixture text.\n";
    }
    std::ofstream{root / "proj/hello.cpp"} << "int main() { return 41; }\n";
    std::string source;
    for (int i = 0; i < 1000; ++i)
        source += std::format("int fn_{}() {{ return 41; }}\n", i);
    const auto pos = source.rfind("41");
    auto modified = source;
    modified.replace(pos, 2, "42");
    const syntax::parsed_file original{"fixture.cpp", source};
    const syntax::replacement splice{pos, pos + 2, "42"};
    measure("syntax.full_parse_1000_functions", 100, [&](std::size_t) {
        if (!syntax::parsed_file{"fixture.cpp", modified}.error_lines().empty())
            std::abort();
    });
    measure("syntax.incremental_1000_functions", 100, [&](std::size_t) {
        if (!original.changed(modified, std::span{&splice, 1}).error_lines().empty())
            std::abort();
    });
    measure("filesystem.durable_overwrite", 100, [&](std::size_t) { durability::durable_write(root / "durable.cpp", modified); });
    config::document doc{};
    std::filesystem::create_directories(root / "stress");
    std::filesystem::create_directories(root / "agents");
    doc.projects["agent-edits"].root = (root / "agents").string();
    doc.projects["edit-stress"].root = (root / "stress").string();
    config::settings pcfg{};
    pcfg.root = (root / "proj").string();
    doc.projects["bench"] = std::move(pcfg);
    config::store store{std::move(doc), root / "config.json"};
    std::mutex store_mutex;
    execution::thread_pool disk_pool{std::max(2u, std::thread::hardware_concurrency())};

    cores::io_context<native::context> ctx{1};
    ctx.run([&](native::scheduler& io, std::size_t core) -> coroutine::task<> {
        tools::workspace_registry registry;
        auto run_bench = [&](coroutine::scope&) -> coroutine::task<> {
            tools::services svc{
                .config = {.store = store, .store_mutex = store_mutex, .rt = ctx, .core = core},
                .io = io,
                .disk_pool = disk_pool,
                .registry = registry,
                .storage_root = root / "state",
            };
            tools::standard::bound toolbox{svc};
            principals::actor owner{.issuer = "local", .user = "bench", .caller = "bench", .role = principals::role::owner};
            mcp::notifier note{};
            mcp::call_context call_ctx{.project = "bench", .agent = "b1"};
            const auto& worldline = line_of(svc, "bench");
            front::context fctx{.io = io, .services = svc, .who = owner};

            auto bench_async = [&]<class callable_type>(std::string_view name, std::size_t iterations, callable_type&& fn) -> coroutine::task<> {
                for (std::size_t i = 0; i < 5; ++i)
                    co_await fn(i);
                std::vector<double> us;
                us.reserve(iterations);
                const auto t0 = std::chrono::steady_clock::now();
                for (std::size_t i = 0; i < iterations; ++i) {
                    const auto s = std::chrono::steady_clock::now();
                    co_await fn(i);
                    const auto e = std::chrono::steady_clock::now();
                    us.push_back(std::chrono::duration<double, std::micro>(e - s).count());
                }
                const auto total_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                report(name, us, total_s);
            };

            measure("interface.mcp.tools_list", 10000, [&](std::size_t) {
                auto list = toolbox.list(call_ctx);
                if (list.empty())
                    std::abort();
            });
            co_await bench_async("interface.rest.route_projects", 2000, [&](std::size_t) -> coroutine::task<> {
                auto r = co_await front::route(fctx, web::verb::get, web::target::parse("/api/v1/projects"), web::request_body{});
                if (r.head.status != http::status{200})
                    std::abort();
            });
            co_await bench_async("interface.tool.read_file", 200, [&](std::size_t i) -> coroutine::task<> {
                auto r = co_await toolbox.call("read", json::object{{"worldline", worldline}, {"path", std::format("src/file_{}.cpp", i % 200)}}, note, owner,
                                               call_ctx);
                if (r.error)
                    std::abort();
            });
            co_await bench_async("interface.tool.grep_200_files", 30, [&](std::size_t) -> coroutine::task<> {
                auto r = co_await toolbox.call("grep", json::object{{"worldline", worldline}, {"path", "src/"}, {"pattern", "return x \\+ 199"}}, note, owner,
                                               call_ctx);
                if (r.error)
                    std::abort();
            });

            auto call = [&](std::string name, json::object args) -> coroutine::task<> {
                if (name == "edit" || name == "write") {
                    auto world = svc.workspace("bench", line_of(svc, "bench"));
                    auto held = world->hold();
                    args["base_revision"] = world->revision();
                }
                args["worldline"] = worldline;
                auto result = co_await toolbox.call(name, std::move(args), note, owner, call_ctx);
                if (result.error)
                    throw std::runtime_error(std::format("expected {} to succeed: {}", name, result.text));
            };
            co_await bench_async("interface.read_range_large", 200,
                                 [&](std::size_t) -> coroutine::task<> { co_await call("read", {{"path", "large.txt:1-2"}}); });
            co_await bench_async("interface.list_directory", 100,
                                 [&](std::size_t i) -> coroutine::task<> { co_await call("read", {{"path", std::string_view{i % 2 ? "src" : "src/"}}}); });
            co_await bench_async("interface.remove_root_refusal", 200, [&](std::size_t) -> coroutine::task<> {
                auto r = co_await toolbox.call("remove", json::object{{"worldline", worldline}, {"path", "."}}, note, owner, call_ctx);
                if (!r.error)
                    std::abort();
            });
            co_await bench_async("interface.overwrite_source", 100, [&](std::size_t i) -> coroutine::task<> {
                co_await call("write", {{"path", "edit.cpp"}, {"content", std::format("int x = {};\n", i)}});
            });
            bool toggle = false;
            auto edit = [&]() -> coroutine::task<> {
                co_await call("edit", {{"path", "hello.cpp"}, {"old_string", toggle ? "42" : "41"}, {"new_string", toggle ? "41" : "42"}});
                toggle = !toggle;
            };
            co_await bench_async("interface.edit_source", 100, [&](std::size_t) -> coroutine::task<> { co_await edit(); });
            co_await call("write", {{"path", "pair.cpp"}, {"content", "int a0() { return 0; } int b0() { return 0; }"}});
            bool odd = false;
            co_await bench_async("interface.two_concurrent_edits", 100, [&](std::size_t) -> coroutine::task<> {
                auto one = [&](std::string key) -> coroutine::task<> {
                    co_await call("edit", {{"path", "pair.cpp"}, {"old_string", key + (odd ? "1" : "0")}, {"new_string", key + (odd ? "0" : "1")}});
                };
                co_await execution::when_all(one("a"), one("b"));
                odd = !odd;
            });
            measure("config.snapshot", 10000, [&](std::size_t) {
                if (!store.current())
                    std::abort();
            });
            co_await stress_edits(svc, toolbox, owner, note);
            co_await agent_edits(svc, toolbox, owner, note);
            ctx.stop();
        };
        co_await coroutine::with_scope(std::move(run_bench));
    });

    {
        workspaces::catalog reopened;
        const auto start = std::chrono::steady_clock::now();
        auto world = reopened.get(root / "stress", root / "state/views/edit-stress", lines.at("edit-stress"), root / "state");
        const auto loaded = std::chrono::steady_clock::now();
        const auto historical = world->parsed(world->snapshot(100), "large.cpp");
        const auto read = std::chrono::steady_clock::now();
        if (world->revision() != 300 || std::ranges::count(historical->text(), 'B') != 100)
            throw std::runtime_error("expected the historical revision to recover");
        console::print(std::format("  reopen 300 revisions: {:.2f} ms, first read of revision 100: {:.2f} ms",
                                   std::chrono::duration<double, std::milli>(loaded - start).count(),
                                   std::chrono::duration<double, std::milli>(read - loaded).count()));
    }
    std::filesystem::remove_all(root, ec);
    return 0;
}
