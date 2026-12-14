import boost.ut;
import std;
import json;
import async;
import coroutine;
import native;
import content;
import host;
import storage;
import syntax;
import sources;
import translation;
import analysis;
import languages;
import rustc;
import evaluation;
import rust;
import lean;
import pipeline;
import toolchain;
import spdlog;

auto main() -> int {
    using namespace boost::ut;

    const auto dsn = host::environment_value("FUGHETTA_TEST_POSTGRES_DSN");
    const std::string driver{toolchain::driver};
    if ((storage::database::dialect() == sql::dialect::postgres && !dsn) || driver.empty()) {
        spdlog::info("skipped: configure the database and compiler driver");
        return 0;
    }
    const auto temp = std::filesystem::current_path() / std::format("fughetta-translation-{}", std::random_device{}());
    std::filesystem::create_directories(temp);

    "a translation unit is checked by Clang and reused by what the compile actually read"_test = [&] {
        const auto origin = temp / "origin", state = temp / "views";
        std::filesystem::create_directories(origin / "include");
        if constexpr (lean::available) {
            std::ofstream{origin / "Public.lean"} << "module\npublic def publicNumber : Nat := 7\ntheorem secret : (1 : Nat) = 1 := by rfl\n";
            std::ofstream{origin / "Reader.lean"} << "module\nimport Public\nexample : Nat := publicNumber\n";
            std::ofstream{origin / "MathLib.lean"} << "def twice (n : Nat) : Nat := n + n\n";
            std::ofstream main{origin / "Main.lean"};
            main << "import MathLib\n";
            for (int i = 0; i < 300; ++i)
                main << std::format("theorem step{} : {} + 1 = {} := by decide\n", i, i, i + 1);
            main << "theorem exampleTwice : twice 3 = 6 := by rfl\ntheorem fromStep : 150 + 1 = 151 := step150\n"
                    "def main : IO UInt32 := pure (twice 21).toUInt32\n";
        }
        std::ofstream{origin / "main.cpp"}
            << "#include <string>\n#include \"util.h\"\nint main() { return twice(2) + static_cast<int>(std::string{\"a\"}.size()); }\n";
        std::ofstream{origin / "include/util.h"} << "int twice(int a);\n";
        std::ofstream{origin / "include/method.h"} << "namespace values { struct Counter { static int get() { return 41; } }; }\n";
        std::ofstream{origin / "method.cpp"} << "#include \"method.h\"\nint main() { return values::Counter::get() + 1; }\n";
        std::ofstream{origin / "queries.cpp"} << "namespace api {\n"
                                                 "template<class T> T plus_one(T value) { return value + 1; }\n"
                                                 "template<class T> requires (sizeof(T) > sizeof(int)) T larger(T value) { return value; }\n"
                                                 "}\n"
                                                 "extern \"C\" int changing() { return 11; }\n"
                                                 "extern \"C\" int stable() { return 31; }\n"
                                                 "int main() { return changing() + stable(); }\n";
        if constexpr (rustc::available) {
            std::ofstream{origin / "lib.rs"} << "mod numbers; #[no_mangle] pub extern \"C\" fn answer() -> i32 { numbers::value() }\n";
            std::ofstream{origin / "numbers.rs"} << "pub fn value() -> i32 { 123 }\n"
                                                    "pub fn generic<T: std::ops::Add<Output = T>>(value: T, step: T) -> T { value + step }\n";
            std::ofstream{origin / "other.rs"} << "fn unused() {}\n";
        }
        if constexpr (rustc::available) {
            std::ofstream{origin / "app.rs"} << "#[no_mangle] pub extern \"C\" fn answer() -> i32 { number::value() }\n";
            std::ofstream{origin / "number.rs"} << "#[cfg(feature = \"twelve\")] pub fn value() -> i32 { 12 }\n";
        }
        std::ofstream{origin / "include/dag.h"} << "int scale(int x);\nint unused(int x);\n";
        std::ofstream{origin / "dag.cpp"} << "#include \"dag.h\"\nint aux(); int main() { return scale(VALUE) + aux(); }\n";
        std::ofstream{origin / "aux.cpp"} << "int scale(int x) { return x + 1; }\nint aux() { return 2; }\n";
        std::ofstream{origin / "other.cpp"} << "int spare() { return 0; }\n";
        std::ofstream{origin / "statistics.cppm"} << "export module statistics;\n";
        std::ofstream{origin / "math.cppm"} << "export module math;\nexport int square(int x) { return x*x; }\n";
        std::ofstream{origin / "client.cpp"} << "import math;\nint main() { asm(\"nop\"); return square(3) - 9; }\n";
        std::filesystem::create_directories(temp / "outside");
        std::ofstream{temp / "outside/ext.h"} << "int ext();\n";
        std::ofstream{origin / "ext.cpp"} << "#include \"ext.h\"\nint use() { return ext(); }\n";
        for (const auto name : {"a", "b", "c", "d", "e", "f"})
            std::ofstream{origin / std::format("{}.cpp", name)}
                << std::format("#include <vector>\n#include \"util.h\"\nint {}() {{ return twice(1); }}\n", name);
        native::context context;
        auto io = context.get_scheduler();
        execution::thread_pool workers{2};
        const auto events = std::make_shared<engine::repetitions>();
        evaluation::evaluator graph{workers, temp, storage::options{.path = (temp / "records.sqlite").string(), .dsn = dsn.value_or(""), .pool_size = 2},
                                    64u << 20, events};
        const auto executions = [&](std::string_view action) { return graph.statistics().at(std::string{action}).executions; };
        const auto line = [&](std::string_view name) {
            return std::make_shared<workspaces::workspace>(origin, state / name, temp, storage::options{.path = {}, .dsn = dsn.value_or(""), .pool_size = 2});
        };
        const auto one = line("one"), two = line("two");
        const auto edit = [&](const std::shared_ptr<workspaces::workspace>& space, const std::string& path, std::string_view from, std::string_view to) {
            cores::run(context, graph.perform(io, "edit.replace", path, [&] {
                const auto text = std::string{space->parsed(space->snapshot(), path)->text()};
                const auto at = text.find(from);
                const syntax::replacement change{at, at + from.size(), to};
                space->hold().write(path, std::span{&change, 1});
            }));
        };
        const translation::unit unit{"main.cpp", {driver, "-std=c++23", "-Iinclude"}};
        const auto checked = [&](const std::shared_ptr<workspaces::workspace>& space, const translation::unit& target) {
            auto out = cores::run(context, graph.demand<translation::compile>(io, workspaces::world{space, workers}, target)).value();
            return out;
        };
        const auto sound = [](const auto& out) { return out->value && !out->value->failed; };
        const auto shown = [&](std::string_view what, const auto& out) {
            spdlog::info("{}: runs {}, inputs {}", what, executions(translation::compile::name), (out.dependencies ? out.dependencies->facts.size() : 0));
            for (const auto& found : out->diagnostics)
                spdlog::info("  {}:{}:{}: {}: {}", found.path, found.line, found.column, json::enum_spelling(found.severity), found.message);
        };

        const auto first = checked(one, unit);
        shown("first check", first);
        expect(sound(first) && first->diagnostics.empty() && executions(translation::compile::name) == 1);
        expect(first.dependencies && executions(translation::preamble::name) == 1);

        if (first->value) {
            const auto& symbols = first->value->symbols();
            const auto ref = std::ranges::find_if(symbols, [](const auto& s) { return s.name == "twice" && s.role == "reference"; });
            expect(ref != symbols.end() &&
                   std::ranges::any_of(symbols, [&](const auto& s) { return s.identity == ref->identity && s.path == "include/util.h"; }));
        }
        const auto again = checked(one, unit);
        shown("same worldline again", again);
        expect(again.digest == first.digest && executions(translation::compile::name) == 1);

        const auto other = checked(two, unit);
        shown("second worldline, same content", other);
        expect(other.digest == first.digest && executions(translation::compile::name) == 1);
        expect(one->parsed(one->snapshot(), "main.cpp") == two->parsed(two->snapshot(), "main.cpp"));

        edit(one, "other.cpp", "return 0;", "return 1;");
        const auto unrelated = checked(one, unit);
        shown("after an unrelated write", unrelated);
        expect(unrelated.digest == first.digest && executions(translation::compile::name) == 1);

        edit(one, "main.cpp", "twice(2)", "twice(\"two\")");
        const auto wrong = checked(one, unit);
        shown("after breaking the unit", wrong);
        const bool reported = !sound(wrong) && !wrong->diagnostics.empty() && wrong->diagnostics.front().line == 3 &&
                              wrong->diagnostics.front().severity == semantics::level::error;
        expect(reported && executions(translation::compile::name) == 2 && executions(translation::preamble::name) == 1);

        const auto untouched = checked(two, unit);
        shown("the other worldline is untouched", untouched);
        expect(untouched.digest == first.digest && executions(translation::compile::name) == 2);

        edit(two, "include/util.h", "int twice(int a);", "int twice(int a);\nint thrice(int a);");
        const auto widened = checked(two, unit);
        shown("after changing an included header", widened);
        expect(sound(widened) && executions(translation::compile::name) == 3 && executions(translation::preamble::name) == 2);

        const std::string shadow = "int twice(const char* a);\n";
        cores::run(context, graph.perform(io, "edit.write", "util.h", [&] { two->hold().write("util.h", shadow, 0, 0, shadow.size()); }));
        const auto shadowed = checked(two, unit);
        shown("after a header appears earlier on the search path", shadowed);
        expect(executions(translation::compile::name) == 4);

        const auto back = checked(one, unit);
        shown("back on the first worldline", back);
        expect(back.digest == wrong.digest && executions(translation::compile::name) == 4);

        const std::string commented_src = "\n// heading\n/* block\n   comment */\n#include \"util.h\"\nint use_cc() { return twice(3); }\n";
        cores::run(context,
                   graph.perform(io, "edit.write", "commented.cc", [&] { one->hold().write("commented.cc", commented_src, 0, 0, commented_src.size()); }));
        const auto preambles_before_cc = executions(translation::preamble::name);
        const translation::unit cc_unit{"commented.cc", unit.command};
        const auto cc_first = checked(one, cc_unit);
        expect(sound(cc_first) && executions(translation::preamble::name) == preambles_before_cc + 1);
        edit(one, "commented.cc", "// heading", "// updated heading\n");
        const auto cc_recommented = checked(one, cc_unit);
        expect(sound(cc_recommented) && executions(translation::preamble::name) == preambles_before_cc + 1);

        const translation::unit outside{"ext.cpp", {driver, "-std=c++23", std::format("-I{}", (temp / "outside").string())}};
        const auto reaches = [&] { return cores::run(context, graph.demand<translation::compile>(io, workspaces::world{one, workers}, outside)).value(); };
        const auto reached = reaches();
        expect(sound(reached));
        std::ofstream{temp / "outside/ext.h"} << "int ext(int wanted);\n";
        const auto outside_runs = executions(translation::compile::name);
        const auto moved = reaches();
        shown("after a header outside the tree changed", moved);
        expect(!sound(moved) && executions(translation::compile::name) - outside_runs == 1);

        std::vector<translation::unit> many;
        for (const auto name : {"a", "b", "c", "d", "e", "f"})
            many.push_back({std::format("{}.cpp", name), unit.command});
        const auto runs = executions(translation::compile::name);
        const std::array worlds{workspaces::world{one, workers}, workspaces::world{two, workers}};
        std::array<std::vector<engine::evaluated<translation::compile>>, 2> halves;
        const auto half = [&](std::size_t i) -> coroutine::task<> {
            halves[i] = co_await graph.demand_all<translation::compile>(io, worlds[i], std::span{many}.subspan(i * 3, 3));
        };
        const auto both = [&]() -> coroutine::task<> {
            co_await coroutine::with_scope([&](coroutine::scope& children) -> coroutine::task<> {
                children.spawn(half(0));
                children.spawn(half(1));
                co_await children.join();
            });
        };
        cores::run(context, both());
        spdlog::info("six units demanded together on two worldlines: runs {}", executions(translation::compile::name) - runs);
        std::size_t host_reads{};
        for (const auto& half : halves)
            for (const auto& answer : half)
                for (const auto& edge : answer.dependencies->facts) {
                    host_reads += static_cast<bool>(edge.fact.node.as<engine::input::host>());
                    if (edge.inputs)
                        for (const auto& input : edge.inputs->facts)
                            host_reads += static_cast<bool>(input.fact.node.as<engine::input::host>());
                }
        const auto paths = worlds[0].host_paths() + worlds[1].host_paths();
        spdlog::info("Host reads across six units {}, distinct paths per snapshot combined {}", host_reads, paths);
        expect(paths && host_reads > paths);
        expect(std::ranges::all_of(halves[0], sound));
        expect(std::ranges::none_of(halves[1], sound) && std::ranges::none_of(halves[1], [](const auto& out) { return out->diagnostics.empty(); }));
        expect(executions(translation::compile::name) - runs == 6);
        const std::array variants{translation::unit{"other.cpp", {driver, "-std=c++23", "-Dspare=ok"}},
                                  translation::unit{"other.cpp", {driver, "-std=c++23", "-Dspare=42"}},
                                  translation::unit{"other.cpp", {driver, "-std=c++23", "-Dspare=also_ok"}}};
        const auto answers = cores::run(context, graph.demand_all<translation::compile>(io, worlds[0], variants)).value();
        expect(sound(answers[0]) && !sound(answers[1]) && !answers[1]->diagnostics.empty() && sound(answers[2]));
        const auto emitted = cores::run(context, graph.demand<translation::compile>(io, worlds[1], translation::unit{"other.cpp", unit.command, true})).value();
        expect(sound(emitted) >> fatal);
        const auto coded = std::ranges::find_if(emitted->value->members, [](const auto& member) { return !member.slices.empty(); });
        expect((coded != emitted->value->members.end()) >> fatal);
        const pipeline::backend_key lowered{std::string{codegen::llvm_domain::spec}, coded->slices.front()};
        const auto generated = cores::run(context, graph.demand<codegen::backend>(io, worlds[1], lowered)).value();
        expect(generated->value && generated->value->products.entries.contains("object"));
        const auto query = [&]<class action>(const auto& space, typename action::subject_type request) {
            return cores::run(context, graph.demand<action>(io, workspaces::world{space, workers}, std::move(request))).value();
        };
        const auto verify = [&]<class domain>(const auto& space, pipeline::entry from) {
            return cores::run(context, graph.demand<pipeline::assembly<domain>>(io, workspaces::world{space, workers}, std::move(from))).value();
        };
        const auto message = [](const auto& out) -> std::string {
            if (out->diagnostics.empty())
                return {};
            if constexpr (requires { out->diagnostics.front().diagnostic; })
                return out->diagnostics.front().diagnostic.message;
            else
                return out->diagnostics.front().message;
        };
        const translation::qualified_name template_name{.path = "queries.cpp", .name = "::api::plus_one"};
        const auto candidates = query.template operator()<translation::name_lookup>(one, template_name);
        expect(candidates->value && candidates->value->size() == 1 && candidates->value->front().role == "template");
        const auto absent = query.template operator()<translation::name_lookup>(one, {.path = "queries.cpp", .name = "::api::absent"});
        expect(absent->value && absent->value->empty());
        const translation::template_id wanted{.declaration = template_name, .arguments = "int"};
        const auto instance = query.template operator()<translation::instantiate>(one, wanted);
        expect(instance->value && instance->value->size() == 1 && instance->value->front().role == "instantiation" &&
               instance->value->front().type == "int (int)")
            << (instance->diagnostics.empty() ? "" : instance->diagnostics.front().message);
        const auto instantiations = executions("clang.instantiate");
        const auto shared_instance = query.template operator()<translation::instantiate>(two, wanted);
        expect(shared_instance.digest == instance.digest && executions("clang.instantiate") == instantiations);
        const auto rejected =
            query.template operator()<translation::instantiate>(one, {.declaration = {.path = "queries.cpp", .name = "::api::larger"}, .arguments = "int"});
        expect(!rejected->value && !rejected->diagnostics.empty());
        const auto run_executable = [&](const content::hash& artifact, const std::string& file) {
            const auto executable = temp / file;
            std::filesystem::copy_file(graph.store().local_files().path(artifact), executable);
            std::filesystem::permissions(executable, std::filesystem::perms::owner_exec, std::filesystem::perm_options::add);
            auto child = io::spawn_process(io, io::command{.argv = {executable.string()}, .cwd = temp});
            return cores::run(context, io::async_wait(child)).value();
        };
        if constexpr (lean::available) {
            const auto consumer = query.template operator()<lean::compile>(one, {"Reader.lean", false});
            expect(sound(consumer)) << message(consumer);
            const auto runs = executions(lean::compile::name);
            edit(two, "Public.lean", "by rfl", "by decide");
            const auto shared = query.template operator()<lean::compile>(two, {"Reader.lean", false});
            spdlog::info("Lean executions for private proof edit {}", executions(lean::compile::name) - runs);
            expect(shared.digest == consumer.digest && executions(lean::compile::name) == runs + 1);
            const pipeline::entry target{.path = "Main.lean", .id = {}, .mode = pipeline::build_mode::executable, .scope = {}, .sources = {"Main.lean"}};
            const auto check_main = [&](const auto& space) {
                auto answer = query.template operator()<lean::compile>(space, {"Main.lean", true});
                return answer;
            };
            expect(sound(check_main(one)) >> fatal);
            const auto first = verify.template operator()<lean::domain>(one, target);
            expect(first->value.has_value() >> fatal) << message(first);
            const auto calls = executions(lean::lower::name), headers = executions(lean::imports::name);
            edit(two, "Main.lean", "twice 21", "twice 22");
            expect(sound(check_main(two)) >> fatal);
            const auto changed = verify.template operator()<lean::domain>(two, target);
            expect(changed->value.has_value() >> fatal) << message(changed);
            expect(run_executable(first->value->executable, "lean-first") == 42 && run_executable(changed->value->executable, "lean-changed") == 44 &&
                   executions(lean::lower::name) == calls + 1 && executions(lean::imports::name) == headers);
            const auto reused = [&] { return graph.statistics().at(std::string{lean::compile::name}).reused_declarations; };
            const auto before_proof = reused();
            const auto proof = query.template operator()<lean::compile>(two, {"Main.lean", true});
            using lookup = analysis::domains::lookup_type;
            const auto selected = query.template operator()<lookup>(two, {.path = "Main.lean", .name = "step150", .emit = true});
            const std::vector<semantics::occurrence> occurrences = *selected->value;
            expect(occurrences.size() == 1 && occurrences.front().line == 152);
            const auto references = executions("semantic.references");
            const auto by_line = query.template operator()<lookup>(two, {.path = "Main.lean", .range = {152, 152}, .emit = true});
            expect(by_line.digest == selected.digest && executions("semantic.references") == references);
            const auto& declarations = proof->value->declarations;
            events->report("through Lean tail edit");
            edit(two, "Main.lean", "150 + 1 = 151 := by decide", "150 + 1 = 151 := by rfl");
            expect(sound(check_main(two)) && reused() == before_proof + 151);
            spdlog::info("Lean middle proof edit, {} declarations reused after the edit", reused() - before_proof);
            events->report("Lean middle proof edit");
            const auto edited = query.template operator()<lean::compile>(two, {"Main.lean", true});
            const engine::projection contract = engine::part::contract{"step150"}, body = engine::part::body{"step150"};
            expect(workspaces::slices::project(declarations, contract) == workspaces::slices::project(edited->value->declarations, contract) &&
                   workspaces::slices::project(declarations, body) != workspaces::slices::project(edited->value->declarations, body));
            edit(two, "Main.lean", "150 + 1 = 151 := by rfl", "150 + 2 = 152 := by rfl");
            const auto broken_contract = check_main(two);
            expect(!sound(broken_contract) && !broken_contract->diagnostics.empty() && broken_contract->diagnostics.front().line == 303 &&
                   reused() == before_proof + 151);
            edit(two, "Main.lean", "150 + 2 = 152 := by rfl", "150 + 1 = 151 := by rfl");
            edit(two, "MathLib.lean", "n + n", "n + n + 1");
            const auto invalid = check_main(two);
            expect(!sound(invalid) && !invalid->diagnostics.empty() && invalid->diagnostics.front().line == 302);
            edit(two, "Main.lean", "twice 3 = 6", "twice 3 = 7");
            const auto repaired = check_main(two);
            expect(sound(repaired) && repaired->diagnostics.empty());
            std::string tactics_src;
            for (int i = 0; i < 10; ++i)
                tactics_src += std::format("theorem tac{} (n : Nat) : n + {} = {} + n := by omega\n", i, i, i);
            cores::run(context,
                       graph.perform(io, "edit.write", "Tactics.lean", [&] { two->hold().write("Tactics.lean", tactics_src, 0, 0, tactics_src.size()); }));
            const auto tac_first = query.template operator()<lean::compile>(two, {"Tactics.lean", false});
            expect(sound(tac_first) >> fatal) << message(tac_first);
            const auto before_tactics = reused();
            edit(two, "Tactics.lean", "theorem tac0 (n : Nat) : n + 0 = 0 + n := by omega", "theorem tac0 (n : Nat) : n + 0 = 0 + n := by simp");
            const auto tac_second = query.template operator()<lean::compile>(two, {"Tactics.lean", false});
            expect(sound(tac_second) && reused() == before_tactics + 9);
            spdlog::info("Lean general tactic replay: {} / 9 subsequent omega theorems reused", reused() - before_tactics);
            edit(two, "Main.lean", "import MathLib", "import Missing");
            const auto failed = verify.template operator()<lean::domain>(two, target);
            expect(!failed->value && !failed->diagnostics.empty() && executions(lean::imports::name) == headers + 1);
        }
        events->report("before header method");
        const auto method = query.template operator()<translation::compile>(one, {.path = "method.cpp", .emit = true});
        expect(sound(method) >> fatal) << message(method);
        expect(std::ranges::any_of(method->value->defined, [](const auto& definition) {
            const auto& home = definition.second.at;
            return home.module == "include/method.h" && home.unit == "method.cpp" && home.name.contains('/') && home.name.contains("get");
        }));
        const auto method_image = verify.template operator()<translation::cpp>(one, {.path = "method.cpp", .id = {}, .mode = pipeline::build_mode::executable});
        expect(method_image->value.has_value() >> fatal) << message(method_image);
        expect(run_executable(method_image->value->executable, "method") == 42);
        const pipeline::entry queries{.path = "queries.cpp", .id = {}, .mode = pipeline::build_mode::executable, .scope = {}, .sources = {"queries.cpp"}};
        const auto partitioned = [&](const auto& space) {
            const auto compiled = query.template operator()<translation::compile>(space, {.path = "queries.cpp", .emit = true});
            expect(sound(compiled) >> fatal) << message(compiled);
            return compiled;
        };
        const auto fragment = [](const auto& compiled, const std::string& linkage) -> std::vector<content::hash> {
            const auto& value = *compiled->value;
            const auto owner = value.defined.find(linkage);
            if (owner == value.defined.end() || owner->second.shared)
                return {};
            const auto at = std::ranges::find(value.members, owner->second.at, &codegen::member::at);
            return at != value.members.end() ? at->slices : std::vector<content::hash>{};
        };
        const bool function_partition = host::os == "linux" && host::arch == "x86_64";
        events->report("header method");
        const auto image = verify.template operator()<translation::cpp>(one, queries);
        expect(image->value.has_value() >> fatal) << message(image);
        const auto generated_objects = executions("llvm.object");
        events->report("function partition");
        const auto shared_image = verify.template operator()<translation::cpp>(two, queries);
        expect(shared_image.digest == image.digest && executions("llvm.object") == generated_objects);
        const auto shared_program = events->report("same program in another world");
        expect(shared_program.runs == 0 && shared_program.products == 0 && shared_program.writes == 0);
        const auto initial_partition = function_partition ? std::optional{partitioned(one)} : std::nullopt;
        edit(one, "queries.cpp", "return 11;", "return 12;");
        const auto changed_image = verify.template operator()<translation::cpp>(one, queries);
        expect(changed_image->value.has_value() >> fatal) << message(changed_image);
        expect(executions("llvm.object") == generated_objects + 1);
        if (initial_partition) {
            const auto changed_partition = partitioned(one);
            for (const std::string linkage : {"main", "stable", "changing"}) {
                const auto before = fragment(*initial_partition, linkage);
                const auto after = fragment(changed_partition, linkage);
                expect(!before.empty() && !after.empty() && ((before == after) == (linkage != "changing"))) << linkage;
            }
        }
        events->report("one function body changed");
        expect(run_executable(image->value->executable, "queries") == 42 && run_executable(changed_image->value->executable, "changed-queries") == 43);
        const auto client = checked(one, {.path = "client.cpp"});
        shown("importing math", client);
        expect(sound(client) && client->value->interfaces.contains("math"));
        const auto linked = verify.template operator()<translation::cpp>(
            one, {.path = "client.cpp", .id = {}, .mode = pipeline::build_mode::executable, .scope = {}, .sources = {"client.cpp"}});
        expect(linked->value.has_value()) << message(linked);
        if (linked->value)
            expect(run_executable(linked->value->executable, "client") == 0);
        const auto module_counts = [&] {
            const auto totals = graph.statistics();
            return std::pair{totals.at("cpp.module_declaration").executions, totals.at("cpp.modules").executions};
        };
        const auto [providers, modules] = module_counts();
        edit(one, "math.cppm", "x*x", "x+x");
        const auto changed = checked(one, {.path = "client.cpp"});
        shown("after editing the module implementation", changed);
        expect(sound(client) && sound(changed) && client->value->interfaces == changed->value->interfaces);
        const auto [body_providers, body_indexes] = module_counts();
        expect(sound(changed) && body_providers == providers && body_indexes == modules);
        edit(one, "math.cppm", "module math;", "module algebra;");
        const auto missing = checked(one, {.path = "client.cpp"});
        const auto [renamed_providers, renamed_indexes] = module_counts();
        expect(!sound(missing) && !missing->diagnostics.empty() && renamed_providers == providers + 1 && renamed_indexes == modules + 1);
        spdlog::info("module providers {} -> {} -> {}, indexes {} -> {} -> {}", providers, body_providers, renamed_providers, modules, body_indexes,
                     renamed_indexes);
        edit(one, "math.cppm", "module algebra;", "module math;");
        edit(one, "math.cppm", "int square(int x)", "int renamed(int x)");
        const auto invalid = checked(one, {.path = "client.cpp"});
        expect(!sound(invalid) && !invalid->diagnostics.empty());
        events->report("C++ module imports");
        if constexpr (rustc::available) {
            const auto crate = [&](const auto& space) {
                return cores::run(context, graph.demand<rustc::frontend>(io, workspaces::world{space, workers}, {.path = "lib.rs"})).value();
            };
            const auto initial = crate(one);
            edit(two, "other.rs", "unused", "ignored");
            const auto reused = crate(two);
            const auto shared = executions(rustc::frontend::name);
            edit(two, "numbers.rs", "123", "false");
            const auto failed = crate(two);
            const auto unchanged = crate(one);
            spdlog::info("rust across worldlines: {} runs after unrelated edit, {} after dependency change and original demand", shared,
                         executions(rustc::frontend::name));
            expect(initial->value && initial.digest == reused.digest && shared == 1 && !failed->value && !failed->diagnostics.empty() &&
                   unchanged.digest == initial.digest && executions(rustc::frontend::name) == 2);
            const workspaces::world author{one, workers, {}, "author"};
            const auto ask = [&](const workspaces::world& world, rustc::symbol_query::subject_type subject) {
                return cores::run(context, graph.demand<rustc::symbol_query>(io, world, std::move(subject))).value();
            };
            const auto launches = [&] {
                const auto counts = graph.statistics();
                return counts.at(std::string{rustc::symbol_query::name}).native.calls + counts.at(std::string{rustc::bounds::name}).native.calls;
            };
            const auto found = ask(author, {.path = "lib.rs", .name = "::numbers::value"});
            expect(found->value && found->value->size() == 1 && found->value->front().path == "numbers.rs" && found->value->front().role == "definition");
            const auto generic = ask(author, {"lib.rs", "::numbers::generic::<i32>", true});
            expect(generic->value && generic->value->size() == 1 && generic->value->front().role == "instantiation" &&
                   generic->value->front().type.contains("i32"))
                << (generic->diagnostics.empty() ? "" : generic->diagnostics.front().message);
            const auto instantiations = executions(rustc::symbol_query::name);
            edit(two, "numbers.rs", "false", "123");
            const workspaces::world reader{two, workers, {}, "reader"};
            const auto shared_generic = ask(reader, {"lib.rs", "::numbers::generic::<i32>", true});
            expect(shared_generic.digest == generic.digest && executions(rustc::symbol_query::name) == instantiations);
            graph.forget(author.observer());
            const auto another = ask(reader, {"lib.rs", "::numbers::generic::<u32>", true});
            expect(another->value && another->value->size() == 1 && another->value->front().type.contains("u32"));
            const auto shared_launches = launches();
            edit(two, "numbers.rs", "123", "124");
            const workspaces::world changed_crate{two, workers, {}, "reader"};
            const auto changed_value = ask(changed_crate, {"lib.rs", "::numbers::value"});
            const auto original_instance = ask(reader, {"lib.rs", "::numbers::generic::<i64>", true});
            const auto variants = launches();
            expect(changed_value->value && original_instance->value && original_instance->value->size() == 1 &&
                   original_instance->value->front().type.contains("i64"));
            edit(two, "numbers.rs", "124", "123");
            graph.forget(reader.observer());
            const workspaces::world next{one, workers, {}, "next"};
            const auto rejected = ask(next, {"lib.rs", "::numbers::generic::<bool>", true});
            expect(!rejected->value && !rejected->diagnostics.empty());
            spdlog::info("Rust launches with a shared reader {}, after switching between two inputs {}, after last reader retired {}", shared_launches,
                         variants, launches());
            expect(shared_launches == 1 && variants == 1 && launches() == 2);
            graph.forget(next.observer());
            const auto native = query.template operator()<rustc::frontend>(one, {.path = "lib.rs", .emit = true});
            expect((native->value && !native->value->bitcode.empty()) >> fatal) << (native->diagnostics.empty() ? "" : native->diagnostics.front().message);
            const auto object =
                verify.template operator()<rust::domain>(one, {.path = "lib.rs", .id = {}, .mode = pipeline::build_mode::object, .scope = "lib.rs"});
            expect(object->value && !object->value->object.empty()) << message(object);
            const auto emitted = [&] { return graph.statistics().at(std::string{rustc::frontend::name}).native.calls; };
            const auto before = emitted();
            edit(two, "numbers.rs", "123", "125");
            const auto revised = query.template operator()<rustc::frontend>(two, {.path = "lib.rs", .emit = true});
            expect(revised->value && revised->value->bitcode != native->value->bitcode && emitted() == before)
                << (revised->diagnostics.empty() ? "Rust incremental emission" : revised->diagnostics.front().message);
            edit(two, "numbers.rs", "125", "missing_value");
            const auto broken_emit = query.template operator()<rustc::frontend>(two, {.path = "lib.rs", .emit = true});
            expect(!broken_emit->value && !broken_emit->diagnostics.empty() && emitted() == before);
            edit(two, "numbers.rs", "missing_value", "126");
            const auto recovered = query.template operator()<rustc::frontend>(two, {.path = "lib.rs", .emit = true});
            expect(recovered->value && !recovered->value->bitcode.empty() && emitted() == before);
            spdlog::info("Rust worker launches across error+recovery: {} (delta {})", emitted(), emitted() - before);
            edit(two, "numbers.rs", "126", "123");
        }
        if constexpr (rustc::available) {
            pipeline::entry package{.path = "app.rs",
                                    .id = {},
                                    .mode = pipeline::build_mode::object,
                                    .scope = "app.rs",
                                    .tasks = {{.id = "number", .path = "number.rs", .features = std::vector<std::string>{"twelve"}},
                                              {.id = "app", .path = "app.rs", .depends_on = std::vector<std::string>{"number"}}}};
            const auto built = verify.template operator()<rust::domain>(one, package);
            expect(built->value && !built->value->object.empty()) << message(built);
            const auto crates = executions(rustc::frontend::name);
            const auto reused = verify.template operator()<rust::domain>(two, package);
            expect(reused.digest == built.digest && executions(rustc::frontend::name) == crates);
            package.tasks.front().features.reset();
            const auto failed = verify.template operator()<rust::domain>(two, package);
            expect(!failed->value && !failed->diagnostics.empty());
        }
        const auto elapsed_ms = [](auto started) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(); };
        if (languages::csharp_check::accepts(syntax::language_id::c_sharp, "A.cs")) {
            const std::string a = "public static class A { public static int Value() => 1; }\n";
            const std::string b = "public static class B { public static int Run() => A.Value() + 1; }\n";
            const std::string c = "public static class C { public static int More() => B.Run() + 1; }\n";
            cores::run(context, graph.perform(io, "edit.write", "A.cs", [&] { one->hold().write("A.cs", a, 0, 0, a.size()); }));
            cores::run(context, graph.perform(io, "edit.write", "B.cs", [&] { one->hold().write("B.cs", b, 0, 0, b.size()); }));
            const auto t0 = std::chrono::steady_clock::now();
            const auto cs1 = query.template operator()<languages::csharp_check>(one, {});
            const auto cs_cold = elapsed_ms(t0);
            expect(cs1->value && cs1->diagnostics.empty());
            cores::run(context, graph.perform(io, "edit.write", "C.cs", [&] { one->hold().write("C.cs", c, 0, 0, c.size()); }));
            const auto t1 = std::chrono::steady_clock::now();
            const auto cs2 = query.template operator()<languages::csharp_check>(one, {});
            const auto cs_add = elapsed_ms(t1);
            expect(cs2->value && cs2->diagnostics.empty());
            spdlog::info("C# check: cold {:.1f} ms -> incremental file add {:.1f} ms", cs_cold, cs_add);
        }
        if (languages::fsharp_check::accepts(syntax::language_id::fsharp, "First.fs")) {
            const std::string f1 = "module First\nlet value = 41\n";
            const std::string f2 = "module Second\nlet answer = First.value + 1\n";
            cores::run(context, graph.perform(io, "edit.write", "First.fs", [&] { one->hold().write("First.fs", f1, 0, 0, f1.size()); }));
            cores::run(context, graph.perform(io, "edit.write", "Second.fs", [&] { one->hold().write("Second.fs", f2, 0, 0, f2.size()); }));
            const auto t0 = std::chrono::steady_clock::now();
            const auto fs1 = query.template operator()<languages::fsharp_check>(one, {});
            const auto fs_cold = elapsed_ms(t0);
            expect(fs1->value && fs1->diagnostics.empty());
            edit(one, "Second.fs", "let answer = First.value + 1", "let answer2 = First.value + 2");
            const auto t1 = std::chrono::steady_clock::now();
            const auto fs2 = query.template operator()<languages::fsharp_check>(one, {});
            const auto fs_warm = elapsed_ms(t1);
            expect(fs2->value && fs2->diagnostics.empty());
            spdlog::info("F# check: cold {:.1f} ms -> persistent checker warm edit {:.1f} ms", fs_cold, fs_warm);
        }
        if (languages::scala_check::accepts(syntax::language_id::scala, "Main.scala")) {
            const std::string sc1 = "object Main { def answer: Int = 42 }\n";
            cores::run(context, graph.perform(io, "edit.write", "Main.scala", [&] { one->hold().write("Main.scala", sc1, 0, 0, sc1.size()); }));
            const auto t0 = std::chrono::steady_clock::now();
            const auto scala1 = query.template operator()<languages::scala_check>(one, {});
            const auto sc_cold = elapsed_ms(t0);
            expect(scala1->value && scala1->diagnostics.empty());
            edit(one, "Main.scala", "def answer: Int = 42", "def answer: Long = 43L");
            const auto t1 = std::chrono::steady_clock::now();
            const auto scala2 = query.template operator()<languages::scala_check>(one, {});
            const auto sc_warm = elapsed_ms(t1);
            expect(scala2->value && scala2->diagnostics.empty());
            spdlog::info("Scala check: cold {:.1f} ms -> cached classpath warm edit {:.1f} ms", sc_cold, sc_warm);
        }
        pipeline::entry target{.path = "dag.cpp",
                               .id = {},
                               .mode = pipeline::build_mode::executable,
                               .sources = {"dag.cpp", "aux.cpp"},
                               .tasks = {{.id = "aux", .path = "aux.cpp"},
                                         {.id = "demo",
                                          .path = "dag.cpp",
                                          .depends_on = std::vector<std::string>{"aux"},
                                          .defines = std::vector<std::string>{"VALUE=7"},
                                          .includes = std::vector<std::string>{"include"}}}};
        const auto as = [&](const auto& line, std::string reader) { return workspaces::world{line, workers, {}, std::move(reader)}; };
        const auto demand = [&](const auto& line, std::string reader) {
            return cores::run(context, graph.demand<pipeline::assembly<translation::cpp>>(io, as(line, std::move(reader)), target)).value();
        };
        std::array<engine::evaluated<pipeline::assembly<translation::cpp>>, 3> results;
        const auto build = [&](std::size_t i) -> coroutine::task<> {
            results[i] = co_await graph.demand<pipeline::assembly<translation::cpp>>(io, as(i == 2 ? two : one, std::format("builder{}", i)), target);
        };
        const auto parallel = [&]() -> coroutine::task<> {
            co_await coroutine::with_scope([&](coroutine::scope& children) -> coroutine::task<> {
                for (std::size_t i = 0; i < results.size(); ++i)
                    children.spawn(build(i));
                co_await children.join();
            });
        };
        cores::run(context, parallel());
        const auto& initial = results.front();
        expect(initial->value.has_value() >> fatal) << message(initial);
        expect(results[1].digest == initial.digest && results[2].digest == initial.digest);
        const auto conflicts = [&](const auto& space, const std::string& path) {
            return cores::run(context, graph.conflicts(io, as(space, "writer"), {path}, false)).value();
        };
        expect(run_executable(initial->value->executable, "task-app") == 10);
        edit(one, "aux.cpp", "x + 1", "x + 2");
        expect(conflicts(one, "aux.cpp").empty());
        const auto rebuilt = demand(one, "cached");
        expect(rebuilt->value && rebuilt->value->executable != initial->value->executable);
        expect(demand(two, "cached").digest == initial.digest);
        target.tasks.back().defines = std::vector<std::string>{"VALUE=8"};
        const auto configured = demand(one, "cached");
        expect(configured->value && configured->value->executable != rebuilt->value->executable &&
               run_executable(configured->value->executable, "changed-task") == 12);
        edit(one, "include/dag.h", "int unused(int", "int unused(long");
        expect(conflicts(one, "include/dag.h").empty());
        auto active = as(one, "writer");
        auto job = graph.subscribe(active);
        expect(cores::run(context, graph.demand<pipeline::assembly<translation::cpp>>(io, active, target)).value()->value.has_value());
        edit(one, "include/dag.h", "int scale(int", "int scale(long");
        const auto readers = conflicts(one, "include/dag.h");
        expect(job.stop->stop_requested());
        expect(readers.size() == 3 && readers.front().current.contains("scale(long"));
        graph.forget(as(two, "builder2").observer());
        edit(two, "include/dag.h", "int scale(int", "int scale(short");
        const auto rest = conflicts(two, "include/dag.h");
        expect(rest.size() == 1 && rest.front().observer == "cached");

        const std::string strings_src = "int first_len() { const char* s = \"shared\"; int n = 0; while (s[n]) ++n; return n; }\n"
                                        "int second_len() { const char* s = \"shared\"; int n = 0; while (s[n]) ++n; return n; }\n"
                                        "int main() { return first_len() + second_len(); }\n";
        cores::run(context, graph.perform(io, "edit.write", "strings.cpp", [&] { one->hold().write("strings.cpp", strings_src, 0, 0, strings_src.size()); }));
        const pipeline::entry strings_entry{.path = "strings.cpp", .id = {}, .mode = pipeline::build_mode::executable, .sources = {"strings.cpp"}};
        const auto strings_first = verify.template operator()<translation::cpp>(one, strings_entry);
        expect(strings_first->value.has_value() >> fatal) << message(strings_first);
        expect(run_executable(strings_first->value->executable, "strings-first") == 12);
        const auto objects_before = executions(codegen::backend::name);
        edit(one, "strings.cpp", "int first_len() { const char* s = \"shared\";",
             "\n\n// moved lines and added literal\nint first_len() { const char* s = \"extra\";");
        const auto strings_second = verify.template operator()<translation::cpp>(one, strings_entry);
        expect(strings_second->value.has_value() >> fatal) << message(strings_second);
        expect(run_executable(strings_second->value->executable, "strings-second") == 11);
        expect(executions(codegen::backend::name) == objects_before + 1);

        const std::string debug_src = "int debug_first_len() { const char* s = \"shared\"; int n = 0; while (s[n]) ++n; return n; }\n"
                                      "int debug_second_len() { const char* s = \"shared\"; int n = 0; while (s[n]) ++n; return n; }\n";
        const translation::unit debug_unit{"strings_debug.cpp", {driver, "-std=c++23", "-g"}, true};
        cores::run(context,
                   graph.perform(io, "edit.write", "strings_debug.cpp", [&] { one->hold().write("strings_debug.cpp", debug_src, 0, 0, debug_src.size()); }));
        const auto debug_first = cores::run(context, graph.demand<translation::compile>(io, workspaces::world{one, workers}, debug_unit)).value();
        expect(sound(debug_first) >> fatal);
        const auto second_slice_before =
            std::ranges::find_if(debug_first->value->members, [](const auto& m) { return m.at.name.contains("debug_second_len"); });
        expect((second_slice_before != debug_first->value->members.end() && !second_slice_before->slices.empty()) >> fatal);
        edit(one, "strings_debug.cpp", "int debug_first_len()", "\n\n// shifted lines with debug info\nint debug_first_len()");
        const auto debug_second = cores::run(context, graph.demand<translation::compile>(io, workspaces::world{one, workers}, debug_unit)).value();
        expect(sound(debug_second) >> fatal);
        const auto second_slice_after =
            std::ranges::find_if(debug_second->value->members, [](const auto& m) { return m.at.name.contains("debug_second_len"); });
        expect(second_slice_after != debug_second->value->members.end() && second_slice_after->slices == second_slice_before->slices);

        cores::run(context, graph.shutdown(io));
        events->report("modules and explicit tasks");
        expect(events->observed() == 0);
    };

    std::error_code ignored;
    std::filesystem::remove_all(temp, ignored);
}
