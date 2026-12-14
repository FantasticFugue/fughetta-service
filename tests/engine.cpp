import boost.ut;
import std;
import json;
import async;
import coroutine;
import native;
import content;
import storage;
import syntax;
import sources;
import pipeline;
import host;
import spdlog;

namespace engine_test {
using scheduler = decltype(std::declval<native::context&>().get_scheduler());

class plain_world {
public:
    plain_world(std::string name, std::map<std::string, std::string> files)
        : name_(std::make_shared<const std::string>(std::move(name))), files_(std::make_shared<const std::map<std::string, std::string>>(std::move(files))) {}

    auto id() const -> std::string_view { return *name_; }
    auto text(const std::string& key) const -> std::optional<std::string> {
        if (auto found = files_->find(key); found != files_->end())
            return found->second;
        return {};
    }
    auto look(const engine::world_input& given) const -> content::hash {
        const auto found = files_->find(std::get<engine::input::module_name>(given).path);
        return found == files_->end() ? content::hash{} : content::hash_of(found->second);
    }

private:
    std::shared_ptr<const std::string> name_;
    std::shared_ptr<const std::map<std::string, std::string>> files_;
};

struct generate {
    static constexpr std::string_view name = "generate";
    static constexpr std::uint32_t revision = 1;
    using subject_type = std::string;
    struct value_type {
        std::map<std::string, workspaces::generated_source> generated;
    };
    using diagnostic_type = std::string;
    static inline std::atomic<std::int32_t> runs = 0;

    static auto fields(const workspaces::world& world, const std::string& subject) -> std::vector<std::string> {
        const auto text = world.file(subject).bytes;
        std::vector<std::string> names;
        for (const auto line : std::views::split(std::string_view{*text}, '\n'))
            if (!line.empty())
                names.emplace_back(line.begin(), line.end());
        return names;
    }
    template <class context_type> static auto input(context_type& context, const std::string& subject) -> coroutine::task<std::vector<std::string>> {
        co_return fields(context.world(), subject);
    }
    template <class context_type>
    static auto run(context_type& context, const std::string& subject) -> coroutine::task<engine::outcome<value_type, std::string>> {
        ++runs;
        std::string code;
        for (const auto& field : fields(context.world(), subject))
            code += std::format("int get_{}();\n", field);
        co_return {.value = value_type{{{"fields.h", workspaces::generated_source::publish(context, "fields.h", std::move(code))}}}};
    }
    static auto project(const value_type& files, const engine::projection& view) -> content::hash {
        return workspaces::generated_source::project(files.generated, view);
    }
};

struct squeeze {
    static constexpr std::string_view name = "squeeze";
    static constexpr std::uint32_t revision = 1;
    using subject_type = std::string;
    using value_type = std::string;
    using diagnostic_type = std::string;
    static inline std::atomic<std::int32_t> runs = 0;

    template <class context_type> static auto input(context_type&, const std::string&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }
    template <class context_type>
    static auto run(context_type& context, const std::string& subject) -> coroutine::task<engine::outcome<std::string, std::string>> {
        ++runs;
        co_await execution::schedule(context.scheduler());
        co_await context.read(engine::input::module_name{subject});
        const auto text = context.world().text(subject);
        if (!text)
            co_return {.diagnostics = {std::format("{} does not exist", subject)}};
        auto kept = *text;
        std::erase(kept, ' ');
        co_return {.value = std::move(kept)};
    }
};

struct join {
    static constexpr std::string_view name = "join";
    static constexpr std::uint32_t revision = 1;
    using subject_type = std::vector<std::string>;
    using value_type = std::string;
    using diagnostic_type = std::string;
    static inline std::atomic<std::int32_t> runs = 0;

    template <class context_type> static auto input(context_type&, const subject_type&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }
    template <class context_type>
    static auto run(context_type& context, const subject_type& subject) -> coroutine::task<engine::outcome<std::string, std::string>> {
        ++runs;
        engine::outcome<std::string, std::string> joined{.value = std::string{}};
        for (const auto& part : co_await context.template read_all<squeeze>(subject)) {
            if (part->value)
                *joined.value += *part->value;
            joined.diagnostics.append_range(part->diagnostics);
        }
        co_return joined;
    }
};

struct ouroboros {
    static constexpr std::string_view name = "ouroboros";
    static constexpr std::uint32_t revision = 1;
    using subject_type = std::string;
    using value_type = std::string;
    using diagnostic_type = std::string;

    template <class context_type> static auto input(context_type&, const std::string&) -> coroutine::task<std::monostate> { co_return std::monostate{}; }
    template <class context_type>
    static auto run(context_type& context, const std::string& subject) -> coroutine::task<engine::outcome<std::string, std::string>> {
        co_return *(co_await context.template read<ouroboros>(subject)).outcome;
    }
};

struct plain_environment {
    static constexpr bool measured = true;
    using scheduler_type = scheduler;
    using world_type = plain_world;
    using store_type = cas::store;
    using database_type = storage::database;
};
using plain_kernel = engine::kernel<plain_environment, squeeze, join, ouroboros>;

struct source_environment {
    using scheduler_type = scheduler;
    using world_type = workspaces::world;
    using store_type = cas::store;
    using database_type = storage::database;
};
using source_kernel = engine::kernel_of<source_environment, workspaces::edit_actions, engine::actions<workspaces::slices, generate>>;

template <class context_type> auto text_of(context_type& context, const pipeline::entity& of) -> coroutine::task<std::string> {
    const auto sliced = co_await context.template read<workspaces::slices>(workspaces::source{of.module}, engine::part::body{of.name});
    std::string text;
    if (!sliced->value)
        co_return text;
    const auto found = std::ranges::find(sliced->value->symbols, of.name, &syntax::source_slice::id);
    if (found == sliced->value->symbols.end())
        co_return text;
    if (const auto whole = co_await io::blocking(context.scheduler(), context.pool(), [&] { return context.world().file(of.module).bytes; }))
        for (const auto& [begin, end] : found->origin)
            text += std::string_view{*whole}.substr(begin, end - begin);
    co_return text;
}

struct calc {
    static constexpr std::string_view contract_name = "calc.contract", frontend_name = "calc.frontend", backend_name = "calc.backend",
                                      assembly_name = "calc.assembly", configuration = "calc";
    struct verdict {
        content::hash image{};
        std::uint64_t units = 0;
    };
    using diagnostic = std::string;
    static inline std::atomic<std::int32_t> analyses = 0, generations = 0, links = 0;

    static auto id(std::string_view function) -> std::string { return std::format("syntax:function:{}", function); }
    static auto spec(pipeline::build_mode mode) -> std::string { return std::format("calc-{}", json::enum_spelling(mode)); }

    template <class context_type>
    static auto analyze(context_type& context, const pipeline::site& where) -> coroutine::task<engine::outcome<pipeline::lowered, std::string>> {
        ++analyses;
        const auto& of = where.at;
        const auto text = co_await text_of(context, of);
        const auto body = text.substr(std::min(text.find('{'), text.size()));
        std::string calls;
        for (std::size_t at = 0; (at = body.find('(', at)) != std::string::npos; ++at) {
            auto first = at;
            while (first > 0 && (std::isalnum(static_cast<unsigned char>(body[first - 1])) || body[first - 1] == '_'))
                --first;
            if (first == at)
                continue;
            const auto callee = body.substr(first, at - first);
            if (callee == "TODO")
                co_return {.diagnostics = {std::format("{} is unfinished", of.name)}};
            const auto seen = co_await context.template read<pipeline::contract<calc>>(pipeline::entity{of.module, id(callee)});
            calls += std::format("{}={};", callee, seen.digest.view());
        }
        auto lowered = body;
        std::erase_if(lowered, [](unsigned char c) { return std::isspace(c); });
        co_return {.value =
                       pipeline::lowered{{co_await context.store().put(context.scheduler(), std::make_shared<const std::string>(calls + "\n" + lowered))}}};
    }

    template <class pure_type>
    static auto generate(pure_type& pure, const pipeline::backend_key& key) -> coroutine::task<engine::outcome<pipeline::backend_unit, std::string>> {
        ++generations;
        const auto lowered = co_await pure.store().get(pure.scheduler(), key.slice);
        pipeline::backend_unit unit{.spec = key.spec, .slice = key.slice};
        for (const auto call : std::views::split(std::string_view{*lowered}.substr(0, lowered->find('\n')), ';'))
            if (const std::string_view entry{call}; !entry.empty())
                unit.externals.emplace_back(entry.substr(0, entry.find('=')));
        unit.products.entries.emplace("object", co_await pure.store().put(pure.scheduler(), std::make_shared<const std::string>(key.spec + *lowered)));
        co_return {.value = std::move(unit)};
    }

    template <class context_type>
    static auto resolve(context_type&, const pipeline::entry&, const pipeline::entity& owner, const std::string& external)
        -> coroutine::task<std::optional<pipeline::entity>> {
        co_return pipeline::entity{owner.module, id(external)};
    }

    template <class context_type>
    static auto link(context_type&, std::vector<pipeline::backend_unit> units, const pipeline::entry&)
        -> coroutine::task<engine::outcome<verdict, std::string>> {
        ++links;
        std::string image;
        for (const auto& unit : units)
            image += content::refer(unit.products).view();
        co_return {.value = verdict{content::hash_of(image), units.size()}};
    }
};
using staged_kernel = pipeline::stages<calc>::kernel<source_environment>;

auto named(const std::vector<syntax::source_slice>& symbols, std::string_view name) -> const syntax::source_slice& {
    const auto found = std::ranges::find(symbols, name, &syntax::source_slice::name);
    if (found == symbols.end())
        throw std::out_of_range(std::format("expected a slice named {}", name));
    return *found;
}
}

auto main() -> int {
    using namespace boost::ut;
    using namespace engine_test;

    const auto dsn = host::environment_value("FUGHETTA_TEST_POSTGRES_DSN");
    if (storage::database::dialect() == sql::dialect::postgres && !dsn) {
        spdlog::info("skipped: set FUGHETTA_TEST_POSTGRES_DSN to test a PostgreSQL build");
        return 0;
    }
    const auto temp = std::filesystem::temp_directory_path() / std::format("fughetta-engine-{}", std::random_device{}());
    std::filesystem::create_directories(temp);
    const auto records = [&](std::string_view name) { return storage::options{.path = (temp / name).string(), .dsn = dsn.value_or(""), .pool_size = 2}; };

    "content store deduplicates, verifies and repopulates memory from disk"_test = [&] {
        native::context context;
        auto io = context.get_scheduler();
        execution::thread_pool disk{2};
        const cas::directory files{temp / "objects"};
        const auto bytes = std::make_shared<const std::string>("shared content");
        const auto digest = content::hash_of(*bytes);
        std::atomic_uint producers{};
        disk.parallel_for(100, [&](std::size_t) {
            files.materialize(digest, [&] {
                ++producers;
                return bytes;
            });
        });
        spdlog::info("100 materializations, {} producers, {} writes", producers.load(), files.statistics().writes.count);
        expect(producers == 1 && files.statistics().writes.count == 1);
        {
            cas::memory hot{1u << 20};
            cas::local cold{files, disk};
            cas::store store{hot, cold};
            cores::run(context, [&]() -> coroutine::task<> {
                expect((co_await store.put(io, bytes)) == digest);
                expect((co_await store.put(io, std::make_shared<const std::string>(*bytes))) == digest);
                expect(*co_await store.get(io, digest) == *bytes);
                expect(!co_await store.get(io, content::hash_of("never stored")));
                co_await store.shutdown(io);
            }());
            expect(std::ranges::distance(std::filesystem::directory_iterator{temp / "objects"}) == 1);
        }
        {
            cas::memory hot{1u << 20};
            cas::local cold{files, disk};
            cas::store store{hot, cold};
            expect(!hot.find(digest));
            cores::run(context, [&]() -> coroutine::task<> {
                std::vector<cas::blob> seen(3);
                co_await coroutine::with_scope([&](coroutine::scope& readers) -> coroutine::task<> {
                    for (auto& out : seen)
                        readers.spawn([](cas::store& from, scheduler on, content::hash key, cas::blob& into) -> coroutine::task<> {
                            into = co_await from.get(on, key);
                        }(store, io, digest, out));
                    co_await readers.join();
                });
                expect(std::ranges::all_of(seen, [&](const cas::blob& found) { return found && *found == *bytes; }));
                co_await store.shutdown(io);
            }());
            expect(static_cast<bool>(hot.find(digest)));
            std::ofstream{files.path(digest), std::ios::trunc} << "tampered";
            expect(!files.load(digest));
            auto damaged = *bytes;
            damaged.front() ^= 1;
            std::ofstream{files.path(digest), std::ios::trunc} << damaged;
            expect(!files.load(digest));
            files.save(digest, *bytes);
            expect(static_cast<bool>(files.load(digest)));
        }
        const auto binary = std::make_shared<const std::string>("IR\0\xff", 4);
        const auto packed = content::hash_of(*binary);
        {
            cas::memory hot{0};
            cas::local cold{cas::directory{temp / "packed"}, disk};
            cas::store store{hot, cold};
            cores::run(context, [&]() -> coroutine::task<> {
                co_await coroutine::when_all(std::views::iota(0uz, 8uz) | std::views::transform([&](std::size_t) -> coroutine::task<> {
                                                 expect((co_await store.put(io, binary, cas::layout::packed)) == packed);
                                             }));
                expect(store.statistics().local.packed_blocks == 1);
                co_await store.shutdown(io);
            }());
        }
        const cas::directory reopened{temp / "packed"};
        const auto recovered = reopened.load(packed);
        expect(recovered && *recovered == *binary && !std::filesystem::exists(reopened.path(packed)));
    };

    "evaluation kernel reuses by actual reads, cuts off early and merges in-flight demand"_test = [&] {
        native::context context;
        auto io = context.get_scheduler();
        execution::thread_pool workers{2};
        const cas::directory files{temp / "kernel-objects"};
        storage::database database{records("kernel.sqlite")};
        const std::vector<std::string> repeated{"a", "b", "a"};
        const plain_world first{"first", {{"a", "x y"}, {"b", "z"}, {"unrelated", "1"}}};
        const plain_world spaced{"spaced", {{"a", "x   y"}, {"b", "z"}, {"unrelated", "2"}}};
        const plain_world twin{"twin", {{"a", "x   y"}, {"b", "z"}, {"unrelated", "3"}, {"c", "c c"}}};
        {
            cas::memory hot{1u << 20};
            cas::local cold{files, workers};
            cas::store store{hot, cold};
            plain_kernel kernel{store, database, workers, {.value_bytes = 0}};
            cores::run(context, [&]() -> coroutine::task<> {
                const auto built = co_await kernel.demand<join>(io, first, repeated);
                const auto readbacks = files.statistics().reads.count;
                expect(readbacks == 0);
                spdlog::info("Fresh evaluation disk reads with no value cache {}", readbacks);
                expect(*built->value == "xyzxy" && squeeze::runs == 2 && join::runs == 1);
                expect((co_await kernel.demand<join>(io, first, repeated)).digest == built.digest);
                expect(squeeze::runs == 2 && join::runs == 1);

                const auto again = co_await kernel.demand<join>(io, spaced, repeated);
                expect(again.digest == built.digest && squeeze::runs == 3 && join::runs == 1);

                expect(*(co_await kernel.demand<join>(io, twin, repeated))->value == "xyzxy");
                expect(squeeze::runs == 3 && join::runs == 1);

                const std::vector<std::string> same{"c", "c", "c"};
                const auto merged = co_await kernel.demand_all<squeeze>(io, twin, same);
                expect(merged[0].outcome == merged[1].outcome && merged[1].outcome == merged[2].outcome);
                expect(merged.size() == 3 && *merged[2]->value == "cc" && squeeze::runs == 4);

                const auto missing = co_await kernel.demand<squeeze>(io, first, "absent");
                expect(!missing->value && missing->diagnostics.size() == 1 && squeeze::runs == 5);
                const auto partial = co_await kernel.demand<join>(io, first, std::vector<std::string>{"a", "absent"});
                expect(*partial->value == "xy" && partial->diagnostics == missing->diagnostics && squeeze::runs == 5 && join::runs == 2);

                bool cyclic = false;
                try {
                    co_await kernel.demand<ouroboros>(io, first, "tail");
                } catch (const engine::cycle_error&) {
                    cyclic = true;
                }
                expect(cyclic);
                const auto totals = kernel.statistics();
                const auto& inputs = totals.at("squeeze");
                const auto& parents = totals.at("join");
                expect(inputs.validation_reuses >= 1 && inputs.executions == 5 && inputs.diagnostics == 1 && inputs.read_edges == 5 && inputs.active == 0);
                expect(parents.roots == 5 && parents.cache_hits == 3 && parents.completed == 2 && parents.read_edges == 4);
                expect(totals.at(std::string{ouroboros::name}).aborted == 1);
                spdlog::info("squeeze demands {}, executions {}, hits {}, joined {}, edges {}", inputs.demands, inputs.executions, inputs.cache_hits,
                             inputs.joined, inputs.read_edges);
                for (int i = 0; i < 20; ++i) {
                    const auto value = std::to_string(i);
                    const plain_world branch{value, {{"history", value}}};
                    expect(*(co_await kernel.demand<squeeze>(io, branch, "history"))->value == value);
                }
                co_await kernel.shutdown(io);
            }());
        }
        {
            cas::memory hot{1u << 20};
            cas::local cold{files, workers};
            cas::store store{hot, cold};
            plain_kernel kernel{store, database, workers};
            cores::run(context, [&]() -> coroutine::task<> {
                expect(*(co_await kernel.demand<join>(io, twin, repeated))->value == "xyzxy");
                const plain_world oldest{"oldest", {{"history", "0"}}};
                expect(*(co_await kernel.demand<squeeze>(io, oldest, "history"))->value == "0");
                expect(squeeze::runs == 25 && join::runs == 2);
                co_await kernel.shutdown(io);
            }());
        }
    };

    "slices separate contract from body and ignore comments and layout"_test = [] {
        const auto of = [](std::string_view text) { return syntax::parsed_file{"a.cpp", text}.slices(); };
        const auto base = of("int add(int a, int b) { return a + b; }\nint twice(int a) { return add(a, a); }\n");
        const auto laid = of("// sum\nint add(int a,\n        int b) {\n    return a + b; /* done */\n}\nint twice(int a) { return add(a, a); }\n");
        const auto body = of("int add(int a, int b) { return b + a; }\nint twice(int a) { return add(a, a); }\n");
        const auto sign = of("int add(long a, int b) { return a + b; }\nint twice(int a) { return add(a, a); }\n");
        const auto digests = [](const std::vector<syntax::source_slice>& symbols) {
            return symbols | std::views::transform([](const syntax::source_slice& symbol) { return std::tuple{symbol.id, symbol.contract, symbol.body}; }) |
                   std::ranges::to<std::vector>();
        };
        const bool same_digests = digests(base) == digests(laid), moved = base != laid, body_seen = digests(base) != digests(body);
        expect(same_digests && moved && body_seen);
        expect(named(base, "add").contract == named(body, "add").contract && named(base, "add").body != named(body, "add").body);
        expect(named(base, "twice") == named(body, "twice"));
        expect(named(base, "add").contract != named(sign, "add").contract && named(base, "twice").contract == named(sign, "twice").contract);
        expect(base.front().id == "syntax:module" && base.front().opaque);
        const auto changes_contract = [](std::string_view path, std::string_view code) {
            auto edited = std::string{code};
            edited[edited.find('1')] = '2';
            const auto before = syntax::parsed_file{path, code}.slices();
            const auto after = syntax::parsed_file{path, edited}.slices();
            expect(named(before, "value").body != named(after, "value").body);
            return named(before, "value").contract != named(after, "value").contract;
        };
        expect(!changes_contract("lib.kt", "fun value(): Int { return 1 }\n") && changes_contract("lib.kt", "inline fun value(): Int { return 1 }\n"));
        expect(!changes_contract("lib.rs", "fn value() -> i32 { 1 }\n") && changes_contract("lib.rs", "fn value<T>() -> i32 { 1 }\n") &&
               changes_contract("lib.rs", "#[inline]\nfn value() -> i32 { 1 }\n"));
        const auto broken = of("int add(int a, int b) { return (a + b; }\n");
        expect(std::ranges::contains(broken, "add", &syntax::source_slice::name) && named(broken, "add").body != named(base, "add").body);
    };

    "complete projection filters an unfinished write so slices stay reusable across worldline revisions"_test = [&] {
        const auto origin = temp / "origin", state = temp / "state";
        std::filesystem::create_directories(origin);
        const std::string start = "int one() { return 1; }\nint two() { return 2; }\n";
        const std::string edited = "int one() { return 1; }\nint two() { return 3; }\n";
        const std::string broken = "int one() { return (1; }\nint two() { return 3; }\n";
        const std::string mended = "int one() { return (1); }\nint two() { return 3; }\n";
        std::ofstream{origin / "a.cpp"} << start;
        native::context context;
        auto io = context.get_scheduler();
        execution::thread_pool workers{2};
        cas::memory hot{1u << 20};
        cas::local cold{cas::directory{temp / "source-objects"}, workers};
        cas::store store{hot, cold};
        storage::database database{records("sources.sqlite")};
        source_kernel kernel{store, database, workers};
        auto space =
            std::make_shared<workspaces::workspace>(origin, state / "world", state, storage::options{.path = {}, .dsn = dsn.value_or(""), .pool_size = 2});
        const auto at = [&] { return workspaces::world{space, workers}; };
        const auto sliced = [&](const workspaces::world& world) {
            return cores::run(context, kernel.demand<workspaces::slices>(io, world, workspaces::source{"a.cpp"})).value();
        };

        const auto snapshot = at();
        const auto paths = snapshot.layout();
        const auto listed = at();
        const auto files = snapshot.inputs();
        expect(listed.layout() == paths && at().inputs() == files);
        std::ofstream{origin / "a.cpp"} << edited;
        const auto initial = sliced(snapshot);
        expect(listed.complete("a.cpp")->document->text() == edited);
        const auto bytes = snapshot.file("a.cpp").bytes;
        expect(bytes->data() == snapshot.complete("a.cpp")->document->text().data());
        const auto external = at();
        expect(snapshot.complete("a.cpp")->document->digest() == files->files.at("a.cpp") && snapshot.complete("a.cpp")->document->text() == start);
        expect(sliced(external).digest != initial.digest && external.inputs()->files.at("a.cpp") == external.complete("a.cpp")->document->digest() &&
               external.complete("a.cpp")->document->text() == edited);
        std::ofstream{origin / "a.cpp"} << start;
        space->hold().write("a.cpp", edited, 43, 44, 44);
        const auto complete = at();
        const auto second = sliced(complete);
        expect(complete.layout() == paths && complete.inputs() == external.inputs());
        const auto shared_text = complete.file("a.cpp").bytes;
        expect(shared_text == complete.file("a.cpp").bytes && shared_text->data() == complete.complete("a.cpp")->document->text().data());
        expect(named(initial->value->symbols, "one") == named(second->value->symbols, "one"));
        expect(named(initial->value->symbols, "two").contract == named(second->value->symbols, "two").contract);
        expect(named(initial->value->symbols, "two").body != named(second->value->symbols, "two").body);

        const syntax::replacement opened{19, 19, "("};
        space->hold().write("a.cpp", std::span{&opened, 1}, workspaces::author{"writer", {}});
        const auto unfinished = at();
        const auto visible = cores::run(context, kernel.demand<workspaces::edit::visible>(io, unfinished, "a.cpp")).value();
        const auto checked = cores::run(context, kernel.demand<workspaces::edit::parse>(io, unfinished, "a.cpp")).value();
        const auto filtered = cores::run(context, kernel.demand<workspaces::edit::complete>(io, unfinished, "a.cpp")).value();
        const auto projected = *filtered->value;
        expect((*visible->value)->text() == broken && checked->value->visible == *visible->value && !checked->value->errors.empty());
        expect(filtered.outcome == cores::run(context, kernel.demand<workspaces::edit::complete>(io, at(), "a.cpp")).value().outcome);
        expect(projected->document->text() == edited && projected->document->clean());
        expect(projected->filtered.size() == 1 && projected->filtered.front().revision == 2 && !projected->filtered.front().errors.empty());
        expect(std::string{space->parsed(space->snapshot(), "a.cpp")->text()} == broken);
        {
            auto held = space->hold();
            expect(space->incomplete(*projected, "writer") == projected->filtered && space->incomplete(*projected, "reader").empty());
        }
        expect(sliced(unfinished).digest == second.digest);
        expect(*unfinished.file("a.cpp").bytes == edited);
        expect(complete.complete("a.cpp")->filtered.empty());
        space->hold().toggle(unfinished.revision(), false);
        expect(unfinished.complete("a.cpp")->filtered == projected->filtered && sliced(unfinished).digest == second.digest);
        space->hold().toggle(unfinished.revision(), true);

        space->hold().write("a.cpp", mended, 21, 21, 22);
        const auto finished = at().complete("a.cpp");
        expect(finished->filtered.empty() && finished->document->text() == mended);
        const auto last = sliced(at());
        expect(named(last->value->symbols, "one").body != named(second->value->symbols, "one").body);
        expect(named(last->value->symbols, "one").contract == named(second->value->symbols, "one").contract);
        expect(std::ranges::distance(std::filesystem::directory_iterator{state / "objects"}) == 1);

        std::ofstream{origin / "fields.txt"} << "width\nheight\n";
        expect(at().layout()->paths.size() == paths->paths.size() + 1);
        space->hold().write("fields.txt", "width\nheight\ndepth\n", 13, 13, 19);
        const auto derived = workspaces::source::generated<generate>("fields.h", "fields.txt");
        const auto header = cores::run(context, kernel.demand<workspaces::slices>(io, at(), derived)).value();
        const bool generated = std::ranges::contains(header->value->symbols, "get_depth", &syntax::source_slice::name);
        expect(generated && generate::runs == 1);
        expect(cores::run(context, kernel.demand<workspaces::slices>(io, at(), derived)).value().digest == header.digest && generate::runs == 1);

        const auto generated_from = at().inputs();
        space->hold().move("fields.txt", "schema/fields.txt");
        const auto moved = at().inputs();
        space->hold().remove("schema");
        expect(moved->files.at("schema/fields.txt") == generated_from->files.at("fields.txt") && !moved->files.contains("fields.txt") &&
               at().layout()->paths == paths->paths);

        const engine::projection key = engine::part::contract{named(last->value->symbols, "one").id};
        expect(workspaces::slices::project(*last->value, key) == named(last->value->symbols, "one").contract.blob());
        cores::run(context, kernel.shutdown(io));
    };

    "five stages cut off early, share backends, report broken readers and blame the write"_test = [&] {
        const auto origin = temp / "calc-origin", state = temp / "calc-state";
        std::filesystem::create_directories(origin);
        std::ofstream{origin / "calc.cpp"} << "int leaf(int a) { return a + 1; }\nint mid(int a) { return leaf(a) * 2; }\n"
                                              "int top(int a) { return mid(a) + leaf(a); }\nint unused(int a) { return a; }\n";
        native::context context;
        auto io = context.get_scheduler();
        execution::thread_pool workers{2};
        cas::memory hot{1u << 20};
        cas::local cold{cas::directory{temp / "calc-objects"}, workers};
        cas::store store{hot, cold};
        storage::database database{records("calc.sqlite")};
        staged_kernel kernel{store, database, workers};
        auto space =
            std::make_shared<workspaces::workspace>(origin, state / "world", state, storage::options{.path = {}, .dsn = dsn.value_or(""), .pool_size = 2});
        const auto as = [&](std::string who) { return workspaces::world{space, workers, {}, std::move(who)}; };
        const auto edit = [&](std::string_view from, std::string_view to, std::string who) {
            const auto text = std::string{space->parsed(space->snapshot(), "calc.cpp")->text()};
            const auto at = text.find(from);
            const syntax::replacement change{at, at + from.size(), to};
            space->hold().write("calc.cpp", std::span{&change, 1}, workspaces::author{std::move(who), {}});
            return space->revision();
        };
        const pipeline::entry top{"calc.cpp", calc::id("top"), pipeline::build_mode::check};
        const auto verified = [&](std::string who) { return cores::run(context, pipeline::verify<calc>(kernel, io, as(std::move(who)), top)).value(); };
        const auto broken = [&] { return cores::run(context, pipeline::conflicts(kernel, io, as("writer"), {"calc.cpp"})).value(); };
        const auto counts = [] { return std::array{calc::analyses.load(), calc::generations.load(), calc::links.load()}; };

        const auto first = verified("reader");
        expect(first->value && first->value->units == 3 && counts() == std::array{3, 3, 1});

        const auto reader = as("reader");
        const auto alone = kernel.interests.statistics(reader.observer());
        const auto layout = reader.layout();
        const auto files = reader.inputs();
        constexpr std::size_t agents = 100;
        std::size_t shared = 1;
        const auto many = [&]() -> coroutine::task<> {
            co_await coroutine::when_all(std::views::iota(0uz, agents - 1) | std::views::transform([&](std::size_t i) -> coroutine::task<> {
                                             auto world = as(std::format("peer{}", i));
                                             auto result = co_await pipeline::verify<calc>(kernel, io, world, top);
                                             if (world.layout() == layout && world.inputs() == files && result.dependencies == first.dependencies)
                                                 ++shared;
                                         }));
        };
        cores::run(context, many());
        const auto together = kernel.interests.statistics(reader.observer());
        spdlog::info("{} readers sharing layout, inputs and graph, nodes {} -> {}, routes {} -> {}, subscriptions {} -> {}", shared, alone.nodes,
                     together.nodes, alone.routes, together.routes, alone.subscriptions, together.subscriptions);
        expect(shared == agents && together.nodes == alone.nodes && together.routes == alone.routes && together.subscriptions == agents * alone.subscriptions);
        for (std::size_t i = 0; i < agents - 1; ++i)
            kernel.interests.forget(as(std::format("peer{}", i)).observer());

        edit("return a + 1;", "return a   +   1; /* same */", "writer");
        expect(verified("reader").digest == first.digest && counts() == std::array{3, 3, 1});
        expect(broken().empty());

        edit("return a   +   1;", "return a + 2;", "writer");
        const auto second = verified("reader");
        expect(second->value->image != first->value->image && counts() == std::array{4, 4, 2});
        expect(broken().empty());

        const auto portion = cores::run(context, pipeline::contracts<calc>(kernel, io, as("reader"), "calc.cpp", syntax::byte_range{0, 8})).value();
        expect(portion.size() == 1);
        edit("int unused(int a) { return a; }", "int unused(long a) { return a - 1; }", "writer");
        expect(broken().empty());
        expect(verified("reader").digest == second.digest && counts() == std::array{4, 4, 2});

        const auto delayed = as("reader");
        edit("int leaf(int a)", "int leaf(long a)", "writer");
        const auto readers = broken();
        expect(readers.size() == 1 && readers.front().observer == "reader" && readers.front().contract.name == calc::id("leaf"));
        cores::run(context, pipeline::verify<calc>(kernel, io, delayed, top));
        expect(broken().empty());
        edit("int leaf(long a)", "int leaf(int a)", "writer");
        expect(broken().empty());
        edit("int leaf(int a)", "int leaf(short a)", "writer");
        expect(broken().size() == 1);
        edit("int leaf(short a)", "int leaf(long a)", "writer");
        kernel.interests.forget(as("reader").observer());
        expect(broken().empty());

        const auto culprit = edit("return leaf(a) * 2;", "return TODO(a) * 2;", "culprit");
        const auto failed = verified("reader");
        expect(!failed->value && failed->diagnostics.size() == 1 && failed->diagnostics.front().at.name == calc::id("mid"));
        const auto blame =
            cores::run(context, pipeline::attribute(kernel, io, as("reader"), failed->diagnostics | std::views::transform(&pipeline::failure<std::string>::at)))
                .value();
        const bool attributed = blame.size() == 1 && blame.front().writes.size() == 1 && blame.front().writes.front().revision == culprit &&
                                blame.front().writes.front().handle == "culprit";
        expect(attributed);
        const auto failures = cores::run(context, pipeline::diagnose<pipeline::assembly<calc>>(kernel, io, as("reader"), top)).value();
        expect(failures.size() == 1 && failures.front().at.name == calc::id("mid"));
        cores::run(context, kernel.shutdown(io));
    };

    "worldlines share every value whose inputs agree and pay only for their differences"_test = [&] {
        const auto origin = temp / "lines-origin", state = temp / "lines-state";
        std::filesystem::create_directories(origin);
        std::ofstream{origin / "lines.cpp"} << "int twig(int a) { return a + 1; }\nint top(int a) { return twig(a) * 2; }\n";
        std::ofstream{origin / "other.cpp"} << "int extra(int a) { return a; }\n";
        native::context context;
        auto io = context.get_scheduler();
        execution::thread_pool workers{2};
        cas::memory hot{1u << 20};
        cas::local cold{cas::directory{temp / "lines-objects"}, workers};
        cas::store store{hot, cold};
        storage::database database{records("lines.sqlite")};
        staged_kernel kernel{store, database, workers};
        const auto line = [&](std::string_view name) {
            return std::make_shared<workspaces::workspace>(origin, state / name, state, storage::options{.path = {}, .dsn = dsn.value_or(""), .pool_size = 2});
        };
        const auto one = line("one"), two = line("two");
        const auto edit = [&](const std::shared_ptr<workspaces::workspace>& space, const std::string& path, std::string_view from, std::string_view to) {
            const auto text = std::string{space->parsed(space->snapshot(), path)->text()};
            const auto at = text.find(from);
            const syntax::replacement change{at, at + from.size(), to};
            space->hold().write(path, std::span{&change, 1});
        };
        const pipeline::entry top{"lines.cpp", calc::id("top"), pipeline::build_mode::check};
        const auto verified = [&](const std::shared_ptr<workspaces::workspace>& space) {
            return cores::run(context, pipeline::verify<calc>(kernel, io, workspaces::world{space, workers}, top)).value();
        };
        const auto before = std::array{calc::analyses.load(), calc::generations.load(), calc::links.load()};
        const auto spent = [&] { return std::array{calc::analyses.load() - before[0], calc::generations.load() - before[1], calc::links.load() - before[2]}; };

        const auto first = verified(one);
        expect(first->value.has_value() && spent() == std::array{2, 2, 1});
        const auto other = verified(two);
        expect(other.digest == first.digest && other.dependencies == first.dependencies && spent() == std::array{2, 2, 1});
        expect(workspaces::world{one, workers}.layout() == workspaces::world{two, workers}.layout());

        edit(two, "other.cpp", "return a;", "return a - 1;");
        expect(verified(two).digest == first.digest && spent() == std::array{2, 2, 1});

        edit(two, "lines.cpp", "return a + 1;", "return a + 2;");
        const auto forked = verified(two);
        expect(forked->value->image != first->value->image && spent() == std::array{3, 3, 2});
        expect(verified(one).digest == first.digest && spent() == std::array{3, 3, 2});

        edit(one, "lines.cpp", "return a + 1;", "return a + 2;");
        expect(verified(one).digest == forked.digest && spent() == std::array{3, 3, 2});
        cores::run(context, kernel.shutdown(io));
    };

    "a worldline that continues another computes nothing the other already computed"_test = [&] {
        const auto origin = temp / "stem-origin", state = temp / "stem-state";
        std::filesystem::create_directories(origin);
        std::ofstream{origin / "stem.cpp"} << "int bud(int a) { return a + 1; }\nint top(int a) { return bud(a) * 2; }\n";
        std::ofstream{origin / "other.cpp"} << "int idle(int a) { return a; }\n";
        native::context context;
        auto io = context.get_scheduler();
        execution::thread_pool workers{2};
        cas::memory hot{1u << 20};
        cas::local cold{cas::directory{temp / "stem-objects"}, workers};
        cas::store store{hot, cold};
        storage::database database{records("stem.sqlite")};
        const auto events = std::make_shared<engine::repetitions>();
        staged_kernel kernel{store, database, workers, {}, events};
        const storage::options journals{.path = {}, .dsn = dsn.value_or(""), .pool_size = 2};
        const auto measured = [&](std::string_view action, auto&& run) {
            const auto before = events->realized_nodes().size();
            cores::run(context, kernel.perform(io, action, "stem", [&] { run(); }));
            auto nodes = events->realized_nodes();
            nodes.erase(nodes.begin(), nodes.begin() + static_cast<std::ptrdiff_t>(before));
            return nodes;
        };
        const auto text = [](const std::shared_ptr<workspaces::workspace>& space, const std::string& path) {
            return std::string{space->parsed(space->snapshot(), path)->text()};
        };
        const auto edit = [&](const std::shared_ptr<workspaces::workspace>& space, const std::string& path, std::string_view from, std::string_view to,
                              std::string handle = {}) {
            return measured("edit.replace", [&] {
                const auto before = text(space, path);
                const auto at = before.find(from);
                const syntax::replacement change{at, at + from.size(), to};
                space->hold().write(path, std::span{&change, 1}, {std::move(handle), {}});
            });
        };
        const pipeline::entry top{"stem.cpp", calc::id("top"), pipeline::build_mode::check};
        const auto verified = [&](const std::shared_ptr<workspaces::workspace>& space) {
            return cores::run(context, pipeline::verify<calc>(kernel, io, workspaces::world{space, workers}, top)).value();
        };
        const auto before = std::array{calc::analyses.load(), calc::generations.load(), calc::links.load()};
        const auto spent = [&] { return std::array{calc::analyses.load() - before[0], calc::generations.load() - before[1], calc::links.load() - before[2]}; };
        const auto owned_by = [](const auto& nodes, const std::string& journal) {
            return std::ranges::count_if(nodes, [&](const auto& node) { return node.second.starts_with(journal); });
        };
        const auto repeated = [](auto nodes) {
            std::erase_if(nodes,
                          [](const auto& node) { return node.first != "edit.revision" && node.first != "edit.parents" && node.first != "edit.activity"; });
            std::ranges::sort(nodes);
            return nodes.size() - static_cast<std::size_t>(std::ranges::unique(nodes).begin() - nodes.begin());
        };
        std::string stem_name, branch_name, twin_name, stem_journal, branch_journal;
        auto replayed = [seen = workspaces::workspace::replayed()]() mutable {
            return workspaces::workspace::replayed() - std::exchange(seen, workspaces::workspace::replayed());
        };
        std::optional<std::remove_cvref_t<decltype(verified(std::shared_ptr<workspaces::workspace>{}).digest)>> forked_digest;
        {
            workspaces::catalog catalog;
            catalog.keep_in(journals);
            stem_name = catalog.create(origin, state, temp, {}, 1).front();
            const auto stem = catalog.get(origin, state, stem_name, temp);
            stem_journal = stem->journal();
            expect(!edit(stem, "other.cpp", "return a;", "return a - 1;", "ann").empty());
            const auto first = verified(stem);
            expect(first->value.has_value() && spent() == std::array{2, 2, 1});
            {
                auto held = stem->hold();
                expect(stem->held_in("other.cpp").size() == 1u && stem->active(1));
            }

            const auto branching = measured("edit.branch", [&] { branch_name = catalog.create(origin, state, temp, stem_name, 1).front(); });
            const auto branch = catalog.get(origin, state, branch_name, temp);
            branch_journal = branch->journal();
            expect(branching.empty()) << branching.size();
            expect(branch->revision() == 1 && branch->continues().first == stem && branch->continues().second == 1);
            expect(branch->snapshot() == stem->snapshot());

            const auto inherited = measured("edit.read", [&] {
                expect(text(branch, "other.cpp") == text(stem, "other.cpp"));
                auto held = branch->hold();
                const auto scopes = branch->held_in("other.cpp");
                expect(scopes.size() == 1u && scopes.front().handle == "ann" && scopes.front().revision == 1);
                expect(branch->active(1) && branch->written(1) == std::optional<std::string>{"other.cpp"});
            });
            expect(inherited.empty()) << inherited.size();
            const auto again = verified(branch);
            expect(again.digest == first.digest && again.dependencies == first.dependencies && spent() == std::array{2, 2, 1});

            const auto apart = edit(branch, "stem.cpp", "return a + 1;", "return a + 2;", "bob");
            expect(!apart.empty() && owned_by(apart, stem_journal) == 0);
            expect(branch->revision() == 2 && stem->revision() == 1);
            expect(text(stem, "stem.cpp").contains("return a + 1;"));
            const auto forked = verified(branch);
            forked_digest = forked.digest;
            expect(forked->value->image != first->value->image && spent() == std::array{3, 3, 2});
            expect(verified(stem).digest == first.digest && spent() == std::array{3, 3, 2});

            expect(owned_by(edit(stem, "other.cpp", "return a - 1;", "return a - 2;", "ann"), branch_journal) == 0);
            expect(stem->revision() == 2 && text(branch, "other.cpp").contains("return a - 1;"));
            expect(verified(branch).digest == forked.digest && spent() == std::array{3, 3, 2});

            expect(measured("edit.branch", [&] { twin_name = catalog.create(origin, state, temp, branch_name, 1).front(); }).empty());
            const auto twin = catalog.get(origin, state, twin_name, temp);
            expect(twin->revision() == 2 && twin->snapshot() == branch->snapshot());
            expect(verified(twin).digest == forked.digest && spent() == std::array{3, 3, 2});

            expect(owned_by(measured("edit.undo", [&] { twin->hold().toggle(1, false); }), stem_journal) == 0);
            expect(text(twin, "other.cpp").contains("return a;") && text(branch, "other.cpp").contains("return a - 1;"));
            {
                auto held = twin->hold();
                expect(!twin->active(1) && twin->active(2));
            }
            {
                auto held = branch->hold();
                expect(branch->active(1));
            }
            {
                auto held = stem->hold();
                expect(stem->active(1) && stem->active(2));
            }
            expect(repeated(events->realized_nodes()) == 0u);
        }
        {
            workspaces::catalog catalog;
            catalog.keep_in(journals);
            std::shared_ptr<workspaces::workspace> twin;
            replayed();
            const auto reopened = measured("edit.open", [&] { twin = catalog.get(origin, state, twin_name, temp); });
            const auto [branch, at] = twin->continues();
            expect(twin->revision() == 3 && at == 2 && branch->journal() == branch_journal && branch->continues().second == 1);
            expect(branch->continues().first->journal() == stem_journal && branch->continues().first->revision() == 2);
            expect(text(twin, "other.cpp").contains("return a;") && text(twin, "stem.cpp").contains("return a + 2;"));
            expect(text(branch, "other.cpp").contains("return a - 1;") && text(branch->continues().first, "other.cpp").contains("return a - 2;"));
            expect(repeated(reopened) == 0u);
            expect(std::ranges::count(reopened, std::pair{std::string{"edit.revision"}, std::format("{}@1", stem_journal)}) == 1);
            expect(std::ranges::count(reopened, std::pair{std::string{"edit.revision"}, std::format("{}@2", branch_journal)}) == 1);
            expect(verified(twin).digest == *forked_digest);
            expect(verified(branch).digest == *forked_digest && spent() == std::array{3, 3, 2});
            const auto stem = branch->continues().first;
            const auto without = replayed();
            const auto kept = stem->checkpoint() + branch->checkpoint() + twin->checkpoint();
            expect(without == 5u && kept > 0u) << without << kept;
            expect(stem->checkpoint() + branch->checkpoint() + twin->checkpoint() == 0u);
        }
        {
            workspaces::catalog catalog;
            catalog.keep_in(journals);
            const auto twin = catalog.get(origin, state, twin_name, temp);
            const auto branch = twin->continues().first;
            const auto stem = branch->continues().first;
            expect(text(twin, "other.cpp").contains("return a;") && text(twin, "stem.cpp").contains("return a + 2;"));
            expect(text(branch, "other.cpp").contains("return a - 1;") && text(stem, "other.cpp").contains("return a - 2;"));
            const auto restored = replayed();
            expect(restored == 0u) << restored;
            expect(!edit(twin, "stem.cpp", "return a + 2;", "return a + 3;", "ann").empty() && text(twin, "stem.cpp").contains("return a + 3;"));
            const auto continued = replayed();
            const auto added = twin->checkpoint();
            expect(continued == 0u && added == 1u) << continued << added;
            expect(verified(branch).digest == *forked_digest && spent() == std::array{3, 3, 2});
        }
        const auto total = events->report("worldlines continuing one another");
        expect(total.repeated_runs == 0u && total.repeated_products == 0u && total.repeated_writes == 0u);
        cores::run(context, kernel.shutdown(io));
    };

    std::error_code ignored;
    std::filesystem::remove_all(temp, ignored);
}
