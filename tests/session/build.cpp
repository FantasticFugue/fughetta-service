import std;
import boost.ut;
import language;
import configuration;
import json;
import support;
import fixture;
import protocol;
import semantic;
import xml;

namespace {
using namespace boost::ut;

auto mixed() -> builds::configuration {
    auto c = fixture::cmake("build/cmake", "cc");
    auto& cm = fixture::options<"cmake">(c.builders.at("main"));
    cm.inputs = {{"header", "cxx_header"}};
    cm.variables["GENERATED_HEADER"] = "${input:header}";
    cm.export_compile_commands = true;
    cm.outputs["binary"] = {"executable", "build/cmake/app"};
    fixture::needs(c.builders.at("main")).platform.os = "linux";
    builds::config<"bazel"> bz{
        .build_dir = "build/bazel",
        .operations = {{"generate", {.command = "run", .targets = {"//:generate"}, .outputs = {{"header", {"cxx_header", "build/generated.h"}}}}},
                       {"package",
                        {.command = "run",
                         .targets = {"//:package"},
                         .args = {"${input:binary}"},
                         .inputs = {{"binary", "executable"}},
                         .outputs = {{"package", {"archive", "build/package.bin"}}}}}}};
    c.builders["bazel"] = builds::with<"bazel">{.options = std::move(bz)};
    fixture::needs(c.builders.at("bazel")).tools = {"sdk"};
    c.tasks["generate"] = {.builder = "bazel", .operation = "generate"};
    c.tasks.at("configure").inputs = {{"header", {"generate", "header"}}};
    c.tasks["package"] = {.builder = "bazel", .operation = "package", .inputs = {{"binary", {"build", "binary"}}}};
    c.operations["bundle"] = {.tasks = {"package"}};
    c.outputs = {{"database", {"configure", "compilation_database"}}, {"archive", {"package", "package"}}};
    return c;
}

static constexpr auto cases = [] {
    "worker requests route and preserve binary payloads"_test = [] {
        static_assert(std::same_as<jobs::reply_t<jobs::source_bytes>, jobs::authority_ack>);
        static_assert(std::same_as<jobs::reply_t<jobs::sync_offer>, jobs::sync_plan>);
        static_assert(std::same_as<jobs::reply_t<jobs::build_request>, jobs::build_report>);
        static_assert(jobs::code<jobs::heartbeat> == jobs::kind<"heartbeat">);
        jobs::hash_file file{.path = "dataset/file.cpp"};
        expect(jobs::locate(file) == "dataset");
        std::vector<std::byte> data{std::byte{0}, std::byte{255}};
        jobs::source_bytes push{{{.digest = content::hash_of(data), .offset = 2, .total = 4, .bytes = data}}};
        transport::frame frame{.payload = transport::encode(push)};
        auto decoded = transport::decode<jobs::source_bytes>(frame);
        expect(std::ranges::equal(decoded.parts.front().bytes, data) && decoded.parts.front().offset == 2u);
        frame.payload.pop_back();
        expect(throws<std::length_error>([&] { transport::decode<jobs::source_bytes>(frame); }));
        jobs::build_report report{.worker = "local", .tree = "work", .steps = {{.name = "build", .exit_code = 0}}};
        auto restored = transport::decode<jobs::build_report>({.payload = transport::encode(report)});
        expect(restored.ok() && restored.worker == "local");
        restored.steps.front().timed_out = true;
        expect(!restored.ok() && jobs::build_report{}.ok());
        language::request request{};
        request.configuration = "native";
        request.config = {.server = language::with<"clice">{},
                          .build_configuration = "native",
                          .inputs = {{"compilation_database", {language::build_input{"configure", "compilation_database"}}}}};
        request.builds = {{"native", mixed()}};
        auto prepared = transport::decode<language::request>({.payload = transport::encode(request)});
        expect(language::prepare(prepared.config, prepared.builds).inputs.size() == 1u);
    };

    "CMake and Bazel compose by typed inputs"_test = [] {
        auto c = mixed();
        auto plan = builds::prepare(c, {.target = "bundle"});
        std::vector<std::string> order;
        for (auto& step : plan.steps)
            order.push_back(step.name);
        expect(order == std::vector<std::string>{"generate", "configure", "build", "package"});
        expect(plan.needs.platform.os == std::optional<std::string>{"linux"});
        for (auto tool : {"bazel", "cmake", "cc", "ninja", "sdk"})
            expect(std::ranges::contains(plan.needs.tools, tool));
        expect(plan.contexts.size() == 2u);
        expect(std::ranges::contains(plan.steps[1].argv, "-DGENERATED_HEADER=${tree}/build/generated.h"));
        expect(std::ranges::contains(plan.steps[3].argv, "${tree}/build/cmake/app"));
        expect(plan.steps[0].argv[1] == "--batch");
        expect(plan.steps[0].argv[2] == "--output_base=${tree}/build/bazel");
        c.operations["prepare"] = {.tasks = {"configure", "build"}};
        auto once = builds::prepare(c, {.target = "prepare"});
        expect(once.steps.size() == 3u) << "shared dependencies expand once";
        const auto tasks_of = [](const builds::plan& plan) {
            std::vector<std::string> names;
            for (const auto& task : plan.tasks)
                names.push_back(task.name);
            return names;
        };
        expect(std::holds_alternative<builds::operation_target>(builds::resolve(c, "bundle")));
        expect(std::get<builds::task_target>(builds::resolve(c, "build")).name == "build");
        expect(std::get<builds::task_target>(builds::resolve(c, "configure")).name == "configure");
        const auto database = std::get<builds::reference>(builds::resolve(c, "database"));
        expect(database.task == "configure" && database.output == "compilation_database");
        const auto header = std::get<builds::reference>(builds::resolve(c, "generate.header"));
        expect(header.task == "generate" && header.output == "header");
        for (const std::string_view unknown : {"deploy", "generate.missing"})
            try {
                builds::resolve(c, unknown);
                expect(false);
            } catch (const std::invalid_argument& error) {
                expect(std::string_view{error.what()}.contains(std::format("unknown target {}", unknown)) && std::string_view{error.what()}.contains("package"))
                    << "an unknown target lists the names the configuration offers";
            }
        expect(!builds::find(c, "generate.missing") && builds::find(c, "generate.header"));
        expect(tasks_of(builds::prepare(c, {.target = "configure"})) == std::vector<std::string>{"generate", "configure"})
            << "a task expands with only its prerequisites";
        const auto produced = builds::prepare(c, {.target = "database"});
        expect(tasks_of(produced) == std::vector<std::string>{"generate", "configure"}) << "an output expands only its producer";
        expect(produced.contexts.size() == 1u && produced.contexts.front().name == "database");
        const auto generated = builds::prepare(c, {.target = "generate.header"});
        expect(tasks_of(generated) == std::vector<std::string>{"generate"});
        expect(generated.contexts.size() == 1u && generated.contexts.front().name == "generate/header" && generated.contexts.front().type == "cxx_header");
        const auto preset = recipes::expand("app", {.recipe = recipes::kind::make<"cpp-cmake">()});
        const auto delivered = pipeline::build_of(preset);
        expect(delivered.operations.at("artifact").exports == std::map<std::string, std::string, std::less<>>{{"install", "build/fughetta/app/install"}})
            << "a CMake preset delivers its install prefix, not the build directory";
        const auto installed = builds::prepare(delivered, {.target = "artifact"});
        expect(tasks_of(installed) == std::vector<std::string>{"configure", "build", "install"});
        expect(installed.steps.size() == 4u && std::ranges::contains(installed.steps.back().argv, "--install") &&
               std::ranges::contains(installed.steps[2].argv, "-rf"))
            << "the prefix is emptied before the install rules run";
        const auto analysis = pipeline::analysis_of(preset, "app");
        const auto analyzed = language::prepare(analysis.stages.at("clice"), {{"app", pipeline::build_of(preset)}});
        expect(tasks_of(analyzed.build) == std::vector<std::string>{"configure"}) << "a C++ analysis configures CMake and compiles nothing";
        auto prepared = language::prepare({.server = language::with<"clice">{},
                                           .build_configuration = "native",
                                           .inputs = {{"compilation_database", {language::build_input{"configure", "compilation_database"}}}}},
                                          {{"native", mixed()}});
        expect(prepared.build.steps.size() == 2u && prepared.inputs[0].type == "compilation_database");
        expect(prepared.server.provider == "clice" && prepared.server.argv == std::vector<std::string>{"clice", "serve"});
        expect(json::write(prepared.server.initialization) == R"({"rules":[{"compile_commands":["build/cmake/compile_commands.json"]}]})");
        auto build = builds::locate(plan.steps[2], ::test::absolute("/tree"), {}, 3);
        expect(build.env.at("CMAKE_BUILD_PARALLEL_LEVEL") == "3") << "a step uses the jobs its runner allows";
        expect(std::ranges::contains(builds::locate(plan.steps[0], ::test::absolute("/tree"), {}, 3).argv, "--jobs=3"));
    };

    "analysis selects artifact producers and their dependencies without compiling"_test = [] {
        auto configuration = mixed();
        configuration.operations.erase("prepare");
        configuration.outputs.clear();
        auto plan = builds::prepare_inputs(configuration, {{{"configure", "compilation_database"}, "compilation_database"}});
        expect(plan.steps.size() == 2u && plan.tasks.size() == 2u);
        expect(plan.tasks.at(0).name == "generate" && plan.tasks.at(1).name == "configure");
        expect(plan.tasks.at(1).dependencies == std::vector<std::string>{"generate"});
        expect(plan.tasks.at(1).first_step == 1u && plan.tasks.at(1).step_count == 1u);
        expect(plan.contexts.size() == 1u && plan.contexts.at(0).path == "build/cmake/compile_commands.json");
        expect(std::ranges::any_of(plan.tasks.at(1).outputs, [](auto& output) { return output.type == "compilation_database"; }));
        expect(builds::prepare_inputs(configuration, {}).steps.empty());
        expect(throws<std::invalid_argument>([&] { builds::prepare_inputs(configuration, {{{"missing", "compilation_database"}, "compilation_database"}}); }));
        configuration.tasks["another"] = configuration.tasks.at("configure");
        expect(builds::prepare_inputs(configuration, {{{"configure", "compilation_database"}, "compilation_database"}}).tasks.size() == 2u)
            << "an unselected producer of the same type and path stays outside the plan";
        expect(throws<std::invalid_argument>([&] {
            builds::prepare_inputs(configuration, {{{"configure", "compilation_database"}, "compilation_database"},
                                                   {{"another", "compilation_database"}, "compilation_database"}});
        }));
        expect(throws<std::invalid_argument>([&] { builds::prepare_inputs(configuration, {{{"configure", "compilation_database"}, "python_environment"}}); }));
        configuration.builders["release"] = configuration.builders.at("main");
        fixture::options<"cmake">(configuration.builders.at("release")).build_dir = "build/release";
        configuration.tasks.at("another").builder = "release";
        auto paired = language::prepare(
            {.server = language::with<"clice">{},
             .build_configuration = "native",
             .inputs = {{"compilation_database",
                         {language::build_input{"another", "compilation_database"}, language::build_input{"configure", "compilation_database"}}}}},
            {{"native", configuration}});
        expect(paired.inputs.size() == 2u && paired.inputs[0].path == "build/release/compile_commands.json" &&
               paired.inputs[1].path == "build/cmake/compile_commands.json")
            << "multiple producers retain the input order";
        expect(paired.build.tasks.size() == 3u && paired.build.tasks.front().name == "generate") << "shared prerequisites execute once";
    };

    "analysis consumes its configuration's build with its environment and limits"_test = [] {
        auto native = fixture::cmake("build/native");
        fixture::options<"cmake">(native.builders.at("main")).export_compile_commands = true;
        native.env = {{"PREPARE_OWNER", "native"}};
        native.limits.timeout_s = 60;
        std::map<std::string, builds::configuration, std::less<>> builds{{"native", native}, {"unused", native}};
        language::stage stage{.server = language::with<"clice">{},
                              .build_configuration = "native",
                              .inputs = {{"compilation_database", {language::build_input{"configure", "compilation_database"}}}},
                              .execution = {.limits = {.timeout_s = 100}}};
        auto plan = language::prepare(stage, builds);
        expect(plan.inputs.size() == 1u && plan.inputs.front().name == "configure/compilation_database");
        expect(plan.build.tasks.size() == 1u && plan.build.tasks.front().name == "configure");
        expect(plan.build.env.empty() && plan.build.steps.front().env.at("PREPARE_OWNER") == "native" && plan.server.env.at("PREPARE_OWNER") == "native");
        auto graph = language::expand({.stages = {{"main", stage}}, .outputs = {{"facts", {{"main", "facts"}}}}}, builds);
        expect(graph.nodes.back().dependencies == std::vector<std::string>{"directory/native/build/configure"});
        expect(graph.nodes.back().execution->limits.timeout_s == 60u && graph.nodes.back().origins.at("limits.timeout_s") == "build/native");
        const auto identity = language::fingerprint(stage, builds);
        builds.at("unused").env["PREPARE_OWNER"] = "changed";
        expect(language::fingerprint(stage, builds) == identity && language::select_builds(stage, builds).size() == 1u);
        // Two configurations that share a directory and a build prepare the same tasks.
        auto renamed = stage;
        renamed.build_configuration = "unused";
        renamed.execution.directory_group = "native";
        builds.at("unused") = native;
        const auto other = language::prepare(renamed, builds);
        expect(json::write(other.build.steps) == json::write(plan.build.steps) && json::write(other.build.tasks) == json::write(plan.build.tasks));

        language::stage python{.server = language::with<"ty">{}, .build_configuration = "python"};
        builds::configuration python_build;
        expect(!language::prepare(python, {{"python", python_build}}).project_code);
        python_build.env["PROJECT_LABEL"] = "configured";
        const auto python_plan = language::prepare(python, {{"python", python_build}});
        expect(python_plan.project_code && python_plan.server.env.at("PROJECT_LABEL") == "configured");
    };

    "analysis profiles expand selected stages and shared preparation into one graph"_test = [] {
        language::stage cpp{.server = language::with<"clice">{},
                            .build_configuration = "native",
                            .inputs = {{"compilation_database", {language::build_input{"configure", "compilation_database"}}}}};
        auto review = cpp;
        review.after = {"cpp"};
        language::analysis profile{
            .stages = {{"cpp", cpp}, {"review", review}, {"lint", {.server = language::with<"ruff">{}, .build_configuration = "native"}}},
            .outputs = {{"reviewed", {{"review", "facts"}}}, {"lint", {{"lint", "facts"}}}}};
        auto graph = language::expand(profile, {{"native", mixed()}}, {"reviewed"});
        expect(graph.stages == std::vector<std::string>{"cpp", "review"});
        expect(graph.nodes.size() == 4u && graph.outputs.size() == 1u);
        expect(graph.nodes[0].id == "directory/native/build/generate" && graph.nodes[1].id == "directory/native/build/configure");
        expect(graph.nodes[1].outputs.at("compilation_database") == "compilation_database");
        expect(graph.nodes.back().dependencies == std::vector<std::string>{"stage/cpp", "directory/native/build/configure"});
        expect(graph.nodes.back().outputs.at("facts") == "semantic_shard" && graph.nodes.back().server->provider == "clice");
        const auto saved = config::parse_as<language::analysis>(json::write(profile), "analysis");
        const auto saved_graph = language::expand(saved, {{"native", mixed()}}, {"reviewed"});
        expect(std::get<language::build_input>(saved_graph.nodes.back().inputs.at("compilation_database").front()).task == "configure");
        auto linked = profile;
        linked.stages.at("review").inputs.at("compilation_database") = {language::reference{"cpp", "facts"}};
        linked = config::parse_as<language::analysis>(json::write(linked), "analysis");
        expect(std::get<language::reference>(linked.stages.at("review").inputs.at("compilation_database").front()).stage == "cpp");
        try {
            language::expand(linked, {{"native", mixed()}}, {"reviewed"});
            expect(false) << "semantic facts cannot supply a compilation database";
        } catch (const std::invalid_argument& error) {
            expect(std::string_view{error.what()}.contains("review/compilation_database requires compilation_database; cpp/facts produces semantic_shard"));
        }
        auto native = fixture::cmake("build/native");
        auto& native_options = fixture::options<"cmake">(native.builders.at("main"));
        native_options.export_compile_commands = true;
        native_options.outputs["app"] = {"native-artifact", "build/native/app"};
        auto artifact_profile = fixture::profile(cpp);
        artifact_profile.stages["artifact"] = {
            .server = language::with<"native-artifact">{.options = {.module = "app"}},
            .build_configuration = "native",
            .inputs = {{"artifact", {language::build_input{"build", "app"}}}, {"source_facts", {language::reference{"analysis", "facts"}}}}};
        artifact_profile.outputs = {{"native", {{"artifact", "facts"}}}};
        const auto artifact_graph = language::expand(artifact_profile, {{"native", native}}, {"native"});
        expect(artifact_graph.stages == std::vector<std::string>{"analysis", "artifact"});
        expect(std::ranges::contains(artifact_graph.nodes.back().dependencies, "stage/analysis"));
        expect(std::ranges::contains(artifact_graph.directory_groups.at("native").tools, "fughetta-llvm"));
        auto cross_project = artifact_profile;
        cross_project.stages.at("artifact").inputs.at("source_facts") = {language::project_input{"library", "cpp", "source", std::nullopt}};
        const auto restored_cross = config::parse_as<language::analysis>(json::write(cross_project), "analysis");
        const auto foreign_graph = language::expand(restored_cross, {{"native", native}}, {"native"});
        expect(foreign_graph.stages == std::vector<std::string>{"artifact"});
        const auto& foreign = std::get<language::project_input>(foreign_graph.nodes.back().inputs.at("source_facts").front());
        expect(foreign.project == "library" && foreign.configuration == "cpp" && foreign.output == "source");
        cross_project.stages.at("analysis").inputs.at("compilation_database") = {foreign};
        expect(throws<std::invalid_argument>([&] { language::expand(cross_project, {{"native", native}}, {"native"}); }))
            << "semantic project output cannot fill a compilation database input";
        profile.stages.at("cpp").execution = {.budget = {.units = 4}, .directory_group = "shared"};
        profile.stages.at("review").execution = {
            .needs = builds::tools({"clang"}), .limits = {.timeout_s = 50}, .budget = {.units = 2}, .directory_group = "review"};
        auto build = mixed();
        build.limits.timeout_s = 60;
        auto expanded = language::expand(profile, {{"native", build}}, {"reviewed"});
        const auto& execution = *expanded.nodes.back().execution;
        expect(expanded.nodes.size() == 6u && expanded.directory_groups.size() == 2u);
        expect(expanded.nodes[2].execution->directory_group == "shared" && execution.directory_group == "review");
        expect(expanded.nodes[2].origins.at("directory_group") == "stage" && expanded.nodes.back().origins.at("directory_group") == "stage");
        expect(std::ranges::contains(expanded.directory_groups.at("review").tools, "clang"));
        expect(expanded.nodes[2].execution->limits.timeout_s == 60u && execution.limits.timeout_s == 50u);
        expect(execution.budget.units == 2u && std::ranges::contains(execution.needs.get().tools, "clang"));
        expect(expanded.nodes[2].origins.at("limits.timeout_s") == "build/native" && expanded.nodes.back().origins.at("budget.units") == "stage");
        expect(semantic::tighten(execution.budget, {.units = 20}).units == 2u && semantic::tighten(execution.budget, {.units = 1}).units == 1u);
        auto controlled = cpp;
        controlled.execution = {.limits = {.timeout_s = 90}, .budget = {.units = 8}, .directory_group = "project"};
        expect(language::fingerprint(controlled, {{"native", build}}) == language::fingerprint(cpp, {{"native", mixed()}}));
        auto renamed = cpp;
        renamed.build_configuration = "renamed";
        expect(language::fingerprint(renamed, {{"renamed", mixed()}}) == language::fingerprint(cpp, {{"native", mixed()}}))
            << "the name of the owning configuration does not change what a stage computes";
        auto merged = profile;
        merged.stages.at("review").execution.directory_group = "shared";
        merged.stages.at("review").build_configuration = "other";
        expect(nothrow([&] { language::expand(merged, {{"native", build}, {"other", build}}, {"reviewed"}); }))
            << "configurations with the same build share a directory's tasks";
        const auto differs = [&](const builds::configuration& other) {
            try {
                language::expand(merged, {{"native", build}, {"other", other}}, {"reviewed"});
                return false;
            } catch (const std::invalid_argument& error) {
                return std::string_view{error.what()}.contains("has different builds of task");
            }
        };
        auto other_build = build;
        other_build.env["BUILD_OWNER"] = "other";
        expect(differs(other_build)) << "two different builds cannot share a directory's tasks";
        auto generated_build = build;
        builds::config<"command"> generation;
        generation.operations["prelude"] = {.argv = {"true"}};
        generated_build.builders["generator"] = builds::builder{builds::with<"command">{.options = generation}};
        generated_build.tasks["prelude"] = {.builder = "generator", .operation = "prelude"};
        generated_build.tasks.at("configure").after.push_back("prelude");
        expect(differs(generated_build)) << "the same task after different tasks cannot share a directory";
        auto ordered = fixture::graph(build, cpp);
        ordered.tasks.at("analysis").after = {"configure"};
        expect(throws<std::invalid_argument>([&] { pipeline::analysis_of(ordered, "native"); })) << "analysis orders after build tasks through its inputs";
        merged.stages.at("review").build_configuration = "native";
        auto group_build = build;
        fixture::needs(group_build.builders.at("main")).platform = {};
        merged.stages.at("cpp").execution.needs.get().platform.os = "linux";
        merged.stages.at("review").execution.needs.get().platform.os = "windows";
        expect(throws<std::invalid_argument>([&] { language::expand(merged, {{"native", group_build}}, {"reviewed"}); }))
            << "a directory group needs one worker platform";
        profile.stages.at("cpp").after = {"review"};
        expect(throws<std::invalid_argument>([&] { language::expand(profile, {{"native", mixed()}}); }));
    };

    "Gradle selects the same Android variant for dependency preparation and model export"_test = [] {
        builds::configuration c;
        c.builders["gradle"] = builds::with<"gradle">{.options = {.android_variant = "freeDebug"}};
        c.tasks["dependencies"] = {.builder = "gradle", .operation = "prepare"};
        c.tasks["model"] = {.builder = "gradle", .operation = "model", .inputs = {{"dependencies", {"dependencies", "dependencies"}}}};
        c.operations["prepare"] = {.tasks = {"model"}};
        c.tasks["compile"] = {.builder = "gradle", .operation = "compile", .inputs = {{"dependencies", {"dependencies", "dependencies"}}}};
        c.tasks["test"] = {.builder = "gradle", .operation = "test"};
        builds::validate(c);

        const auto plan = builds::prepare(c, {.target = "prepare"});
        expect((plan.steps.size() == 2_u) >> fatal);
        expect(plan.steps.front().argv.back() == "fughettaPrepare" && plan.steps.back().argv.back() == "fughettaModel");
        expect(std::ranges::all_of(plan.steps, [](const auto& step) { return std::ranges::contains(step.argv, "-Dfughetta.android.variant=freeDebug"); }));

        const auto compile = builds::prepare(c, {.target = "compile"});
        const auto test = builds::prepare(c, {.target = "test"});
        expect(compile.steps.back().argv.back() == "fughettaAndroidVariant");
        expect(test.steps.front().argv.back() == "fughettaAndroidVariant");
        expect(test.steps.front().reports == std::vector<builds::report>{{"junit", "gradle-results", true}});

        const std::array invalid_variants{std::string{},
                                          std::string{"-debug"},
                                          std::string{"free debug"},
                                          std::string{"free\tDebug"},
                                          std::string{"free\rDebug"},
                                          std::string{"free\nDebug"},
                                          std::string{"free\0Debug", 10},
                                          std::string{"${tree}"}};
        for (const auto& variant : invalid_variants) {
            fixture::options<"gradle">(c.builders.at("gradle")).android_variant = variant;
            expect(throws<std::invalid_argument>([&] { builds::validate(c); }));
        }
    };

    "Cargo checks, builds and tests through the build catalog"_test = [] {
        builds::configuration config;
        config.builders["cargo"] = builds::with<"cargo">{.options = {.project_dir = "native",
                                                                     .cache_dir = "build/cargo-cache",
                                                                     .packages = {"ffi", "core"},
                                                                     .features = {"jni", "pinvoke"},
                                                                     .all_features = true,
                                                                     .no_default_features = true,
                                                                     .workspace = true,
                                                                     .profile = "release",
                                                                     .target = "x86_64-unknown-linux-gnu",
                                                                     .offline = true,
                                                                     .artifacts = {{"library", {"native-artifact", "build/fughetta/cargo/libffi.so"}}}}};
        for (const auto* operation : {"check", "build", "test"}) {
            config.tasks[operation] = {.builder = "cargo", .operation = operation};
        }
        config.outputs["library"] = {"build", "library"};
        const auto parsed = config::parse_as<builds::configuration>(json::write(config), "Cargo build");
        const auto check = builds::prepare(parsed, {.target = "check"});
        const auto build = builds::prepare(parsed, {.target = "build"});
        const auto test = builds::prepare(parsed, {.target = "test", .parameters = {.targets = {"ffi", "interop"}, .filter = "round trip"}});
        expect((check.steps.size() == 1_u && build.steps.size() == 1_u && test.steps.size() == 1_u) >> fatal);
        expect(check.steps.front().cargo && build.steps.front().cargo && test.steps.front().cargo);
        expect(check.source_dirs == std::vector<std::string>{"native"});
        expect(check.build_dirs == std::vector<std::string>{"build/fughetta/cargo", "build/cargo-cache"});
        expect(check.needs.tools == std::vector<std::string>{"cargo"} && check.contexts.empty() && test.contexts.empty());
        expect((build.contexts.size() == 1_u) >> fatal);
        expect(build.contexts.front().type == "native-artifact" && build.contexts.front().path == "build/fughetta/cargo/libffi.so");

        const auto& step = check.steps.front();
        expect(step.cwd == "native" && step.env.at("CARGO_BUILD_BUILD_DIR") == "${tree}/build/cargo-cache");
        const std::vector<std::string> argv{"${tool:cargo}",
                                            "check",
                                            "--manifest-path",
                                            "${tree}/native/Cargo.toml",
                                            "--target-dir",
                                            "${tree}/build/fughetta/cargo",
                                            "--color",
                                            "never",
                                            "--jobs",
                                            "${jobs}",
                                            "--locked",
                                            "--offline",
                                            "--workspace",
                                            "--package",
                                            "ffi",
                                            "--package",
                                            "core",
                                            "--all-features",
                                            "--no-default-features",
                                            "--features",
                                            "jni,pinvoke",
                                            "--profile",
                                            "release",
                                            "--target",
                                            "x86_64-unknown-linux-gnu"};
        expect(step.argv == argv);
        auto expected = argv;
        expected[1] = "build";
        expect(build.steps.front().argv == expected);
        expected[1] = "test";
        expected.insert(expected.end(), {"--test", "ffi", "--test", "interop", "--", "-Z", "unstable-options", "--format", "json", "round trip"});
        expect(test.steps.front().argv == expected);
        expect(test.steps.front().standard_output == "cargo-tests.jsonl");
        const auto report = builds::report_protocols::read("libtest", R"({"type":"suite","event":"started","test_count":3}
{"type":"test","event":"ok","name":"passes"}
{"type":"test","event":"failed","name":"fails"}
{"type":"test","event":"ignored","name":"ignored"}
)");
        expect(report.tests && report.tests->total == 3 && report.tests->failed_tests == std::vector<std::string>{"fails"} &&
               report.tests->skipped_tests == std::vector<std::string>{"ignored"});

        auto invalid = parsed;
        auto& options = fixture::options<"cargo">(invalid.builders.at("cargo"));
        options.cache_dir = options.build_dir + "/cache";
        expect(throws<std::invalid_argument>([&] { builds::validate(invalid); }));
        options.cache_dir.reset();
        options.features = {"${tree}"};
        expect(throws<std::invalid_argument>([&] { builds::validate(invalid); }));
        expect(throws<std::invalid_argument>([&] { builds::prepare(parsed, {.target = "test", .parameters = {.targets = {"--doc"}}}); }));
    };

    "Rust provider advertises native linkage and configures rust-analyzer"_test = [] {
        using rust = language::server<"rust">;
        const auto defaults = language::describe_provider(language::with<"rust">{});
        expect(defaults.emits == std::vector<std::string>{"native"} && defaults.needs.tools == std::vector<std::string>{"rust-analyzer"});
        expect(defaults.executes_project_code);
        language::with<"rust"> build_scripts{};
        build_scripts.options.cargo_build_scripts = true;
        expect(language::describe_provider(build_scripts).executes_project_code);
        language::with<"rust"> proc_macros{};
        proc_macros.options.proc_macros = true;
        expect(language::describe_provider(proc_macros).executes_project_code);
        language::with<"rust"> project_executable{};
        project_executable.options.executable = "bin/rust-analyzer";
        expect(language::describe_provider(project_executable).executes_project_code);
        const auto default_init = rust::launch({}, {}).initialization.to_object().value();
        expect(!default_init.get("checkOnSave")->to_bool().value());
        expect(!default_init.get("cargo")->to_object()->get("buildScripts")->to_object()->get("enable")->to_bool().value());
        expect(!default_init.get("procMacro")->to_object()->get("enable")->to_bool().value());

        const language::provider configured =
            language::with<"rust">{.options = {.env = {{"RUST_LOG", "warn"}},
                                               .linked_projects = {"native/Cargo.toml"},
                                               .features = {"jni", "pinvoke"},
                                               .all_features = false,
                                               .no_default_features = true,
                                               .target = "x86_64-unknown-linux-gnu",
                                               .cargo_build_scripts = true,
                                               .proc_macros = true,
                                               .settings = {{"cargo", json::object{{"allTargets", false}}}, {"diagnostics", json::object{{"enable", true}}}}}};
        const auto parsed = config::parse_as<language::provider>(json::write(configured), "Rust provider");
        const auto& options = std::get<language::with<"rust">>(parsed.variant()).options;
        rust::validate(options);
        const auto launched = rust::launch(options, {});
        expect(launched.argv == std::vector<std::string>{"rust-analyzer"} && launched.env == options.env);
        auto init = launched.initialization.to_object().value();
        auto settings = init.get("settings")->to_object().value();
        init.erase(init.find("settings"));
        expect(json::value{init} == json::value{settings});
        expect(init.get("linkedProjects") == json::to_value(options.linked_projects));
        expect(init.get("diagnostics") == options.settings.at("diagnostics"));
        const auto cargo = init.get("cargo")->to_object().value();
        expect(cargo.get("features") == json::to_value(options.features));
        expect(cargo.get("allFeatures") == json::value{false} && cargo.get("noDefaultFeatures") == json::value{true});
        expect(cargo.get("target") == json::value{*options.target} && cargo.get("allTargets") == json::value{false});
        expect(cargo.get("buildScripts") == json::value{json::object{{"enable", true}}});
        expect(init.get("procMacro") == json::value{json::object{{"enable", true}}});
        rust::options all_features{};
        all_features.all_features = true;
        const auto all = rust::launch(all_features, {}).initialization.to_object()->get("cargo")->to_object().value();
        expect(all.get("allFeatures") == json::value{true} && all.get("features") == json::value{"all"});
    };

    "Scala provider parses and describes its JVM analysis inputs"_test = [] {
        const language::provider configured = language::with<"scala">{};
        const auto parsed = config::parse_as<language::provider>(json::write(configured), "Scala provider");
        const auto* scala = std::get_if<language::with<"scala">>(&parsed.variant());
        expect((scala != nullptr) >> fatal);
        expect(scala->provider == "scala");

        const auto description = language::describe_provider(parsed);
        expect(description.id == "scala");
        expect(description.emits == std::vector<std::string>{"jvm"});
        expect(description.needs.tools == std::vector<std::string>{"java", "fughetta-jvm", "fughetta-scala"});
        auto inputs = description.ports | std::views::filter([](const language::port& port) {
                          return port.direction == language::port_direction::input && port.type != "source_snapshot";
                      });
        expect(std::ranges::equal(inputs, std::array<std::string_view, 1>{"project_model"}, {}, &language::port::type));
    };

    "C# provider parses and expands with an MSBuild project model"_test = [] {
        const language::provider configured = language::with<"csharp">{};
        const auto parsed = config::parse_as<language::provider>(json::write(configured), "C# provider");
        const auto description = language::describe_provider(parsed);
        expect(description.emits == std::vector<std::string>{"clr"});
        expect(description.needs.tools == std::vector<std::string>{"dotnet", "fughetta-clr", "fughetta-csharp"});
        auto inputs = description.ports | std::views::filter([](const language::port& port) {
                          return port.direction == language::port_direction::input && port.type != "source_snapshot";
                      });
        expect(std::ranges::equal(inputs, std::array<std::string_view, 1>{"project_model"}, {}, &language::port::type));

        builds::configuration build;
        build.builders["dotnet"] = builds::with<"msbuild">{.options = {.projects = {"app/App.csproj"}}};
        build.tasks["restore"] = {.builder = "dotnet", .operation = "restore"};
        build.tasks["model"] = {.builder = "dotnet", .operation = "model", .inputs = {{"assets", {"restore", "assets"}}}};
        language::analysis profile;
        profile.stages["csharp"] = {
            .server = parsed, .build_configuration = "managed", .inputs = {{"project_model", {language::build_input{"model", "model"}}}}};
        profile.outputs["source"] = {{"csharp", "facts"}};
        const auto graph = language::expand(profile, {{"managed", build}});
        expect((!graph.nodes.empty() && graph.nodes.back().server.has_value()) >> fatal);
        const auto& stage = graph.nodes.back();
        expect(stage.server->provider == "csharp");
        expect(stage.inputs.size() == 1_u && stage.inputs.contains("project_model"));
        expect(stage.server->argv == std::vector<std::string>{"dotnet", "${tool:fughetta-clr}", "--adapter", "${tool:fughetta-csharp}"});

        const auto stage_environment = builds::environment{{"STAGE_LABEL", "configured"}};
        expect(!language::describe_provider(language::with<"kotlin">{}).executes_project_code);
        expect(!language::describe_provider(language::with<"fsharp">{}).executes_project_code);
        expect(language::describe_provider(language::with<"kotlin">{.options = {.env = stage_environment}}).executes_project_code);
        expect(language::describe_provider(language::with<"fsharp">{.options = {.env = stage_environment}}).executes_project_code);
        expect(language::describe_provider(language::with<"csharp">{.options = {.env = stage_environment}}).executes_project_code);
    };

    "graph and type failures are rejected before any execution"_test = [] {
        auto baseline = mixed();
        auto reject = [&](auto mutate) {
            auto c = baseline;
            mutate(c);
            expect(throws<std::invalid_argument>([&] { builds::prepare(c, {.target = "bundle"}); }));
        };
        reject([](auto& c) { c.tasks.at("configure").inputs.clear(); });
        reject([](auto& c) { c.tasks.at("configure").inputs.at("header").output = "missing"; });
        reject([](auto& c) { c.tasks.at("configure").inputs.at("header") = {"build", "binary"}; });
        reject([](auto& c) { c.tasks.at("generate").after = {"package"}; });
        reject([](auto& c) { c.tasks.at("package").builder = "missing"; });
        reject([](auto& c) { c.tasks.at("package").operation = "missing"; });
        reject([](auto& c) { fixture::needs(c.builders.at("bazel")).platform.os = "windows"; });
        reject([](auto& c) { c.outputs.at("archive").output = "missing"; });
        expect(throws<std::invalid_argument>([&] { builds::prepare(baseline, {.target = "prepare", .parameters = {.targets = {"app"}}}); }));
        expect(throws<std::invalid_argument>([&] { builds::prepare(baseline, {.target = "bundle", .parameters = {.labels = "unit"}}); }));
        expect(throws<std::invalid_argument>([&] {
            language::prepare({.server = language::with<"clice">{},
                               .build_configuration = "native",
                               .inputs = {{"compilation_database", {language::build_input{"configure", "compilation_database"}}}}},
                              {{"native", {}}});
        })) << "clice requires an artifact producer";
        expect(throws<std::invalid_argument>([&] { language::prepare({}, {{"native", baseline}}); })) << "analysis requires a build reference";
        expect(!json::read<builds::builder>(R"({"adapter":"missing","options":{}})")) << "an unknown adapter is refused when parsed";
        expect(!json::read<language::provider>(R"({"provider":"clangd"})")) << "so is an unknown language provider";
    };

    "independent configurations preserve argv boundaries and local output identities"_test = [] {
        test::scratch tmp{"build-model"};
        auto c = mixed();
        c.env = {{"ROOT_ENV", "worker"}};
        fixture::env(c.builders.at("main")) = {{"NODE_ENV", "source"}};
        auto plan = builds::prepare(c, {.target = "prepare"});
        auto local = builds::locate(plan.steps[1], tmp.dir / "tree with spaces", {{"cc", ::test::absolute("/opt/toolchain/bin/cc")}}, 1);
        expect(local.argv[0] == "cmake") << "an unmapped tool is found on PATH";
        expect(std::ranges::contains(local.argv, ("-DCMAKE_C_COMPILER=" + ::test::absolute("/opt/toolchain/bin/cc"))))
            << "a mapped tool is this machine's executable";
        expect(std::ranges::contains(local.argv,
                                     "-DGENERATED_HEADER=" + (std::filesystem::absolute(tmp.dir / "tree with spaces") / "build/generated.h").generic_string()));
        expect(local.env.at("NODE_ENV") == "source" && plan.env.at("ROOT_ENV") == "worker");
        auto db = tmp.dir / "build/commands.json";
        test::spit(db, R"([{"directory":"/workspace","file":"main.c","arguments":["cc","-c","main.c"]}])");
        auto result = builds::inspect({"db", "compilation_database", "build/commands.json"}, tmp.dir);
        expect(result.units == 1u && !result.digest.empty());
        test::spit(db, R"([{"directory":"/workspace","file":"main.c","arguments":[]}])");
        expect(throws<std::runtime_error>([&] { builds::inspect({"db", "compilation_database", "build/commands.json"}, tmp.dir); }));
        test::spit(tmp.dir / "build/generated.h", "first");
        auto first = builds::inspect({"header", "cxx_header", "build/generated.h"}, tmp.dir);
        test::spit(tmp.dir / "build/generated.h", "second");
        expect(builds::inspect({"header", "cxx_header", "build/generated.h"}, tmp.dir).digest != first.digest);
        expect(builds::inspect({"sdk", "acme.sdk", "build", "directory"}, tmp.dir).kind == "directory");
    };

    "request parameters go to the operation's receiver only"_test = [] {
        auto c = mixed();
        c.operations["both"] = {.tasks = {"build", "generate"}};
        builds::validate(c);
        expect(throws<std::invalid_argument>([&] { builds::prepare(c, {.target = "both", .parameters = {.targets = {"app"}}}); }))
            << "several final tasks and no receiver";
        c.operations["both"].receiver = "build";
        auto plan = builds::prepare(c, {.target = "both", .parameters = {.targets = {"app"}}});
        auto step = [&](std::string_view name) { return *std::ranges::find(plan.steps, name, &builds::step::name); };
        expect(std::ranges::contains(step("build").argv, "app"));
        expect(!std::ranges::contains(step("generate").argv, "app") && std::ranges::contains(step("generate").argv, "//:generate"));
        c.operations["both"].receiver = "missing";
        expect(throws<std::invalid_argument>([&] { builds::validate(c); }));
    };

    "configurations name tools; each machine maps them"_test = [] {
        auto cmake = fixture::cmake("build/x", ::test::absolute("/usr/bin/cc"));
        expect(throws<std::invalid_argument>([&] { builds::validate(cmake); })) << "a host path";
        auto script = fixture::commands({"scripts/gen.sh", "--fast"});
        auto plan = builds::prepare(script, {.target = "build"});
        expect(plan.needs.tools.empty()) << "a project file is no tool";
        expect(builds::locate(plan.steps[0], ::test::absolute("/tree"), {}, 1).argv[0] == ::test::absolute("/tree/scripts/gen.sh"));
        auto python = fixture::commands({"python", "-c", "pass"});
        plan = builds::prepare(python, {.target = "build"});
        expect(plan.needs.tools == std::vector<std::string>{"python"} && plan.steps[0].argv[0] == "${tool:python}");
        expect(builds::locate(plan.steps[0], ::test::absolute("/tree"), {{"python", ::test::absolute("/opt/py/bin/python3")}}, 1).argv[0] ==
               ::test::absolute("/opt/py/bin/python3"));
        expect(throws<std::invalid_argument>([] { builds::validate(fixture::commands({::test::absolute("/usr/bin/python3")})); }));
    };

    "an artifact format brings its own rules"_test = [] {
        builds::config<"command"> wrong{.operations = {{"build", {.argv = {"make"}, .outputs = {{"db", {"compilation_database", "build/db", "directory"}}}}}}};
        builds::configuration c;
        c.builders["main"] = builds::with<"command">{.options = std::move(wrong)};
        c.tasks["build"] = {.builder = "main", .operation = "build"};
        expect(throws<std::invalid_argument>([&] { builds::validate(c); })) << "a database is a file";
    };

    "CMake presets and CTest selection become executable plans"_test = [] {
        auto c = fixture::cmake("build/cmake", "cc");
        auto& o = fixture::options<"cmake">(c.builders.at("main"));
        o.preset = "debug";
        o.toolchain_file = ::test::absolute("/opt/vcpkg/scripts/buildsystems/vcpkg.cmake");
        o.configuration = "Release";
        o.test.include = "^unit";
        o.test.labels = "fast";
        o.test.exclude_labels = "network";
        o.test.timeout = 30;
        auto p = builds::prepare(c, {.target = "test", .parameters = {.filter = "^gateway", .parallel = 3}});
        auto& configure = p.steps.front().argv;
        expect(std::ranges::contains(configure, "--preset"));
        expect(std::ranges::contains(configure, ("-DCMAKE_TOOLCHAIN_FILE=" + ::test::absolute("/opt/vcpkg/scripts/buildsystems/vcpkg.cmake"))));
        expect(!std::ranges::contains(configure, "-G"));
        auto local = builds::locate(p.steps.back(), ::test::absolute("/work/project"), {{"ctest", ::test::absolute("/opt/cmake/bin/ctest")}}, 2,
                                    ::test::absolute("/work/reports"));
        auto after = [&](std::string_view flag) {
            auto at = std::ranges::find(local.argv, flag);
            // NOLINTNEXTLINE(bugprone-inc-dec-in-conditions): advance to the value after the flag
            return at == local.argv.end() || ++at == local.argv.end() ? std::string{} : *at;
        };
        expect(local.argv.front() == ::test::absolute("/opt/cmake/bin/ctest"));
        expect(after("--test-dir") == ::test::absolute("/work/project/build/cmake") && after("-R") == "^gateway");
        expect(after("-L") == "fast" && after("-LE") == "network" && after("-j") == "3");
        expect(after("--timeout") == "30" && after("-C") == "Release");
        expect(after("--output-junit") == ::test::absolute("/work/reports/ctest.xml") && local.reports == std::vector<builds::report>{{"junit", "ctest.xml"}});
        expect(std::ranges::contains(local.argv, "--no-tests=error"));
        expect(local.env.at("CTEST_PARALLEL_LEVEL") == "2");
    };
    "extra CMake and CTest options cannot replace structured settings"_test = [] {
        for (auto option : {"-Belsewhere", "-Selsewhere", "-GMakefiles", "--preset=other", "-DCMAKE_C_COMPILER=other", "-DCMAKE_BUILD_TYPE:STRING=Release",
                            "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"}) {
            auto c = fixture::cmake("build/cmake");
            fixture::options<"cmake">(c.builders.at("main")).configure_options = {option};
            expect(throws<std::invalid_argument>([&] { builds::validate(c); })) << option;
        }
        for (auto option : {"--no-tests=ignore", "-j4", "--tests-regex=skip", "--test-dir=elsewhere", "-N", "--output-junit=other.xml"}) {
            auto c = fixture::cmake("build/cmake");
            expect(throws<std::invalid_argument>([&] { builds::prepare(c, {.target = "test", .parameters = {.args = {option}}}); })) << option;
        }
        auto c = fixture::cmake("build/cmake");
        auto& o = fixture::options<"cmake">(c.builders.at("main"));
        o.test.no_tests_action = "ignore";
        o.build_options = {"--", "-k", "0"};
        builds::validate(c);
        expect(std::ranges::contains(builds::prepare(c, {.target = "test"}).steps.back().argv, "--no-tests=ignore"));
        o.test.parallel = 0;
        expect(throws<std::invalid_argument>([&] { builds::validate(c); }));
    };
    "CTest and Bazel tests report in JUnit and the Build Event Protocol"_test = [] {
        struct testcase {
            xml::attribute<std::string, "name"> name;
            xml::attribute<std::string, "classname"> classname;
            xml::element<std::optional<std::string>, "failure"> failure;
        };
        struct testsuite {
            xml::attribute<std::string, "name"> name;
            xml::elements<testcase, "testcase"> cases;
        };
        const testsuite typed{.name = {"typed"},
                              .cases = {{testcase{.name = {"x<y"}, .classname = {"a&b"}, .failure = {std::string{"failure < &"}}},
                                         testcase{.name = {"passes"}, .classname = {"m"}, .failure = {}}}}};
        const auto xml_text = xml::write<"testsuite">(typed);
        const auto parsed = xml::read<testsuite, "testsuite">(xml_text);
        expect(parsed.cases.value.size() == 2u && parsed.cases.value[0].failure.value == "failure < &" && !parsed.cases.value[1].failure.value);
        auto typed_report = builds::report_protocols::read("junit", xml_text);
        expect(typed_report.tests && typed_report.tests->total == 2 && typed_report.tests->failed_tests == std::vector<std::string>{"a&b.x<y"});

        auto c = fixture::cmake("build/cmake");
        auto p = builds::prepare(c, {.target = "test"});
        expect(p.steps.front().reports.empty() && p.steps.back().reports.size() == 1u) << "only the test step writes a report";

        auto ctest = builds::report_protocols::read("junit", R"(<?xml version="1.0" encoding="UTF-8"?>
<testsuite name="Linux-c++" tests="3" failures="1" disabled="0" skipped="1" hostname="" time="0" timestamp="2026-10-27T10:00:00">
	<testcase name="unit" classname="unit" time="0.01" status="run"><system-out>ok</system-out></testcase>
	<testcase name="gateway" classname="gateway" time="0.2" status="fail"><failure message="Failed"/><system-out>assert</system-out></testcase>
	<testcase name="network" classname="network" time="0" status="notrun"><skipped message="Disabled"/></testcase>
</testsuite>)");
        expect((ctest.tests.has_value()) >> fatal);
        expect(ctest.tests->total == 3 && ctest.tests->failed == 1 && ctest.tests->failed_tests == std::vector<std::string>{"gateway"});
        expect(ctest.tests->skipped == 1 && ctest.tests->skipped_tests == std::vector<std::string>{"network"})
            << "a case CTest did not run stays out of the failure list but is still counted as skipped";

        auto bazel = builds::report_protocols::read(
            "bep", R"({"id":{"started":{}},"started":{"uuid":"1"}})"
                   "\n"
                   R"({"id":{"testSummary":{"label":"//pkg:unit","configuration":{"id":"k8"}}},"testSummary":{"overallStatus":"PASSED","totalRunCount":1}})"
                   "\n"
                   R"({"id":{"testSummary":{"label":"//pkg:slow","configuration":{"id":"k8"}}},"testSummary":{"overallStatus":"TIMEOUT"}})"
                   "\n"
                   R"({"id":{"testSummary":{"label":"//pkg:flaky","configuration":{"id":"k8"}}},"testSummary":{"overallStatus":"FLAKY"}})"
                   "\n"
                   R"({"id":{"testSummary":{"label":"//pkg:broken","configuration":{"id":"k8"}}},"testSummary":{"totalRunCount":0}})"
                   "\n");
        expect((bazel.tests.has_value()) >> fatal);
        expect(bazel.tests->total == 4 && bazel.tests->failed == 2);
        expect(bazel.tests->failed_tests == std::vector<std::string>{"//pkg:slow", "//pkg:broken"});
        expect(bazel.tests->skipped == 0 && bazel.tests->skipped_tests.empty()) << "the build event protocol does not say a test was skipped";
        // pytest writes one testcase node per skip and per failure, so the same case can be named twice; the failure stands
        // whichever order the nodes come in, and both counts stay inside the total.
        auto repeated = builds::report_protocols::read(
            "junit",
            R"(<testsuite name="pytest"><testcase name="test_sum" classname="tests.test_a"><skipped type="pytest.skip" message="no fixture">no fixture</skipped></testcase>
<testcase name="test_sum" classname="tests.test_a"><failure/></testcase></testsuite>)");
        expect(repeated.tests->total == 1 && repeated.tests->failed == 1 && repeated.tests->failed_tests == std::vector<std::string>{"tests.test_a.test_sum"});
        expect(repeated.tests->skipped == 0 && repeated.tests->skipped_tests.empty()) << "a case that failed is not also counted as skipped";
        auto skipped_once = builds::report_protocols::read(
            "junit",
            R"(<testsuite name="pytest"><testcase name="test_env" classname="tests.test_a"><skipped type="pytest.skip" message="no fixture"/></testcase></testsuite>)");
        expect(skipped_once.tests->total == 1 && skipped_once.tests->skipped == 1 &&
               skipped_once.tests->skipped_tests == std::vector<std::string>{"tests.test_a.test_env"});
        auto suites = builds::report_protocols::read("junit", R"(<testsuites><testsuite name="unit"><testcase name="t" classname="m"/></testsuite>
<testsuite name="integration"><testcase name="t" classname="m"><failure/></testcase></testsuite></testsuites>)");
        expect(suites.tests->total == 2 && suites.tests->failed_tests == std::vector<std::string>{"m.t"}) << "cases of two suites stay apart";
        auto detailed =
            builds::report_protocols::read("junit", R"(<testsuite><testcase name="test_sum" classname="t"><failure message="assert 3 == 4">def test_sum():
&gt;       assert add(1, 2) == 4
E       assert 3 == 4

tests/t.py:5: AssertionError
</failure></testcase><testcase name="quiet"><failure/></testcase></testsuite>)");
        expect(detailed.tests->failure_details.size() == 1u >> fatal) << "a bare failure has no detail";
        expect(detailed.tests->failure_details.at("t.test_sum") ==
               "assert 3 == 4\ndef test_sum():\n>       assert add(1, 2) == 4\nE       assert 3 == 4\n\ntests/t.py:5: AssertionError");
        expect(throws([] { builds::report_protocols::read("junit", "<testsuite"); }));
    };
    "SARIF results resolve their URIs against the run's base URIs"_test = [] {
        auto gcc = builds::report_protocols::read("sarif", R"({"version":"2.1.0","runs":[{
"originalUriBaseIds":{"PWD":{"uri":"file:///work/my%20tree/"}},
"results":[{"ruleId":"error","level":"error","message":{"text":"no member named 'totl'"},
"locations":[{"physicalLocation":{"artifactLocation":{"uri":"summary.cpp","uriBaseId":"PWD"},"region":{"startLine":7,"startColumn":19}}}]},
{"level":"note","message":{"text":"declared here"},"locations":[{"physicalLocation":{"artifactLocation":{"uri":"file:///usr/include/x.h"}}}]},
{"level":"warning","ruleId":"-Wunused","message":{},"locations":[]}]}]})");
        expect((gcc.diagnostics.size() == 3u) >> fatal);
        auto& typo = gcc.diagnostics[0];
        expect(typo.file == "/work/my tree/summary.cpp" && typo.line == 7 && typo.column == 19 && typo.severity == "error");
        expect(typo.message == "no member named 'totl'");
        expect(gcc.diagnostics[1].file == "/usr/include/x.h" && gcc.diagnostics[1].severity == "note");
        expect(gcc.diagnostics[2].file.empty() && gcc.diagnostics[2].message == "-Wunused" && gcc.diagnostics[2].severity == "warning");
        expect(throws([] { builds::report_protocols::read("sarif", "{"); }));
    };
    "a worker reads the reports a step left, relative to the tree"_test = [] {
        test::scratch tmp{"build-reports"};
        auto c = fixture::cmake("build/cmake");
        auto& o = fixture::options<"cmake">(c.builders.at("main"));
        o.source_dir = "app";
        auto p = builds::prepare(c, {.target = "test"});
        auto step = p.steps.back();
        step.reports.push_back({"codequality", "lint.json"});
        step.reports.push_back({"junit", "gradle-results", true});
        auto local = builds::locate(step, tmp.dir / "tree", {}, 1, tmp.dir / "reports");
        test::spit(tmp.dir / "reports/ctest.xml", R"(<testsuite><testcase name="a" classname="a"><error message="crash"/></testcase></testsuite>)");
        test::spit(tmp.dir / "reports/lint.json",
                   R"([{"description":"F401: unused","check_name":"F401","severity":"major",)"
                   R"("location":{"path":"src/m.py","positions":{"begin":{"line":1,"column":8}}}},)"
                   R"({"description":"outside","severity":"minor","location":{"path":"../../elsewhere.py","lines":{"begin":3}}}])");
        auto found = builds::collect(local, tmp.dir / "reports", tmp.dir / "tree");
        expect((found.tests && found.diagnostics.size() == 2u) >> fatal);
        expect(found.tests->failed_tests == std::vector<std::string>{"a"});
        expect(found.diagnostics[0].file == "app/src/m.py" && found.diagnostics[0].column == 8 && found.diagnostics[0].severity == "error");
        expect(found.diagnostics[1].file == "../../elsewhere.py" && found.diagnostics[1].line == 3 && found.diagnostics[1].severity == "warning");
        test::spit(tmp.dir / "reports/ctest.xml", "not xml");
        std::filesystem::remove(tmp.dir / "reports/lint.json");
        found = builds::collect(local, tmp.dir / "reports", tmp.dir / "tree");
        expect((found.diagnostics.size() == 1u && !found.tests) >> fatal) << "a missing report adds no result";
        expect(found.diagnostics[0].message.starts_with("the junit report ctest.xml could not be read"));
        std::filesystem::remove(tmp.dir / "reports/ctest.xml");
        test::spit(tmp.dir / "reports/gradle-results/main.xml", R"(<testsuite><testcase name="main"/></testsuite>)");
        test::spit(tmp.dir / "reports/gradle-results/included.xml", R"(<testsuite><testcase name="included"><skipped/></testcase></testsuite>)");
        found = builds::collect(local, tmp.dir / "reports", tmp.dir / "tree");
        expect(found.diagnostics.empty() && found.tests && found.tests->total == 2 && found.tests->skipped == 1);
    };
    "a run configuration runs its target after its prerequisites with its own parameters"_test = [] {
        auto c = fixture::cmake("build/cmake", "cc");
        c.tasks["catalog"] = {.builder = "main", .operation = "catalog", .after = {"configure"}};
        c.runs["unit"] = {.target = "test",
                          .parameters = {.filter = "^unit$"},
                          .env = {{"MODE", "unit"}},
                          .limits = {.timeout_s = 20},
                          .before = {"catalog"},
                          .working_dir = "build/cmake"};
        builds::validate(c);
        const auto plan = builds::prepare(c, {.target = "unit"});
        std::vector<std::string> order;
        for (const auto& task : plan.tasks)
            order.push_back(task.name);
        expect(order == std::vector<std::string>{"configure", "catalog", "build", "test"}) << "the prerequisites come first";
        expect(plan.limits.timeout_s == 20u);
        const auto& test = plan.steps.back();
        expect(std::ranges::contains(test.argv, "^unit$") && plan.env.at("MODE") == "unit" && test.cwd == "build/cmake");
        const auto again = builds::prepare(c, {.target = "unit", .parameters = {.filter = "^other$"}});
        expect(std::ranges::contains(again.steps.back().argv, "^other$")) << "a request's parameters replace the run configuration's";

        auto clash = c;
        clash.runs["build"] = {.target = "test"};
        expect(throws<builds::name_conflict>([&] { builds::validate(clash); }));
        auto outside = c;
        outside.runs.at("unit").working_dir = "../elsewhere";
        expect(throws<std::invalid_argument>([&] { builds::validate(outside); }));
        auto nested = c;
        nested.runs["again"] = {.target = "unit"};
        expect(throws<std::invalid_argument>([&] { builds::validate(nested); })) << "a run configuration runs no other";
    };

    "CTest and the CMake code model list what a build can start"_test = [] {
        const auto suites = builds::report_protocols::read("ctest", R"({"kind":"ctestInfo","version":{"major":1,"minor":0},
            "tests":[{"name":"greets","command":["hello"]},{"name":"a.b","command":["hello","--fail"]}]})");
        expect((suites.runnables.has_value() && suites.runnables->size() == 2u) >> fatal);
        expect(suites.runnables->front() == builds::runnable{builds::runnable_kind::test_suite, "greets", ""});
        const auto target =
            builds::report_protocols::read("cmake_codemodel", R"({"name":"hello","type":"EXECUTABLE","artifacts":[{"path":"bin/hello"}],"sources":[]})");
        expect((target.runnables && target.runnables->size() == 1u) >> fatal);
        expect(target.runnables->front() == builds::runnable{builds::runnable_kind::executable, "hello", "bin/hello"});
        const auto library = builds::report_protocols::read("cmake_codemodel", R"({"name":"core","type":"STATIC_LIBRARY","artifacts":[{"path":"libcore.a"}]})");
        expect(!library.runnables || library.runnables->empty());

        auto c = fixture::cmake("build/cmake", "cc");
        c.tasks["run"] = {.builder = "main", .operation = "run", .after = {"build"}};
        c.runs["kept"] = {.target = "build"};
        const auto found = builds::runs_of(c, "catalog-missing", *suites.runnables);
        expect(found.empty()) << "an unknown task finds nothing";
        c.tasks["catalog"] = {.builder = "main", .operation = "catalog", .after = {"configure"}};
        std::vector<builds::runnable> listed{*suites.runnables};
        listed.push_back({builds::runnable_kind::executable, "hello", "build/cmake/hello"});
        listed.push_back({builds::runnable_kind::executable, "a.b", "build/cmake/ab"});
        listed.push_back({builds::runnable_kind::test_suite, "kept", ""});
        listed.push_back({builds::runnable_kind::test_suite, "has space", ""});
        const auto runs = builds::runs_of(c, "catalog", listed);
        expect(runs.size() == 3u && !runs.contains("kept") && !runs.contains("has space"));
        expect(runs.at("greets").target == "test" && runs.at("greets").parameters.filter == "^greets$");
        expect(runs.at("a.b").target == "test" && runs.at("a.b").parameters.filter == "^a\\.b$") << "a test suite keeps a shared name";
        expect(runs.at("hello").target == "run" && runs.at("hello").parameters.targets == std::vector<std::string>{"build/cmake/hello"});
        builds::adopt(c, runs);
        expect(c.runs.size() == 4u);
        builds::validate(c);
        const auto started = builds::prepare(c, {.target = "hello"});
        expect(started.steps.back().argv.front() == "${tree}/build/cmake/hello");
    };

    "a step's report is a plain file name of a known protocol"_test = [] {
        for (const auto& r : std::vector<builds::report>{{"junit", "../x.xml"}, {"junit", "a/b.xml"}, {"junit", ""}, {"tap", "t.tap"}}) {
            auto c = fixture::cmake("build/cmake");
            c.tasks.at("test").reports = {r};
            expect(throws<std::invalid_argument>([&] { builds::validate(c); })) << r.file;
        }
        auto c = fixture::cmake("build/cmake");
        c.tasks.at("test").reports = {{"junit", "ctest.xml"}};
        expect(throws<std::invalid_argument>([&] { builds::prepare(c, {.target = "test"}); })) << "a report the adapter already writes";
    };
};
} // namespace

auto main(int argc, const char** argv) -> int {
    boost::ut::suite<"build_model">{cases};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
