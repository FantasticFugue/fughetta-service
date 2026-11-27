import std;
import boost.ut;
import clice;
import coroutine;
import evaluation;
import json;
import knowledge;
import native;
import records;
import support;
import host;

namespace {
using namespace boost::ut;

const auto cases = [] {
    "module inspection with a relocated database expands public types and resolves conditional overloads"_test = [] {
        const auto clice = host::environment_value("TEST_CLICE");
        const auto compiler = host::environment_value("TEST_CXX");
        expect((clice && compiler) >> fatal) << "CTest supplies clice and the configured Clang driver";
        test::scratch scratch{"clice-module-surface"};
        const auto checkout = scratch.dir / "checkout";
        const auto tree = checkout / "slot";
        const std::map<std::string, std::string, std::less<>> sources{
            {"src/measure.cppm", R"cpp(export module measure;

export class Reading {
public:
    explicit Reading(int amount) : count(amount) {}
    int count;
private:
    int calibration = 0;
};
export struct Report { long total; };
export using Input = Reading;
export Report summarize(Input value) { return Report{value.count}; }
export Reading choose(int value) { return Reading{value}; }
export Report choose(long value) { return Report{value}; }
)cpp"},
            {"include/choose.hpp", R"cpp(#if defined(WIDE)
#if defined(USE_LONG)
using Argument = long;
#else
using Argument = short;
#endif
#else
using Argument = int;
#endif
)cpp"},
            {"src/narrow.cpp", "import measure;\n#include \"choose.hpp\"\nauto narrow() { return choose(Argument{4}); }\n"},
            {"src/wide.cpp", "import measure;\n#include \"choose.hpp\"\nauto wide() { return choose(Argument{4}); }\n"},
        };
        json::array commands;
        language::installation input{.snapshot = "fixture"};
        for (const auto& [path, source] : sources) {
            test::spit(tree / path, source);
            input.documents.push_back({.path = path, .language = "cpp", .text = source});
            input.source_files.emplace(path, path);
            if (path.ends_with(".hpp"))
                continue;
            json::array args{*compiler, "--driver-mode=g++", "-std=c++23", "-I" + (checkout / "include").generic_string(), "-c"};
            if (path == "src/wide.cpp") {
                args.push_back("-DWIDE");
                args.push_back("-DUSE_LONG");
            }
            args.push_back((checkout / path).generic_string());
            commands.push_back(json::object{{"directory", (checkout / "src").generic_string()},
                                            {"file", std::filesystem::path{path}.filename().generic_string()},
                                            {"arguments", std::move(args)}});
        }
        test::spit(tree / "compile_commands.json", json::write(commands));
        using provider = language::server<"clice">;
        auto program = provider::launch(
            {.executable = *clice, .existing_database = language::clice_database{.path = "compile_commands.json", .checkout_root = checkout.generic_string()}},
            {});
        provider::configure(program, 1, scratch.dir);
        native::context runtime;
        auto analyze = [&]() -> coroutine::task<std::vector<semantic::shard>> {
            provider::adapter adapter{runtime.get_scheduler(),
                                      {.argv = program.argv, .cwd = tree},
                                      {.slot = "slot", .project = "app", .provider = "clice", .options = "options", .stage = "cpp"}};
            adapter.cache(scratch.dir);
            const auto opened = co_await adapter.open(program.initialization);
            const auto ready = co_await adapter.update(opened.epoch, std::move(input));
            semantic::extent demand{.files = {"src/measure.cppm", "src/narrow.cpp", "src/wide.cpp"}};
            std::vector<semantic::shard> shards;
            for (const auto& unit : co_await adapter.units(ready.epoch, demand)) {
                auto evaluated = co_await adapter.evaluate({.execution = {"request", "computation", "cpp"},
                                                            .slot_id = ready.slot,
                                                            .unit = unit,
                                                            .epoch = ready.epoch,
                                                            .inputs = ready.inputs,
                                                            .demand = demand});
                for (auto& shard : evaluated.shards) {
                    shard.unit.conventions = provider::conventions();
                    shards.push_back(std::move(shard));
                }
            }
            co_await adapter.close();
            co_return shards;
        };
        auto shards = cores::run(runtime, analyze());
        expect((shards && shards->size() == 3u) >> fatal);
        for (const auto& shard : *shards)
            expect(std::ranges::none_of(shard.diagnostics, [](const auto& row) { return row.severity == "error" || row.severity == "fatal"; }))
                << json::write(shard.diagnostics);
        semantic::store storage{scratch.dir / "views"};
        const auto view = storage.load(storage.publish_records({.snapshots = {{"app", "main", "v1", "fixture"}}}, std::move(*shards), {}));
        auto parameter_type = [](const semantic::result& inspected) -> const semantic::records::type& {
            expect((inspected.items.size() == 1u && inspected.items.front().type_id) >> fatal) << json::write(inspected.items);
            const auto signature = std::ranges::find(inspected.types, *inspected.items.front().type_id, &semantic::records::type::id);
            expect((signature != inspected.types.end() && signature->kind == "function" && signature->parameter_groups.size() == 1u &&
                    signature->parameter_groups.front().parameters.size() == 1u) >>
                   fatal)
                << json::write(inspected.types);
            const auto argument = std::ranges::find(inspected.types, signature->parameter_groups.front().parameters.front().type, &semantic::records::type::id);
            expect((argument != inspected.types.end()) >> fatal) << json::write(inspected.types);
            return *argument;
        };
        const auto surface = view->query(
            {.action = std::string{"inspect"}, .selector = semantic::selection{.name = semantic::named{.text = "summarize", .path = "src/measure.cppm"}}});
        const auto member = [&](std::string_view name, std::string_view kind) {
            return std::ranges::any_of(surface.symbols, [&](const auto& symbol) { return symbol.name == name && symbol.kind == kind; });
        };
        expect(parameter_type(surface).name == "Reading");
        expect(member("Reading", "constructor") && member("count", "field") && member("total", "field") && !member("calibration", "field"));
        const auto context = surface.items.front().context;
        const auto alias = view->query(
            {.action = std::string{"inspect"}, .selector = semantic::selection{.name = semantic::named{"Input"}}, .scope = {.contexts = {context}}});
        const auto input_type = std::ranges::find(alias.types, "Input", &semantic::records::type::name);
        expect((input_type != alias.types.end() && input_type->kind == "alias" && input_type->arguments.size() == 1u) >> fatal) << json::write(alias.types);
        const auto underlying = std::ranges::find(alias.types, input_type->arguments.front(), &semantic::records::type::id);
        expect(underlying != alias.types.end() && underlying->name == "Reading");
        expect(std::ranges::contains(surface.producers, "choose", &semantic::records::symbol::name));

        auto called_overload = [&](std::string name, const std::string& argument) {
            const auto inspected = view->query({.action = std::string{"inspect"}, .selector = semantic::selection{.name = semantic::named{name}}});
            expect((inspected.items.size() == 1u) >> fatal);
            const auto& caller = inspected.items.front();
            const auto found = view->query({.action = std::string{"relations"},
                                            .selector = semantic::selection{.entity = semantic::entity{caller.symbol_id, caller.context}},
                                            .relations = {"calls"}});
            expect((found.relations.size() == 1u) >> fatal) << json::write(found.relations);
            const auto& edge = found.relations.front();
            const auto target = view->query({.action = std::string{"inspect"}, .selector = semantic::selection{.entity = semantic::entity{edge.to, context}}});
            expect(parameter_type(target).name == argument);
            expect(edge.from == caller.symbol_id && edge.resolution == "resolved" && target.items.front().name == "choose");
            return edge.to;
        };
        const auto narrow = called_overload("narrow", "int");
        const auto wide = called_overload("wide", "long");
        expect(narrow != wide);
    };
};
} // namespace

auto main(int argc, const char** argv) -> int {
    boost::ut::suite<"clice">{cases};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
