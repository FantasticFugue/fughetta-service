import boost.ut;
import std;
import json;
import pipeline;
import async;
import coroutine;
import native;
import content;
import storage;
import syntax;
import sources;
import evaluation;
import translation;
import host;
import spdlog;

namespace translation_project {

auto numbers(std::string_view spelled) -> std::vector<std::size_t> {
    std::vector<std::size_t> out;
    for (const auto part : std::views::split(spelled, ','))
        if (std::size_t value = 0; std::from_chars(std::to_address(part.begin()), std::to_address(part.end()), value).ec == std::errc{})
            out.push_back(value);
    return out;
}
}

auto main() -> int {
    using namespace boost::ut;
    using namespace translation_project;

    const auto dsn = host::environment_value("FUGHETTA_TEST_POSTGRES_DSN");
    const auto listed = host::environment_value("FUGHETTA_TEST_PROJECT_TASKS");
    const auto tree = host::environment_value("FUGHETTA_TEST_PROJECT_TREE");
    const auto edited = host::environment_value("FUGHETTA_TEST_PROJECT_EDIT");
    const auto pools = host::environment_value("FUGHETTA_TEST_PROJECT_THREADS");
    const auto lines = host::environment_value("FUGHETTA_TEST_PROJECT_WORLDLINES");
    if ((storage::database::dialect() == sql::dialect::postgres && !dsn) || !listed || !tree || !edited || !pools || !lines) {
        spdlog::info("skipped: set the FUGHETTA_TEST_PROJECT_ variables to measure a project");
        return 0;
    }

    "a project's units are checked across worldlines and compiler threads"_test = [&] {
        const std::filesystem::path origin{*tree};
        std::ifstream given{*listed, std::ios::binary};
        const std::string spelled{std::istreambuf_iterator<char>{given}, {}};
        const auto tasks = json::read<std::vector<pipeline::task>>(spelled);
        expect(tasks.has_value() >> fatal);
        std::vector<translation::unit> units;
        for (const auto& task : *tasks)
            units.push_back(translation::cpp::configure(task));
        expect((!units.empty()) >> fatal);
        for (const auto threads : numbers(*pools)) {
            const auto temp = std::filesystem::current_path() / std::format("fughetta-project-{}", std::random_device{}());
            const auto state = temp / "views";
            std::filesystem::create_directories(temp);
            {
                native::context context;
                auto io = context.get_scheduler();
                execution::thread_pool workers{threads};
                const storage::options records{.path = (temp / "records.sqlite").string(), .dsn = dsn.value_or(""), .pool_size = 2};
                const auto events = std::make_shared<engine::repetitions>();
                std::optional<evaluation::evaluator> graph{std::in_place, workers, temp, records, 256u << 20, events};
                const auto most = std::ranges::max(numbers(*lines));
                std::vector<std::shared_ptr<workspaces::workspace>> spaces;
                for (std::size_t i = 0; i < most; ++i)
                    spaces.push_back(std::make_shared<workspaces::workspace>(origin, state / std::to_string(i), temp,
                                                                             storage::options{.path = {}, .dsn = dsn.value_or(""), .pool_size = 2}));
                const auto measured = [&](std::string_view what, std::size_t count) {
                    std::vector<workspaces::world> worlds;
                    for (const auto& space : spaces | std::views::take(count))
                        worlds.emplace_back(space, workers);
                    std::size_t failed = 0, unanswered = 0;
                    std::string first;
                    const auto one = [&](std::size_t i, const translation::unit& of) -> coroutine::task<> {
                        try {
                            const auto out = co_await graph->demand<translation::compile>(io, worlds[i], of);
                            failed += !out->value || out->value->failed;
                            if ((!out->value || out->value->failed) && first.empty() && !out->diagnostics.empty())
                                first =
                                    std::format("{}:{}: {}", out->diagnostics.front().path, out->diagnostics.front().line, out->diagnostics.front().message);
                        } catch (const std::exception& refused) {
                            ++unanswered;
                            if (first.empty())
                                first = refused.what();
                        }
                    };
                    const auto jobs = count * units.size();
                    auto together = coroutine::when_all(std::views::iota(0uz, jobs) | std::views::transform([&](std::size_t index) -> coroutine::task<> {
                                                            return one(index / units.size(), units[index % units.size()]);
                                                        }));
                    cores::run(context, std::move(together));
                    const auto counts = events->report(std::format("worlds={} {}", count, what));
                    if (what == "again" || what == "reopened" || what == "shared")
                        expect(counts.runs == 0 && counts.products == 0 && counts.writes == 0);
                    expect(unanswered == 0 && failed == 0) << first;
                    if (!first.empty())
                        spdlog::info("  first failure: {}", first.substr(0, 300));
                };
                measured("cold", 1);
                measured("again", 1);
                if (most > 1)
                    measured("shared", most);
                std::size_t round = 0;
                for (const auto count : numbers(*lines)) {
                    ++round;
                    for (const auto& [position, space] : std::views::enumerate(spaces | std::views::take(count))) {
                        cores::run(context, graph->perform(io, "edit.write", *edited, [&] {
                            const auto size = space->parsed(space->snapshot(), *edited)->text().size();
                            const auto added = std::format("\nnamespace measured_{}_{}_{} {{}}\n", threads, round, position);
                            const std::array change{syntax::replacement{size, size, added}};
                            space->hold().write(*edited, change);
                        }));
                    }
                    measured("after one edit on each worldline", count);
                    measured("again", count);
                }
                cores::run(context, graph->shutdown(io));
                graph.emplace(workers, temp, records, 256u << 20, events);
                measured("reopened", most);
                expect(events->observed() == 0);
                cores::run(context, graph->shutdown(io));
            }
            std::error_code ignored;
            std::filesystem::remove_all(temp, ignored);
        }
    };
}
