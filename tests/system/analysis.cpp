import std;
import launch;
import boost.ut;
import client;
import protocol;
import language;
import fixture;
import content;
import constants;
import engine;
import nodes;
import semantic;
import knowledge;
import tools;
import mnemonic;
import host;
import mcp;

namespace {
using namespace boost::ut;

// The arguments a call sends for `agent`: the plugin names the calling agent, and the service binds it to its handle.
auto with_agent(std::string args, const std::optional<std::string>& agent) -> std::string {
    if (!agent)
        return args;
    auto value = test::decode<json::value>(args);
    std::get<json::object>(value.get())["agent"] = *agent;
    return json::write(value);
}

// A batch of file changes against the revision it observed, through the project's source endpoint.
auto apply_changes(std::uint16_t port, const std::string& project, const std::optional<std::string>& observed, const std::string& operation,
                   const std::vector<tools::change>& changes) -> tools::source_operations::output {
    return test::decode<tools::source_operations::output>(
        test::worldline(port, project, "apply",
                        std::format(R"("observed":{},"operation_id":{},"changes":{})", json::write(observed), json::write(operation), json::write(changes))));
}

class semantic_flow {
    using input = tools::language_query::input;
    using output = tools::language_query::output;

public:
    explicit semantic_flow(std::uint16_t port, std::chrono::seconds timeout = test::request_timeout) : port_(port), timeout_(timeout) {}

    auto operator()(std::string args, bool prepare_first = true) -> std::string {
        auto request = test::decode<input>(args);
        std::optional<std::string> agent;
        if (const auto fields = test::decode<json::value>(args).to_object())
            if (auto named = fields->get("agent"))
                agent = json::from_value<std::string>(*named).value();
        auto action = request.action.value().value_or(semantic::tool_action{"diagnostics"}).str();
        if (action == "describe" || action == "plan" || action == "schema") {
            const auto project = request.project.value().value_or("app");
            const auto reply = test::request(port_, http::method::POST, "/api/v1/projects/" + project + "/analysis", args);
            test::require(reply.status == 200, reply.body);
            return reply.body;
        }
        const bool prepare = prepare_first && action != "impact";
        std::optional<tools::results> prepared;
        if (prepare) {
            tools::operation_call::input execute{.project = request.project.value().value_or(""),
                                                 .operation = "prepare_analysis",
                                                 .version = request.version.value(),
                                                 .analysis = tools::language_query::preparation{.configuration = request.configuration.value(),
                                                                                                .outputs = request.outputs,
                                                                                                .scope = request.scope,
                                                                                                .action = semantic::query_action{action},
                                                                                                .selector = request.selector.value(),
                                                                                                .include = request.include}};
            prepared = test::decode<tools::results>(call("execute", with_agent(test::args(execute), agent)));
            test::require(prepared->ok && prepared->analysis && !prepared->revision.empty(), "execute did not publish analysis for a source revision");
            request.version = prepared->revision;
            request.configuration = prepared->analysis->configuration;
        }
        auto out = test::decode<output>(query(action, request, agent));
        if (prepared) {
            out.analyzed = true;
            out.timings = prepared->analysis->timings;
            out.reused_units = prepared->analysis->reused_units;
        }
        return json::write(out);
    }

private:
    auto call(std::string name, std::string args) const -> std::string {
        try {
            return test::tool(port_, name, args, false, "sk_test", timeout_);
        } catch (const std::exception& error) {
            throw std::runtime_error(std::format("{} {} failed: {}", name, args, error.what()));
        }
    }

    auto query(std::string_view action, const input& request, const std::optional<std::string>& agent) const -> std::string {
        const auto name = action == "relations" || action == "references" ? "symbol_relations"
                          : action == "diagnostics" || action == "impact" ? "symbol_check"
                                                                          : "symbol_inspect";
        return call(name, with_agent(json::write(request), agent));
    }

    std::uint16_t port_;
    std::chrono::seconds timeout_;
};

struct publication_selection {
    std::string worldline, version, configuration, environment;

    semantic::snapshot_vector snapshots;
    std::set<std::string> owners;

    explicit publication_selection(const tools::language_query::output& out)
        : worldline(out.worldline), version(out.version.value()), configuration(out.configuration), environment(out.environment.value()),
          snapshots(out.snapshots) {
        for (const auto& symbol : out.symbols)
            owners.insert(symbol.ownership.owner_unit);
        for (const auto& relation : out.relations)
            owners.insert(relation.ownership.owner_unit);
    }
    publication_selection() = default;

    auto load(semantic::store& store, nodes::local_node& source) const -> std::shared_ptr<const semantic::indexed_view> {
        const auto pin = source.call({.action = "head", .worldline = worldline, .revision = version});
        const auto effective = store.resolve_identifier("env", environment).value();
        std::set<semantic::unit_id> units;
        for (const auto& name : owners)
            units.insert(store.resolve_identifier("unit", name).value());
        for (const auto& id : store.prepared("app", worldline, pin.version, configuration, effective)) {
            const auto view = store.describe(id);
            if (view.snapshots.size() == snapshots.size() &&
                std::ranges::all_of(snapshots,
                                    [&](const auto& expected) {
                                        const auto at = std::ranges::find(view.snapshots, expected.project, &semantic::snapshot::project);
                                        return at != view.snapshots.end() && at->worldline == expected.worldline &&
                                               at->snapshot == store.resolve_identifier("snap", expected.snapshot).value();
                                    }) &&
                std::ranges::all_of(units, [&](const auto& unit) { return view.units.contains(unit); }))
                return store.load(id);
        }
        throw std::runtime_error("No publication retained for " + configuration + " at " + worldline + version);
    }
};

auto start_source(const std::filesystem::path& root, std::uint16_t port) {
    std::vector<std::string> args{"--port", std::to_string(port), "--storage", (root / "source").string()};
    auto process = std::make_unique<test::child>(test::source_command(SERVICE_EXECUTABLE, root, std::move(args)));
    test::eventually([&] {
        test::require(!process->finished(), process->output());
        return process->output().contains("source: internal file service");
    });
    test::ready(*process, port);
    return process;
}

void managed_flow(bool kotlin) {
    test::scratch tmp{kotlin ? "gateway-kotlin-jni" : "gateway-fsharp-pinvoke"};
    const auto source_port = test::port(), port = test::port();
    auto source = start_source(tmp.dir, source_port);
    auto doc = test::document(tmp.dir, port, source_port);
    auto& settings = doc.projects.at("app");
    settings.configurations.clear();
    const auto compiled = tmp.dir / "compiled";
    const auto configured = tmp.dir / "configured";
    const auto gradle_processes = tmp.dir / "gradle-processes";
    const auto ran = tmp.dir / "ran";
    builds::configuration build;
    const std::string managed_artifact = kotlin ? "build/libs/managed-e2e.jar" : "bin/Debug/net10.0/Library.dll";
    if (kotlin) {
        build.builders["managed"] = builds::with<"gradle">{.options = {.model_dir = "build/model",
                                                                       .compile_tasks = {"jar"},
                                                                       .test_tasks = {"run"},
                                                                       .artifacts = {{"binary", {"jvm_artifact", managed_artifact}}},
                                                                       .model_source_dirs = {{"src/main/kotlin", "library/src/main/kotlin"}}}};
        build.tasks["prepare"] = {.builder = "managed", .operation = "prepare"};
        build.tasks["model"] = {.builder = "managed", .operation = "model", .inputs = {{"dependencies", {"prepare", "dependencies"}}}};
        build.tasks["compile"] = {.builder = "managed", .operation = "compile", .inputs = {{"dependencies", {"prepare", "dependencies"}}}};
    } else {
        build.builders["managed"] = builds::with<"msbuild">{
            .options = {.model_dir = "build/model",
                        .projects = {"Library.fsproj"},
                        .artifacts = {{"binary", {"clr_artifact", managed_artifact}}, {"symbols", {"portable_pdb", "bin/Debug/net10.0/Library.pdb"}}}}};
        build.tasks["prepare"] = {.builder = "managed", .operation = "restore"};
        build.tasks["model"] = {.builder = "managed", .operation = "model", .inputs = {{"assets", {"prepare", "assets"}}}};
        build.tasks["compile"] = {.builder = "managed", .operation = "compile", .inputs = {{"assets", {"prepare", "assets"}}}};
    }
    builds::config<"command"> commands;
    commands.operations["native"] = {.argv = {"cxx", "-shared", "-fPIC", "-g", "native.cpp", "-o", "libnative.so"},
                                     .outputs = {{"binary", {"native-artifact", "libnative.so"}}}};
    if (!kotlin)
        commands.operations["test"] = {.argv = {"dotnet", "fsi", "--exec", "check.fsx"}, .env = {{"LD_LIBRARY_PATH", "${tree}"}}};
    build.builders["commands"] = builds::with<"command">{.options = commands};
    build.tasks["native"] = {.builder = "commands", .operation = "native"};
    build.tasks["test"] = {.builder = kotlin ? "managed" : "commands", .operation = "test", .after = {"compile", "native"}};
    build.operations = {{"build", {.tasks = {"compile", "native"}, .receiver = "compile"}}};
    settings.default_configurations = {"managed"};
    language::analysis profile;
    profile.stages["source"] = {.server = kotlin ? language::provider{language::with<"kotlin">{}} : language::provider{language::with<"fsharp">{}},
                                .build_configuration = "managed",
                                .inputs = {{"project_model", {language::build_input{"model", "model"}}}}};
    if (kotlin) {
        auto registration = language::describe_provider(profile.stages.at("source").server);
        registration.id = "configured-kotlin";
        profile.stages["source"].server =
            language::with<"external">{.options = {.registration = std::move(registration),
                                                   .documents = {{"kt", "kotlin"}, {"java", "java"}},
                                                   .argv = {"java", "-jar", "${tool:fughetta-jvm}", "--adapter", "${tool:fughetta-kotlin}"},
                                                   .tools = {"fughetta-jvm", "fughetta-kotlin"},
                                                   .env = {},
                                                   .initialization = {}}};
    }
    profile.stages["managed"] = {
        .server = kotlin ? language::provider{language::with<"jvm-artifact">{.options = {.module = "managed"}}}
                         : language::provider{language::with<"clr-artifact">{.options = {.module = "managed", .env = {}}}},
        .build_configuration = "managed",
        .inputs = {{"artifact", {language::build_input{"compile", "binary"}}}, {"source_facts", {language::reference{"source", "facts"}}}}};
    if (!kotlin)
        profile.stages["managed"].inputs["symbols"] = {language::build_input{"compile", "symbols"}};
    profile.stages["binding"] = {.server = kotlin ? language::provider{language::with<"jni">{.options = {{{"managed", {"native"}}}}}}
                                                  : language::provider{language::with<"pinvoke">{.options = {{{"native", "native"}}}}},
                                 .build_configuration = "managed",
                                 .inputs = {{"managed", {language::reference{"managed", "facts"}}},
                                            {"native", {language::project_input{"native-lib", "native", "exports", std::nullopt}}}}};
    profile.outputs = {{"source", {{"source", "facts"}}}, {"linked", {{"source", "facts"}, {"managed", "facts"}, {"binding", "facts"}}}};
    settings.configurations["managed"] = pipeline::compose(build, profile);
    builds::configuration native_build;
    builds::config<"command"> native_commands;
    native_commands.operations["build"] = commands.operations.at("native");
    native_build.builders["native"] = builds::with<"command">{.options = native_commands};
    native_build.tasks["build"] = {.builder = "native", .operation = "build"};
    config::settings native_settings;
    native_settings.default_configurations = {"native"};
    auto native_profile = fixture::profile(language::stage{.server = language::with<"native-artifact">{.options = {.module = "native"}},
                                                           .build_configuration = "native",
                                                           .inputs = {{"artifact", {language::build_input{"build", "binary"}}}}});
    native_profile.outputs = {{"exports", {{"analysis", "facts"}}}};
    native_settings.configurations["native"] = pipeline::compose(native_build, native_profile);
    doc.projects["native-lib"] = std::move(native_settings);
    test::spit(tmp.dir / "config.json", json::write(doc));
    test::child gateway{test::gateway_command(SERVICE_EXECUTABLE, tmp.dir, {"config.json"})};
    test::ready(gateway, port);
    config::worker worker_config;
    worker_config.gateway = std::format("127.0.0.1:{}", doc.server.worker_port);
    worker_config.name = kotlin ? "kotlin-jni" : "fsharp-pinvoke";
    worker_config.work_root = (tmp.dir / "worker").string();
    worker_config.parallel = 2;
    worker_config.tools["cxx"] = host::environment_value("TEST_CXX").value();
    worker_config.tools["fughetta-llvm"] = host::environment_value("TEST_LLVM_HOST").value();
    worker_config.env["TMPDIR"] = (tmp.dir / "temp").string();
    worker_config.env["JAVA_TOOL_OPTIONS"] =
        "-Djava.io.tmpdir=" + (tmp.dir / "temp").string() + " -Dkotlin.daemon.options=runFilesPath=" + (tmp.dir / "daemon").string();
    std::filesystem::create_directories(tmp.dir / "temp");
    // Reuse downloaded modules when available. The prepare task also works with a fresh Gradle home.
    const auto gradle_home = tmp.dir / "gradle";
    worker_config.env["GRADLE_USER_HOME"] = gradle_home.string();
    std::filesystem::create_directories(gradle_home);
    if (const auto cache = host::environment_value("TEST_GRADLE_MODULES"); kotlin && cache && std::filesystem::is_directory(*cache)) {
        const auto modules = gradle_home / "caches" / "modules-2";
        std::filesystem::create_directories(modules);
        for (const auto& entry : std::filesystem::directory_iterator(*cache))
            if (entry.path().extension() != ".lock" && entry.path().filename() != "gc.properties")
                std::filesystem::copy(entry.path(), modules / entry.path().filename(), std::filesystem::copy_options::recursive);
    }
    const auto sdk_root = std::filesystem::path{host::environment_value(kotlin ? "TEST_JDK" : "TEST_DOTNET").value()};
    const auto sdk = kotlin ? sdk_root : std::filesystem::canonical(sdk_root).parent_path();
    test::spit(tmp.dir / "sdk.json", kotlin ? "{\"sdk\":\"jdk\"}" : "{\"sdk\":\"dotnet\"}");
    worker_config.sdk_manifests[kotlin ? "sdk/java" : "sdk/dotnet"] = {.manifest = (tmp.dir / "sdk.json").string(), .roots = {sdk.string()}};
    if (kotlin) {
        worker_config.env["FUGHETTA_TEST_JAVA_HOME"] = sdk.string();
        worker_config.tools["java"] = host::environment_value("TEST_JAVA").value();
        worker_config.tools["gradle"] = host::environment_value("TEST_GRADLE").value();
        worker_config.tools["fughetta-jvm"] = host::environment_value("TEST_JVM_HOST").value();
        worker_config.tools["fughetta-kotlin"] = host::environment_value("TEST_KOTLIN_ADAPTER").value();
        worker_config.tools["fughetta-gradle-model"] = host::environment_value("TEST_GRADLE_MODEL").value();
    } else {
        worker_config.tools["dotnet"] = host::environment_value("TEST_DOTNET").value();
        worker_config.tools["fughetta-clr"] = host::environment_value("TEST_CLR_HOST").value();
        worker_config.tools["fughetta-fsharp"] = host::environment_value("TEST_FSHARP_ADAPTER").value();
        worker_config.tools["fughetta-msbuild-model"] = host::environment_value("TEST_MSBUILD_MODEL").value();
    }
    struct worker_status {
        std::string name;
        bool online;
    };
    auto online_workers = [&] { return test::decode<std::vector<worker_status>>(test::request(port, http::method::GET, "/api/v1/workers").body); };
    auto start_worker = [&] {
        test::spit(tmp.dir / "worker.json", json::write(worker_config));
        auto command = test::worker_command(SERVICE_EXECUTABLE, tmp.dir, {"worker.json"});
        if (kotlin) {
            command.env = host::environment();
            command.env->erase("JAVA_HOME");
        }
        auto process = std::make_unique<test::child>(std::move(command));
        test::eventually(
            [&] {
                test::require(!process->finished(), process->output());
                return std::ranges::any_of(online_workers(), [&](const auto& current) { return current.online && current.name == worker_config.name; });
            },
            std::chrono::seconds{60});
        return process;
    };
    auto worker = start_worker();
    std::map<std::string, std::string, std::less<>> files;
    files["native.cpp"] = "extern \"C\" int native_twice(int input) { return input * 2; }\n"
                          "extern \"C\" int Java_sample_Bridge_nativeTwice(void*, void*, int input) { return native_twice(input); }\n";
    const std::string path = kotlin ? "src/main/kotlin/Main.kt" : "Library.fs";
    if (kotlin) {
        files["settings.gradle"] = "pluginManagement { repositories { mavenCentral(); gradlePluginPortal() } }\n"
                                   "rootProject.name = 'managed-e2e'\ninclude 'library'\n";
        files["gradle.properties"] = "org.gradle.java.installations.fromEnv=FUGHETTA_TEST_JAVA_HOME\n"
                                     "org.gradle.java.installations.auto-detect=false\norg.gradle.java.installations.auto-download=false\n";
        files["build.gradle"] = "plugins { id 'org.jetbrains.kotlin.jvm' version '2.4.21'; id 'application' }\n"
                                "repositories { mavenCentral() }\nkotlin { jvmToolchain(25) }\n"
                                "subprojects { apply plugin: 'org.jetbrains.kotlin.jvm'; repositories { mavenCentral() }; kotlin { jvmToolchain(25) } }\n"
                                "dependencies { implementation project(':library') }\n"
                                "application { mainClass = 'sample.MainKt'; applicationDefaultJvmArgs = ['-Djava.library.path=' + projectDir] }\n"
                                "gradle.projectsEvaluated { new File(" +
                                json::write(configured.string()) + ").append('configure\\n'); new File(" + json::write(gradle_processes.string()) +
                                ").append(ProcessHandle.current().pid().toString() + '\\n') }\n"
                                "tasks.named('compileKotlin') { doLast { new File(" +
                                json::write(compiled.string()) + ").append('compile\\n') } }\n";
        files[path] = "package sample\nimport dependency.scale\nimport dependency.adjust\nimport dependency.choose\n"
                      "fun fromLibrary() = choose(adjust(scale(3)))\nobject Bridge {\n    external fun nativeTwice(input: Int): Int\n"
                      "    fun run(input: Int) = input * 2 + nativeTwice(input)\n}\n"
                      "fun inferred(values: List<Int>): Int {\n    val first = values.first()\n    var total = 0\n"
                      "    for (value in values) total = total + value\n    val pair = first to total\n"
                      "    return listOf(first, pair.second).maxOf { it }\n}\n"
                      "fun main() { System.loadLibrary(\"native\"); check(Bridge.run(3) == 12); java.io.File(" +
                      json::write(ran.string()) + ").appendText(\"run\\n\") }\n";
        files["library/src/main/kotlin/Library.kt"] = "package dependency\n"
                                                      "fun scale(input: Int): Int = input * 2\n"
                                                      "inline fun adjust(input: Int): Int = input + 1\n"
                                                      "fun choose(value: Any): Any = value\n";
    } else {
        files["Library.fsproj"] =
            "<Project "
            "Sdk=\"Microsoft.NET.Sdk\"><PropertyGroup><TargetFramework>net10.0</TargetFramework><DebugType>portable</DebugType><Optimize>false</Optimize></"
            "PropertyGroup>"
            "<ItemGroup><Compile Include=\"Shared.fs\"/><Compile Include=\"Library.fs\"/></ItemGroup><Target Name=\"RecordCompilation\" "
            "AfterTargets=\"CoreCompile\" Condition=\"'$(DesignTimeBuild)' != 'true' and '$(SkipCompilerExecution)' != 'true'\"><WriteLinesToFile File=\"" +
            compiled.string() + "\" Lines=\"compile\" Overwrite=\"false\"/></Target></Project>";
        files["Shared.fs"] = "namespace Sample\nmodule Shared =\n    let separateFile = 17\n";
        files[path] = "namespace Sample\nopen System.Runtime.InteropServices\nmodule Library =\n"
                      "    [<DllImport(\"native\", EntryPoint=\"native_twice\", CallingConvention=CallingConvention.Cdecl)>]\n"
                      "    extern int Native(int input)\n    let run input = input * 2 + Native input\n"
                      "    let inferred (values: int list) =\n        let first = List.head values\n        let (named: int) = first\n"
                      "        let total = named + 1\n        List.map string values, total\n"
                      "    type Ticket = { Number: int }\n"
                      "    let issueTicket number = Some { Number = number }\n"
                      "    let readTicket (ticket: Ticket) offset = ticket.Number + offset\n";
        files["check.fsx"] = "#r \"bin/Debug/net10.0/Library.dll\"\n"
                             "if Sample.Library.run 3 <> 12 then failwith \"wrong native result\"\nSystem.IO.File.AppendAllText(" +
                             json::write(ran.string()) + ", \"run\\n\")\n";
    }
    std::vector<tools::change> creations;
    for (const auto& [name, text] : files)
        creations.push_back({.kind = "create", .path = name, .text = text});
    auto created = apply_changes(port, "app", test::source_version(port, "app"), "create-managed", creations);
    const auto native_version = apply_changes(port, "native-lib", test::source_version(port, "native-lib"), "create-native-project",
                                              {{.kind = "create", .path = "native.cpp", .text = files.at("native.cpp")}})
                                    .version;
    const auto analysis_timeout = std::chrono::seconds{language::timeout(builds::limits{})};
    semantic_flow analysis{port, analysis_timeout};
    auto agent = [&](const std::string& name, const std::string& args) { return test::tool(port, name, args, false, "sk_test", analysis_timeout); };
    auto query = [&](std::string output, std::optional<std::string> session = {}) {
        return test::decode<tools::language_query::output>(
            analysis(with_agent(json::write(tools::language_query::input{.project = "app",
                                                                         .configuration = "managed",
                                                                         .action = std::string{"symbols"},
                                                                         .outputs = std::vector<std::string>{output},
                                                                         .include = std::vector<std::string>{"declarations"}}),
                                session)));
    };
    auto timing = [&](std::string_view phase, const tools::language_query::output& result) {
        std::cerr << (kotlin ? "Kotlin" : "F#") << " managed flow " << phase << ": " << json::write(result.timings) << "; reused_units=" << result.reused_units
                  << '\n';
    };
    if (kotlin) {
        const auto registered = test::decode<tools::language_query::output>(analysis(json::write(
            tools::language_query::input{.project = "app", .configuration = "managed", .action = std::string{"describe"}, .provider = "configured-kotlin"})));
        test::require(registered.providers && registered.providers->size() == 1 && registered.providers->front().id == "configured-kotlin" &&
                          registered.providers->front().adapter == language::adapter_kind::helper,
                      "configured helper registration was not described");
    }
    if (!kotlin) {
        const auto focused = test::decode<tools::language_query::output>(
            analysis(json::write(tools::language_query::input{.project = "app",
                                                              .configuration = "managed",
                                                              .action = std::string{"symbols"},
                                                              .scope = tools::language_query::scope_filter{.files = std::vector<std::string>{path}},
                                                              .outputs = std::vector<std::string>{"source"},
                                                              .include = std::vector<std::string>{"declarations"}})));
        test::require(!focused.items.empty() && !std::ranges::any_of(focused.items, [](const auto& item) { return item.name == "separateFile"; }),
                      "F# file demand exported an unrelated file");
        expect(!std::filesystem::exists(compiled)) << "file demand keeps final compilation deferred";
    }
    auto source_only = query("source");
    if (!kotlin)
        test::require(std::ranges::any_of(source_only.items, [](const auto& item) { return item.name == "separateFile"; }),
                      "project demand reused incomplete file-only F# records");
    timing("source", source_only);
    test::require(source_only.version.has_value() && source_only.analyzed && !source_only.items.empty(), "managed source query produced no view");
    const semantic::selection read_ticket{.name = semantic::named{.text = "readTicket"}};
    auto check_ticket_surface = [](const auto& result) {
        const auto callable = std::ranges::find(result.items, "readTicket", &semantic::item::name);
        test::require(callable != result.items.end() && callable->type_id, "F# inspect lost the selected callable");
        const auto signature = std::ranges::find(result.types, *callable->type_id, &semantic::records::type::id);
        test::require(signature != result.types.end() && signature->kind == "fsharp:curried_signature" && signature->parameter_groups.size() == 2 &&
                          std::ranges::contains(result.symbols, "Number", &semantic::records::symbol::name) &&
                          std::ranges::contains(result.producers, "issueTicket", &semantic::records::symbol::name),
                      "F# inspect did not expand the curried signature and its option-wrapped producer");
    };
    if (!kotlin) {
        check_ticket_surface(
            test::decode<tools::language_query::output>(analysis(json::write(tools::language_query::input{.project = "app",
                                                                                                          .version = source_only.version,
                                                                                                          .configuration = "managed",
                                                                                                          .action = std::string{"inspect"},
                                                                                                          .selector = read_ticket,
                                                                                                          .outputs = std::vector<std::string>{"source"}}),
                                                                 false)));
        const auto ticket = test::decode<tools::language_query::output>(
            analysis(json::write(tools::language_query::input{
                         .project = "app",
                         .version = source_only.version,
                         .configuration = "managed",
                         .action = std::string{"inspect"},
                         .selector = semantic::selection{.name = semantic::named{.text = "Ticket", .kind = semantic::symbol_kind{"type"}}},
                         .outputs = std::vector<std::string>{"source"},
                         .include = std::vector<std::string>{"consumers"}}),
                     false));
        test::require(ticket.items.size() == 1 && ticket.items.front().kind == "fsharp:record" &&
                          std::ranges::contains(ticket.consumers, "readTicket", &semantic::records::symbol::name),
                      "F# record lost its published kind or curried consumer in a type query");
    }
    expect(!std::filesystem::exists(compiled)) << "source-only output must prepare the model without final compilation";
    if (kotlin)
        expect(test::slurp(configured) == "configure\n") << "the declared prepare and model tasks share one Gradle build evaluation";
    const auto imported = std::ranges::find_if(
        source_only.items, [&](const auto& item) { return item.name == (kotlin ? "nativeTwice" : "Native") && item.domain == (kotlin ? "kotlin" : "fsharp"); });
    test::require(imported != source_only.items.end(), "source view has no managed native declaration");
    const auto inferred = test::decode<tools::language_query::output>(
        analysis(json::write(tools::language_query::input{.project = "app",
                                                          .configuration = "managed",
                                                          .action = std::string{"inspect"},
                                                          .selector = semantic::selection{.name = semantic::named{"inferred"}},
                                                          .outputs = std::vector<std::string>{"source"}})));
    const auto spelled = inferred.typed_ranges |
                         std::views::transform([&](const auto& row) { return files.at(path).substr(row.range.begin, row.range.end - row.range.begin); }) |
                         std::ranges::to<std::set<std::string, std::less<>>>();
    const std::set<std::string, std::less<>> expected =
        kotlin ? std::set<std::string, std::less<>>{"first", "total", "value", "pair", "first()", "first to total", "it"}
               : std::set<std::string, std::less<>>{"first", "total", "List.head values", "List.map string values"};
    expect(std::ranges::includes(spelled, expected) && !spelled.contains("named") &&
           std::ranges::none_of(spelled, [](const std::string& text) { return text.contains('+'); }))
        << "typed ranges cover only unwritten types: " << json::write(spelled);
    if (kotlin)
        test::require(std::ranges::any_of(
                          source_only.symbols,
                          [&](const auto& symbol) { return symbol.id == imported->symbol_id && symbol.ownership.origin.provider == "configured-kotlin"; }),
                      "helper records lost the registered provider identity");
    for (const auto& action : {"definitions", "references"}) {
        const auto selected = test::decode<tools::language_query::output>(analysis(
            json::write(tools::language_query::input{.project = "app",
                                                     .configuration = "managed",
                                                     .action = std::string{action},
                                                     .selector = semantic::selection{.entity = semantic::entity{imported->symbol_id, imported->context}},
                                                     .outputs = std::vector<std::string>{"source"}})));
        test::require(!selected.items.empty(), "managed source lookup lost its selected declaration");
        if (std::string_view{action} == "references")
            test::require(!selected.references.empty(), "managed source reference query produced no caller");
        else
            test::require(!selected.items.front().definitions.empty(), "managed source definition query produced no source location");
    }
    expect(!std::filesystem::exists(compiled)) << "source definitions and references keep final compilation deferred";
    const auto linked = query("linked");
    test::require(linked.status == "complete" && semantic::snapshot_for(linked.snapshots, "native-lib").version == *native_version,
                  "the prepared graph did not pin its native dependency");
    const auto read_linked = [&] {
        return test::decode<tools::language_query::output>(analysis(json::write(tools::language_query::input{.project = "app",
                                                                                                             .version = linked.version,
                                                                                                             .configuration = "managed",
                                                                                                             .action = std::string{"symbols"},
                                                                                                             .outputs = std::vector<std::string>{"linked"}}),
                                                                    false));
    };
    auto changed_native_text = files.at("native.cpp");
    changed_native_text.replace(changed_native_text.find("input * 2"), 9, "input * 3");
    const auto native_edited =
        apply_changes(port, "native-lib", native_version, "change-native-dependency", {{.kind = "write", .path = "native.cpp", .text = changed_native_text}});
    const auto refreshed_link = query("linked");
    test::require(refreshed_link.status == "complete" && refreshed_link.version == linked.version &&
                      semantic::snapshot_for(refreshed_link.snapshots, "native-lib").version == *native_edited.version,
                  "a fresh graph did not select the native project's updated snapshot");
    const auto retained_link = read_linked();
    expect(semantic::snapshot_for(retained_link.snapshots, "native-lib").version == *native_edited.version)
        << "the same source revision finds analysis for the newly selected dependency snapshot";
    timing("linked", linked);
    test::require(linked.version.has_value() && std::filesystem::exists(compiled), "linked output did not run the configured managed compilation");
    const std::string entry = kotlin ? "Java_sample_Bridge_nativeTwice" : "native_twice";
    const auto native = std::ranges::find_if(linked.items, [&](const auto& item) { return item.domain == "native" && item.name == entry; });
    test::require(native != linked.items.end(), "linked view has no native export");
    auto related = test::decode<tools::language_query::output>(
        analysis(json::write(tools::language_query::input{.project = "app",
                                                          .version = linked.version,
                                                          .configuration = "managed",
                                                          .action = std::string{"relations"},
                                                          .selector = semantic::selection{.entity = semantic::entity{native->symbol_id, native->context}},
                                                          .outputs = std::vector<std::string>{"linked"},
                                                          .direction = "both",
                                                          .depth = 5}),
                 false));
    test::require(std::ranges::any_of(related.relations, [](const auto& relation) { return relation.kind == "binds"; }),
                  "native declaration has no managed binding in the prepared graph");
    const std::string editor = "managed-editor";
    auto edited_text = files.at(path);
    edited_text.replace(edited_text.find("input * 2"), 9, "input * 3");
    if (kotlin)
        edited_text.replace(edited_text.find("== 12"), 5, "== 15");
    std::vector<tools::change> edit{{.kind = "write", .path = path, .text = edited_text}};
    // F#'s test script follows the edited program's expected result in the
    // same observed source mutation.
    if (!kotlin) {
        auto script = files.at("check.fsx");
        script.replace(script.find("<> 12"), 5, "<> 15");
        edit.push_back({.kind = "write", .path = "check.fsx", .text = script});
    }
    const auto edited = apply_changes(port, "app", created.version, "change-managed", edit);
    const auto before_compile = test::slurp(compiled);
    const auto before_configuration = kotlin ? test::slurp(configured) : "";
    auto updated_source = query("source", editor);
    timing("edited source", updated_source);
    if (kotlin)
        expect(test::slurp(configured) == before_configuration && updated_source.timings.preparation_seconds == 0.0)
            << "a source content edit reuses the prepared model while analyzing the new snapshot";
    expect(updated_source.version == edited.version && updated_source.version != source_only.version && test::slurp(compiled) == before_compile)
        << "editing and rechecking source keeps compilation deferred";
    auto updated = query("linked", editor);
    timing("edited linked", updated);
    expect(updated.version == edited.version && updated.version != linked.version && test::slurp(compiled) != before_compile);
    const auto report =
        test::decode<tools::language_query::output>(analysis(json::write(tools::language_query::input{.project = "app",
                                                                                                      .configuration = "managed",
                                                                                                      .action = std::string{"impact"},
                                                                                                      .from = linked.version,
                                                                                                      .to = updated.version,
                                                                                                      .outputs = std::vector<std::string>{"linked"},
                                                                                                      .export_all = true})));
    test::require(report.artifact.has_value(), "impact comparison did not return its report");
    struct report_part {
        std::uint64_t offset, total;
        std::string data_base64;
    };
    std::string bytes;
    while (bytes.size() < report.artifact->size) {
        const auto download = test::request(port, http::method::GET, report.artifact->download + "?offset=" + std::to_string(bytes.size()));
        test::require(download.status == 200, "impact report download failed");
        const auto part = test::decode<report_part>(download.body);
        const auto decoded = tools::lines::unbase64(part.data_base64);
        test::require(part.total == report.artifact->size && part.offset == bytes.size() && !decoded.empty() && decoded.size() <= part.total - part.offset,
                      "impact report download returned an invalid range");
        bytes += decoded;
    }
    const auto compared = test::decode<tools::language_query::output>(bytes);
    expect(compared.comparison.has_value() && !compared.comparison->reanalysis.empty());
    const auto pinned = [&](std::string operation) {
        return "{\"project\":\"app\",\"operation\":" + json::write(operation) + ",\"configurations\":[\"managed\"],\"version\":" + json::write(edited.version) +
               "}";
    };
    const auto built = test::decode<tools::results>(agent("execute", pinned("build")));
    const auto tester_before = kotlin ? test::slurp(gradle_processes) : std::string{};
    const auto tested = test::decode<tools::results>(agent("execute", pinned("test")));
    expect(built.ok && tested.ok && tested.revision == *edited.version && std::filesystem::exists(ran)) << json::write(std::tie(built, tested));
    if (kotlin) {
        const auto builds = test::slurp(gradle_processes);
        const auto delimiter = builds.find('\n');
        test::require(delimiter != std::string::npos && builds.size() > tester_before.size() &&
                          std::ranges::all_of(std::views::split(std::string_view{builds}.substr(0, builds.size() - 1), '\n'),
                                              [&](auto pid) { return std::ranges::equal(pid, std::string_view{builds}.substr(0, delimiter)); }),
                      "Gradle model export, linked builds and JNI execution did not share the slot's daemon across snapshots");
        const auto& result = tested.results.at(0);
        const auto step = std::ranges::find(result.steps, "test", &tools::step_result::name);
        test::require(step != result.steps.end(), "Kotlin JNI execution has no test step timing");
        std::println(std::cerr, "Kotlin managed flow JNI test: step_seconds={:.6f}, worker_seconds={:.6f}", step->seconds, result.seconds);
    }
    struct persisted_reuse {
        semantic::unit_id consumer, producer{};
        publication_selection initial, before, body_only{}, inlined{}, overload{}, previous{}, returned{};
    };
    std::optional<persisted_reuse> persistence;
    if (kotlin) {
        const auto consumer = std::ranges::find(updated_source.symbols, "fromLibrary", &semantic::records::symbol::name);
        test::require(consumer != updated_source.symbols.end(), "source module has no cross-module consumer");
        persistence = persisted_reuse{
            .consumer = consumer->ownership.owner_unit, .initial = publication_selection{source_only}, .before = publication_selection{updated_source}};
        const std::string library_path = "library/src/main/kotlin/Library.kt";
        const std::string library_editor = "library-editor";
        auto version = edited.version;
        auto write_library = [&](std::string text, const std::string& operation) {
            version = apply_changes(port, "app", version, operation, {{.kind = "write", .path = library_path, .text = std::move(text)}}).version;
        };
        auto read_source = [&] {
            return test::decode<tools::language_query::output>(
                analysis(with_agent(json::write(tools::language_query::input{.project = "app",
                                                                             .configuration = "managed",
                                                                             .action = std::string{"symbols"},
                                                                             .outputs = std::vector<std::string>{"source"},
                                                                             .include = std::vector<std::string>{"declarations", "type"}}),
                                    library_editor)));
        };
        auto body_text = files.at(library_path);
        body_text.replace(body_text.find("input * 2"), 9, "input + input");
        write_library(body_text, "body-only-library-edit");
        test::require(worker->stop() == 0, "first managed worker did not stop");
        test::eventually([&] { return std::ranges::none_of(online_workers(), [](const auto& current) { return current.online; }); });
        worker_config.name = "kotlin-jni-cold";
        worker_config.work_root = (tmp.dir / "other-worker").string();
        worker = start_worker();
        const auto body_only = read_source();
        timing("cold worker body-only dependency edit", body_only);
        test::require(body_only.analyzed && body_only.version == version && body_only.version != updated_source.version && body_only.reused_units > 0,
                      "cold worker did not reuse a persisted source contribution after a body-only dependency edit");
        persistence->body_only = publication_selection{body_only};
        auto filtered_reanalysis = [&](const tools::language_query::output& before, const tools::language_query::output& after, const std::string& name,
                                       semantic::dependency_kind kind) {
            const auto producer = std::ranges::find(before.symbols, name, &semantic::records::symbol::name);
            test::require(producer != before.symbols.end(), "comparison has no selected dependency producer");
            persistence->producer = producer->ownership.owner_unit;
            const auto filtered = test::decode<tools::language_query::output>(analysis(
                json::write(tools::language_query::input{.project = "app",
                                                         .configuration = "managed",
                                                         .action = std::string{"impact"},
                                                         .selector = semantic::selection{.entity = semantic::entity{producer->id, producer->ownership.context}},
                                                         .from = before.version,
                                                         .to = after.version,
                                                         .outputs = std::vector<std::string>{"source"}})));
            test::require(filtered.comparison.has_value(), "producer-filtered impact returned no comparison");
            const auto changed = std::ranges::find(filtered.comparison->reanalysis, persistence->consumer, &semantic::reanalysis_change::id);
            test::require(changed != filtered.comparison->reanalysis.end(), "producer-filtered impact lost its semantic consumer");
            test::require(std::ranges::any_of(changed->dependencies,
                                              [&](const auto& dependency) {
                                                  return dependency.read.kind == kind && !dependency.read.producer && dependency.read.channel &&
                                                         std::ranges::contains(dependency.read.producers, producer->ownership.owner_unit) &&
                                                         std::ranges::contains(dependency.producers, producer->ownership.owner_unit);
                                              }),
                          "compiler observation did not retain the producer unit supplied by its typed unit key");
        };
        auto inline_text = body_text;
        inline_text.replace(inline_text.find("input + 1"), 9, "input + 2");
        write_library(inline_text, "inline-library-body");
        const auto inlined = read_source();
        persistence->inlined = publication_selection{inlined};
        filtered_reanalysis(body_only, inlined, "adjust", semantic::dependency_kind::body);
        write_library(inline_text + "fun choose(value: Int): Int = value\n", "library-overload");
        const auto overloaded = read_source();
        persistence->overload = publication_selection{overloaded};
        filtered_reanalysis(inlined, overloaded, "choose", semantic::dependency_kind::lookup);
        const auto selected = std::ranges::find(overloaded.symbols, "fromLibrary", &semantic::records::symbol::name);
        test::require(selected != overloaded.symbols.end() && selected->type.has_value(), "new overload lost the consumer's inferred type");
        const auto callable = std::ranges::find(overloaded.types, *selected->type, &semantic::records::type::id);
        test::require(callable != overloaded.types.end() && callable->return_type.has_value(), "consumer has no function result type");
        const auto result_type = std::ranges::find(overloaded.types, *callable->return_type, &semantic::records::type::id);
        test::require(result_type != overloaded.types.end() && result_type->name == std::optional<std::string>{"kotlin.Int"},
                      "new more-specific overload did not update the consumer's inferred result");
        const auto previous = test::decode<tools::language_query::output>(
            analysis(json::write(tools::language_query::input{.project = "app",
                                                              .version = created.version,
                                                              .configuration = "managed",
                                                              .action = std::string{"symbols"},
                                                              .outputs = std::vector<std::string>{"source"},
                                                              .include = std::vector<std::string>{"declarations"}})));
        timing("previous revision source", previous);
        const auto returned = query("source", library_editor);
        timing("return to current source", returned);
        expect(previous.version == created.version && returned.version == version && !previous.items.empty() && !returned.items.empty())
            << "alternating revisions keeps each prepared model and source result attached to its requested snapshot";
        persistence->previous = publication_selection{previous};
        persistence->returned = publication_selection{returned};

        const std::string build_editor = "build-editor";
        const auto before_build_edit = test::slurp(configured);
        const auto build_edit = apply_changes(port, "app", version, "change-gradle-script",
                                              {{.kind = "write", .path = "build.gradle", .text = files.at("build.gradle") + "\n// revised build\n"}});
        const auto changed_model = query("source", build_editor);
        timing("edited Gradle script", changed_model);
        expect(changed_model.version == build_edit.version && test::slurp(configured) == before_build_edit + "configure\n")
            << "a build script edit reevaluates the Gradle model";
    }
    test::require(worker->stop() == 0 && gateway.stop() == 0 && source->stop() == 0, "managed process shutdown failed");
    semantic::store stored{tmp.dir / "state/.semantic"};
    nodes::local_node source_records{tmp.dir / "source" / constants::repositories_directory / "app", false, true};
    if (!kotlin)
        check_ticket_surface(publication_selection{source_only}.load(stored, source_records)->query({.action = "inspect", .selector = read_ticket}));
    if (persistence) {
        const auto consumer = stored.resolve_identifier("unit", persistence->consumer).value();
        const auto producer = stored.resolve_identifier("unit", persistence->producer).value();
        auto contribution = [&](const publication_selection& selected) { return selected.load(stored, source_records)->description.units.at(consumer); };
        expect(contribution(persistence->body_only) == contribution(persistence->before))
            << "body-only dependency edits reuse the exact gateway-persisted consumer shards on a cold worker";
        expect(contribution(persistence->inlined) != contribution(persistence->body_only) &&
               contribution(persistence->overload) != contribution(persistence->inlined))
            << "inline implementation and lookup candidate changes invalidate persisted consumers";
        expect(contribution(persistence->previous) == contribution(persistence->initial) &&
               contribution(persistence->returned) == contribution(persistence->overload))
            << "worldline switches select each snapshot's persisted consumer contribution";
        const auto first = persistence->before.load(stored, source_records);
        bool lookup = false, body = false;
        for (const auto& piece : first->pieces)
            if (piece->unit.id == consumer) {
                for (const auto& read : piece->unit.observed_dependencies) {
                    const auto attributed = std::ranges::contains(read.producers, producer);
                    lookup |= read.kind == semantic::dependency_kind::lookup && read.channel.has_value() && !read.producer && attributed;
                    body |= read.kind == semantic::dependency_kind::body && read.channel.has_value() && !read.producer && attributed;
                }
                test::require(std::ranges::none_of(piece->unit.direct_inputs, [](const auto& input) { return input.kind == semantic::input_kind::source; }),
                              "source module still binds the entire project snapshot");
            }
        test::require(lookup && body, "persisted consumer did not record compiler declaration and inline reads");
    }
}

static constexpr auto cases = [] {
    "Kotlin stage graph defers compilation and connects edits to JNI execution"_test = [] {
        for (const auto* name : {"TEST_GRADLE", "TEST_JVM_HOST", "TEST_KOTLIN_ADAPTER", "TEST_CXX", "TEST_JAVA", "TEST_JDK", "TEST_LLVM_HOST"})
            if (!host::environment_value(name)) {
                skip / "Kotlin gateway requires the installed JVM toolchain"_test = [] {};
                return;
            }
        managed_flow(true);
    };
    "FSharp stage graph defers compilation and connects edits to PInvoke execution"_test = [] {
        for (const auto* name : {"TEST_DOTNET", "TEST_CLR_HOST", "TEST_FSHARP_ADAPTER", "TEST_CXX", "TEST_LLVM_HOST"})
            if (!host::environment_value(name)) {
                skip / "FSharp gateway requires the installed CLR toolchain"_test = [] {};
                return;
            }
        managed_flow(false);
    };
    "edits publish one project state across handles"_test = [] {
        test::scratch tmp{"shared-project-head"};
        auto source_port = test::port(), port = test::port();
        auto source = start_source(tmp.dir, source_port);
        auto doc = test::document(tmp.dir, port, source_port);
        test::spit(tmp.dir / "config.json", json::write(doc));
        test::child gateway{test::gateway_command(SERVICE_EXECUTABLE, tmp.dir, {"config.json"})};
        test::ready(gateway, port);
        auto project_tool = [&](std::string_view name, std::string_view args, std::string_view agent = {}) {
            auto arguments = std::string{args};
            auto meta = test::plugin_meta(arguments);
            if (!agent.empty())
                meta["fughetta/agent"] = std::string{agent};
            auto bound = test::request(port, http::method::POST, "/mcp/p/app",
                                       std::format(R"({{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{{"name":"{}","arguments":{},"_meta":{}}}}})",
                                                   name, arguments, json::write(meta)));
            test::require(bound.status == 200, bound.body);
            const auto rpc = test::decode<mcp::response>(bound.body);
            test::require(rpc.result.value.has_value(), bound.body);
            const auto result = json::from_value<mcp::tool_result>(*rpc.result.value);
            test::require(result && !result->isError && !result->content.empty(), bound.body);
            return *result->structuredContent;
        };
        using change = tools::surface::files::change_output;
        const auto as = []<class Out>(std::type_identity<Out>, const json::value& value) { return json::from_value<Out>(value).value(); };
        const auto initial = test::source_version(port, "app");
        expect(test::request(port, http::method::POST, "/api/v1/projects/app/node", R"({"action":"scope_register","analyzed_scopes":[]})").status == 403);
        const auto pending =
            as(std::type_identity<change>{}, project_tool("write", R"({"operation_id":"draft","path":"draft.txt","content":"draft"})", "drafter"));
        // Another agent writes on the same state: its write starts from the drafter's.
        const auto second_draft =
            as(std::type_identity<change>{}, project_tool("write", R"({"operation_id":"other-draft","path":"other.txt","content":"other"})", "other"));
        expect(second_draft.revision != pending.revision && second_draft.path == "other.txt");
        expect(test::worldline(port, "app", "apply", R"("operation_id":"settled","changes":[{"kind":"create","path":"settled.txt","text":"settled"}])", true)
                   .contains("observation_required"));
        auto settled = test::decode<tools::source_operations::output>(
            test::worldline(port, "app", "apply",
                            std::format(R"("observed":{},"operation_id":"settled","changes":[{{"kind":"create","path":"settled.txt","text":"settled"}}])",
                                        json::write(second_draft.revision))));
        auto paths = [](const tools::source_operations::output& result) {
            std::vector<std::string> names;
            if (result.files)
                for (const auto& file : *result.files)
                    names.push_back(file.path);
            std::ranges::sort(names);
            return names;
        };
        expect(!settled.handle);
        expect(settled.base_version == second_draft.revision && paths(settled) == std::vector<std::string>{"settled.txt"});
        const auto public_diff = as(std::type_identity<tools::source_operations::output>{},
                                    project_tool("source_diff", std::format(R"({{"base":{{"version":{}}},"head":{{}}}})", json::write(initial))));
        expect(public_diff.version == settled.version && paths(public_diff) == std::vector<std::string>{"draft.txt", "other.txt", "settled.txt"});
        const auto history = as(std::type_identity<tools::surface::history::output>{}, project_tool("history", "{}"));
        expect(history.contributions.size() == 3u && history.revision == settled.version);
        expect(source->stop() == 0);
        source = start_source(tmp.dir, source_port);
        const auto restored = as(std::type_identity<tools::surface::read::output>{}, project_tool("read", R"({"path":"."})"));
        expect(restored.revision == settled.version && restored.entries == std::optional{std::vector<std::string>{"draft.txt", "other.txt", "settled.txt"}})
            << json::write(restored);
        expect(gateway.stop() == 0 && source->stop() == 0);
    };

    "language preparation requires a worker and never executes on source"_test = [] {
        test::scratch tmp{"analysis-routing"};
        auto source_port = test::port(), port = test::port();
        auto source = start_source(tmp.dir, source_port);
        auto doc = test::document(tmp.dir, port, source_port);
        auto& settings = doc.projects.at("app");
        auto native = fixture::cmake("build/native");
        fixture::options<"cmake">(native.builders.at("main")).export_compile_commands = true;
        settings.configurations["cpp"] =
            fixture::graph(std::move(native), {.server = language::with<"clice">{},
                                               .inputs = {{"compilation_database", {language::build_input{"configure", "compilation_database"}}}}});
        test::spit(tmp.dir / "config.json", json::write(doc));
        test::child gateway{test::gateway_command(SERVICE_EXECUTABLE, tmp.dir, {"config.json"})};
        test::ready(gateway, port);
        auto error = test::tool(port, "execute", R"({"project":"app","operation":"prepare_analysis","analysis":{"configuration":"cpp"}})", true);
        expect(error.contains("no_worker")) << error;
        semantic_flow analysis{port};
        const auto cold = test::decode<tools::language_query::output>(analysis(R"({"project":"app","configuration":"cpp","action":"diagnostics"})", false));
        test::require(cold.version && (cold.code == "analysis_in_progress" || cold.code == "analysis_pending"),
                      "a cold diagnostic query reports analysis status for a fixed revision");
        auto contract = test::decode<tools::language_query::output>(analysis(R"({"action":"schema"})"));
        expect(contract.schema && !contract.analyzed);
        if (contract.schema)
            expect(contract.schema->to_object().value().get("shard").has_value());
        auto described = test::decode<tools::language_query::output>(analysis(R"({"action":"describe","provider":"ruff"})"));
        test::require(described.providers && described.providers->size() == 1, "provider description missing");
        expect(described.providers->front().facts == std::vector<semantic::fact_kind>{std::string{"diagnostics"}} && !described.analyzed);
        expect(!std::filesystem::exists(tmp.dir / "source/.analysis"));
        expect(gateway.stop() == 0 && source->stop() == 0);
    };

    "one MCP connection edits, analyzes, builds, tests and retrieves a local executable"_test = [] {
        const auto clice = host::environment_value("TEST_CLICE");
        const auto native = host::environment_value("TEST_LLVM_HOST");
        if (!clice || !native) {
            skip / "real worker analysis requires TEST_CLICE and TEST_LLVM_HOST"_test = [] {};
            return;
        }
        test::scratch tmp{"worker-analysis"};
        auto source_port = test::port(), port = test::port();
        auto source = start_source(tmp.dir, source_port);
        auto doc = test::document(tmp.dir, port, source_port);
        doc.limits.builds_per_hour = 300;
        auto& settings = doc.projects.at("app");
        auto native_build = fixture::cmake("build/native");
        auto& cmake = fixture::options<"cmake">(native_build.builders.at("main"));
        cmake.export_compile_commands = true;
        cmake.outputs["app"] = {"native-artifact", "build/native/app"};
        // Every configuration analyzes the native build in the directory the native build uses.
        const language::stage clice_stage{.server = fixture::clice("clice"),
                                          .inputs = {{"compilation_database", {language::build_input{"configure", "compilation_database"}}}},
                                          .execution = {.directory_group = "native"}};
        settings.configurations["cpp"] = fixture::graph(native_build, clice_stage);
        auto artifact_profile = fixture::profile(clice_stage);
        artifact_profile.stages["artifact"] = {
            .server = language::with<"native-artifact">{.options = {.module = "app"}},
            .inputs = {{"artifact", {language::build_input{"build", "app"}}}, {"source_facts", {language::reference{"analysis", "facts"}}}},
            .execution = {.directory_group = "artifacts"}};
        artifact_profile.outputs = {{"native", {{"artifact", "facts"}}}};
        settings.configurations["artifact"] = pipeline::compose(native_build, artifact_profile);
        auto batched = clice_stage;
        batched.execution.budget.units = 1;
        settings.configurations["cpp-batched"] = fixture::graph(native_build, std::move(batched));
        auto without_debug = native_build;
        auto& release = fixture::options<"cmake">(without_debug.builders.at("main"));
        release.build_dir = "build/without-debug";
        release.build_type = "Release";
        release.outputs.at("app").path = "build/without-debug/app";
        artifact_profile.stages.at("analysis").execution.directory_group = "without-debug";
        settings.configurations["artifact-without-debug"] = pipeline::compose(std::move(without_debug), artifact_profile);
        // Two builds of one source in one graph: `side` reads the alternate build's compilation database.
        auto paired_build = native_build;
        paired_build.builders["alternate"] = fixture::cmake("build/alternate").builders.at("main");
        fixture::options<"cmake">(paired_build.builders.at("alternate")).export_compile_commands = true;
        paired_build.tasks["alternate-configure"] = {.builder = "alternate", .operation = "configure"};
        auto paired = fixture::profile(clice_stage);
        paired.stages["side"] = clice_stage;
        std::get<language::build_input>(paired.stages.at("side").inputs.at("compilation_database").front()).task = "alternate-configure";
        paired.stages.at("side").after = {"analysis"};
        paired.stages["mirror"] = clice_stage;
        paired.stages.at("mirror").after = {"side"};
        for (auto& [id, stage] : paired.stages)
            stage.execution = {.budget = {.units = 1}, .directory_group = "workspace"};
        paired.outputs = {{"primary", {{"analysis", "facts"}}}, {"combined", {{"analysis", "facts"}, {"mirror", "facts"}}}};
        settings.configurations["paired"] = pipeline::compose(paired_build, paired);
        auto isolated = paired;
        for (auto& [id, stage] : isolated.stages)
            stage.execution.budget.units = 128;
        isolated.stages.at("mirror").execution.directory_group = "review";
        settings.configurations["isolated"] = pipeline::compose(paired_build, isolated);
        native_build.operations["package"] = {.tasks = {"test"}, .exports = {{"app", "build/native/app"}}};
        settings.configurations["native"] = fixture::graph(std::move(native_build));
        settings.default_configurations = {"native"};
        auto project_settings = settings;
        settings = {};
        test::spit(tmp.dir / "config.json", json::write(doc));
        test::child gateway{test::gateway_command(SERVICE_EXECUTABLE, tmp.dir, {"config.json"})};
        test::ready(gateway, port);
        config::worker worker_config;
        worker_config.gateway = std::format("127.0.0.1:{}", doc.server.worker_port);
        worker_config.name = "source-reader";
        worker_config.work_root = (tmp.dir / "worker").string();
        worker_config.tools["clice"] = *clice;
        worker_config.tools["fughetta-llvm"] = *native;
        worker_config.tools["python3"] = host::environment_value("TEST_PYTHON").value_or("/usr/bin/python3");
        test::spit(tmp.dir / "sdk/include/answer.hpp", "#pragma once\ninline constexpr int expected_answer = 42;\n");
        test::spit(tmp.dir / "sdk/manifest.json", R"({"name":"test-sdk","release":"one"})");
        worker_config.sdk_manifests["native-test"] = {.manifest = (tmp.dir / "sdk/manifest.json").string(), .roots = {(tmp.dir / "sdk").string()}};
        const auto artifact_reads = tmp.dir / "artifact-reads";
        const auto reader = tmp.dir / "native-reader";
        test::spit(reader, "#!/bin/sh\nprintf 'native\\n' >> \"$ARTIFACT_READER_LOG\"\nexec \"$TEST_LLVM_HOST\" \"$@\"\n");
        std::filesystem::permissions(reader, std::filesystem::perms::owner_exec, std::filesystem::perm_options::add);
        auto artifact_config = worker_config;
        artifact_config.name = "artifact-reader";
        artifact_config.work_root = (tmp.dir / "artifact-worker").string();
        artifact_config.tools["clice"] = (tmp.dir / "uninstalled-clice").string();
        artifact_config.tools["fughetta-llvm"] = reader.string();
        artifact_config.tools["unused"] = worker_config.tools.at("python3");
        artifact_config.env["ARTIFACT_READER_LOG"] = artifact_reads.string();
        artifact_config.env["TEST_LLVM_HOST"] = *native;
        worker_config.tools["fughetta-llvm"] = (tmp.dir / "uninstalled-native").string();
        test::spit(tmp.dir / "artifact-worker.json", json::write(artifact_config));
        auto artifact_worker = std::make_unique<test::child>(test::worker_command(SERVICE_EXECUTABLE, tmp.dir, {"artifact-worker.json"}));
        test::spit(tmp.dir / "worker.json", json::write(worker_config));
        test::child worker{test::worker_command(SERVICE_EXECUTABLE, tmp.dir, {"worker.json"})};
        // Registration follows toolchain inspection, including the local compiler build.
        test::eventually(
            [&] {
                test::require(!worker.finished(), worker.output());
                test::require(!artifact_worker->finished(), artifact_worker->output());
                auto workers = test::request(port, http::method::GET, "/api/v1/workers");
                return workers.status == 200 && json::read<std::vector<json::value>>(workers.body).value().size() == 2;
            },
            std::chrono::seconds{60});
        // MCP requests supply source; the whole settings document is replaced through REST, since configure writes one definition at a time.
        const auto save_settings = [&] {
            struct saved {
                std::uint64_t revision;
            };
            const auto current = test::request(port, http::method::GET, "/api/v1/projects/app");
            const auto revision = current.status == 200 ? json::read<saved>(current.body).value().revision : std::uint64_t{0};
            const auto put = test::request(port, http::method::PUT, "/api/v1/projects/app",
                                           std::format(R"({{"revision":{},"value":{}}})", revision, config::write(project_settings)));
            test::require(put.status == 200, put.body);
        };
        save_settings();
        semantic_flow analysis{port};
        const auto cold = test::decode<tools::language_query::output>(analysis(R"({"project":"app","configuration":"cpp","action":"diagnostics"})", false));
        test::require(cold.version && (cold.code == "analysis_in_progress" || cold.code == "analysis_pending"),
                      "a cold diagnostic query reports analysis status for a fixed revision");
        auto contract = test::decode<tools::language_query::output>(analysis(R"({"action":"schema"})"));
        expect(contract.schema && !contract.analyzed);
        if (contract.schema)
            expect(contract.schema->to_object().value().get("shard").has_value());
        auto described = test::decode<tools::language_query::output>(analysis(R"({"action":"describe","provider":"ruff"})"));
        test::require(described.providers && described.providers->size() == 1, "provider description missing");
        expect(described.providers->front().facts == std::vector<semantic::fact_kind>{std::string{"diagnostics"}} && !described.analyzed);
        expect(!std::filesystem::exists(tmp.dir / "source/.analysis"));
        expect(gateway.stop() == 0 && source->stop() == 0);
    };

    "one MCP connection edits, analyzes, builds, tests and retrieves a local executable"_test = [] {
        const auto clice = host::environment_value("TEST_CLICE");
        const auto native = host::environment_value("TEST_LLVM_HOST");
        if (!clice || !native) {
            skip / "real worker analysis requires TEST_CLICE and TEST_LLVM_HOST"_test = [] {};
            return;
        }
        test::scratch tmp{"worker-analysis"};
        auto source_port = test::port(), port = test::port();
        auto source = start_source(tmp.dir, source_port);
        auto doc = test::document(tmp.dir, port, source_port);
        doc.limits.builds_per_hour = 300;
        auto& settings = doc.projects.at("app");
        auto native_build = fixture::cmake("build/native");
        auto& cmake = fixture::options<"cmake">(native_build.builders.at("main"));
        cmake.export_compile_commands = true;
        cmake.outputs["app"] = {"native-artifact", "build/native/app"};
        // Every configuration analyzes the native build in the directory the native build uses.
        const language::stage clice_stage{.server = fixture::clice("clice"),
                                          .inputs = {{"compilation_database", {language::build_input{"configure", "compilation_database"}}}},
                                          .execution = {.directory_group = "native"}};
        settings.configurations["cpp"] = fixture::graph(native_build, clice_stage);
        auto artifact_profile = fixture::profile(clice_stage);
        artifact_profile.stages["artifact"] = {
            .server = language::with<"native-artifact">{.options = {.module = "app"}},
            .inputs = {{"artifact", {language::build_input{"build", "app"}}}, {"source_facts", {language::reference{"analysis", "facts"}}}},
            .execution = {.directory_group = "artifacts"}};
        artifact_profile.outputs = {{"native", {{"artifact", "facts"}}}};
        settings.configurations["artifact"] = pipeline::compose(native_build, artifact_profile);
        auto batched = clice_stage;
        batched.execution.budget.units = 1;
        settings.configurations["cpp-batched"] = fixture::graph(native_build, std::move(batched));
        auto without_debug = native_build;
        auto& release = fixture::options<"cmake">(without_debug.builders.at("main"));
        release.build_dir = "build/without-debug";
        release.build_type = "Release";
        release.outputs.at("app").path = "build/without-debug/app";
        artifact_profile.stages.at("analysis").execution.directory_group = "without-debug";
        settings.configurations["artifact-without-debug"] = pipeline::compose(std::move(without_debug), artifact_profile);
        // Two builds of one source in one graph: `side` reads the alternate build's compilation database.
        auto paired_build = native_build;
        paired_build.builders["alternate"] = fixture::cmake("build/alternate").builders.at("main");
        fixture::options<"cmake">(paired_build.builders.at("alternate")).export_compile_commands = true;
        paired_build.tasks["alternate-configure"] = {.builder = "alternate", .operation = "configure"};
        auto paired = fixture::profile(clice_stage);
        paired.stages["side"] = clice_stage;
        std::get<language::build_input>(paired.stages.at("side").inputs.at("compilation_database").front()).task = "alternate-configure";
        paired.stages.at("side").after = {"analysis"};
        paired.stages["mirror"] = clice_stage;
        paired.stages.at("mirror").after = {"side"};
        for (auto& [id, stage] : paired.stages)
            stage.execution = {.budget = {.units = 1}, .directory_group = "workspace"};
        paired.outputs = {{"primary", {{"analysis", "facts"}}}, {"combined", {{"analysis", "facts"}, {"mirror", "facts"}}}};
        settings.configurations["paired"] = pipeline::compose(paired_build, paired);
        auto isolated = paired;
        for (auto& [id, stage] : isolated.stages)
            stage.execution.budget.units = 128;
        isolated.stages.at("mirror").execution.directory_group = "review";
        settings.configurations["isolated"] = pipeline::compose(paired_build, isolated);
        native_build.operations["package"] = {.tasks = {"test"}, .exports = {{"app", "build/native/app"}}};
        settings.configurations["native"] = fixture::graph(std::move(native_build));
        settings.default_configurations = {"native"};
        auto project_settings = settings;
        settings = {};
        test::spit(tmp.dir / "config.json", json::write(doc));
        test::child gateway{test::gateway_command(SERVICE_EXECUTABLE, tmp.dir, {"config.json"})};
        test::ready(gateway, port);
        config::worker worker_config;
        worker_config.gateway = std::format("127.0.0.1:{}", doc.server.worker_port);
        worker_config.name = "source-reader";
        worker_config.work_root = (tmp.dir / "worker").string();
        worker_config.tools["clice"] = *clice;
        worker_config.tools["fughetta-llvm"] = *native;
        worker_config.tools["python3"] = host::environment_value("TEST_PYTHON").value_or("/usr/bin/python3");
        test::spit(tmp.dir / "sdk/include/answer.hpp", "#pragma once\ninline constexpr int expected_answer = 42;\n");
        test::spit(tmp.dir / "sdk/manifest.json", R"({"name":"test-sdk","release":"one"})");
        worker_config.sdk_manifests["native-test"] = {.manifest = (tmp.dir / "sdk/manifest.json").string(), .roots = {(tmp.dir / "sdk").string()}};
        const auto artifact_reads = tmp.dir / "artifact-reads";
        const auto reader = tmp.dir / "native-reader";
        test::spit(reader, "#!/bin/sh\nprintf 'native\\n' >> \"$ARTIFACT_READER_LOG\"\nexec \"$TEST_LLVM_HOST\" \"$@\"\n");
        std::filesystem::permissions(reader, std::filesystem::perms::owner_exec, std::filesystem::perm_options::add);
        auto artifact_config = worker_config;
        artifact_config.name = "artifact-reader";
        artifact_config.work_root = (tmp.dir / "artifact-worker").string();
        artifact_config.tools["clice"] = (tmp.dir / "uninstalled-clice").string();
        artifact_config.tools["fughetta-llvm"] = reader.string();
        artifact_config.tools["unused"] = worker_config.tools.at("python3");
        artifact_config.env["ARTIFACT_READER_LOG"] = artifact_reads.string();
        artifact_config.env["TEST_LLVM_HOST"] = *native;
        worker_config.tools["fughetta-llvm"] = (tmp.dir / "uninstalled-native").string();
        test::spit(tmp.dir / "artifact-worker.json", json::write(artifact_config));
        auto artifact_worker = std::make_unique<test::child>(test::worker_command(SERVICE_EXECUTABLE, tmp.dir, {"artifact-worker.json"}));
        test::spit(tmp.dir / "worker.json", json::write(worker_config));
        test::child worker{test::worker_command(SERVICE_EXECUTABLE, tmp.dir, {"worker.json"})};
        // Registration follows toolchain inspection, including the local compiler build.
        test::eventually(
            [&] {
                test::require(!worker.finished(), worker.output());
                test::require(!artifact_worker->finished(), artifact_worker->output());
                auto workers = test::request(port, http::method::GET, "/api/v1/workers");
                return workers.status == 200 && json::read<std::vector<json::value>>(workers.body).value().size() == 2;
            },
            std::chrono::seconds{60});
        // MCP requests supply source; the whole settings document is replaced through REST, since configure writes one definition at a time.
        const auto save_settings = [&] {
            struct saved {
                std::uint64_t revision;
            };
            const auto current = test::request(port, http::method::GET, "/api/v1/projects/app");
            const auto revision = current.status == 200 ? json::read<saved>(current.body).value().revision : std::uint64_t{0};
            const auto put = test::request(port, http::method::PUT, "/api/v1/projects/app",
                                           std::format(R"({{"revision":{},"value":{}}})", revision, config::write(project_settings)));
            test::require(put.status == 200, put.body);
        };
        save_settings();
        semantic_flow analysis{port};
        auto agent = [&](std::string name, std::string args, bool error = false) { return test::tool(port, name, args, error); };
        auto line = [&](std::string tool, std::string args) { return test::decode<tools::source_operations::output>(agent(std::move(tool), std::move(args))); };
        auto reading = [&](std::string args) { return test::decode<tools::surface::read::output>(agent("read", std::move(args))); };
        auto changing = [&](std::string args) { return test::decode<tools::surface::files::change_output>(agent("edit", std::move(args))); };
        // A sessionless batch through the source endpoint; its arguments name the observed revision.
        auto applied = [&](std::string args) {
            auto fields = test::decode<json::object>(args);
            fields["action"] = std::string{"apply"};
            const auto reply = test::request(port, http::method::POST, "/api/v1/projects/app/source", json::write(fields));
            test::require(reply.status == 200, reply.body);
            return test::decode<tools::source_operations::output>(reply.body);
        };
        auto holders = [&] { return test::decode<tools::surface::query::output>(agent("query", R"({"project":"app","path":"main.cpp"})")).locks; };
        const std::string include = "#include <answer.hpp>\n";
        const std::string before =
            include + "int twice(int x) { return x * 3; }\nint main() { return twice(20) + twice(1) == expected_answer ? 0 : 1; }\n#include \"shared.hpp\"\n";
        const std::string after = include + "int twice(int x) { int factor = 2; return x * factor; }\nint main() { return twice(20) + twice(1) == "
                                            "expected_answer ? 0 : 1; }\n#include \"shared.hpp\"\n";
        const std::string shared_header = "#pragma once\nusing Value = VALUE_TYPE;\nstatic Value selected_value = 1;\n";
        const std::string other_source = "#include \"shared.hpp\"\nlong other() { return selected_value; }\n"
                                         "int marker = 0;\ntemplate<class> struct Tag {};\n"
                                         "template<template<class> class C, int* P, int N, int* Empty, typename... Ts> struct Packet {};\n"
                                         "Packet<Tag, &marker, 7, nullptr, long, short> packet;\n"
                                         "template<class T> T first(T value) { return value; }\n"
                                         "template<class T> T second(T value) { return value; }\n"
                                         "int plain() { return 0; }\n"
                                         "template<class T> struct Outer {\n"
                                         "  template<class U> T combine(T left, U right) { return left; }\n"
                                         "  template<class U> int unused() { return 0; }\n};\n"
                                         "int choose(int x) { return x; }\nlong choose(long x) { return x; }\n"
                                         "template<class T> int deferred(T value) { return choose(value); }\n"
                                         "int resolved() { return choose(choose(1)); }\n"
                                         "int narrow(int);\nint narrow(int, int);\n"
                                         "template<class T> int one_candidate(T value) { return narrow(value); }\n"
                                         "template<class T> int unbound(T value) { return unknown(value); }\n"
                                         "struct Receiver { virtual int invoke() { return 1; } };\n"
                                         "int calls(Receiver& r, int (*callback)(int)) { return r.invoke() + r.Receiver::invoke() + callback(1); }\n"
                                         "namespace library {\nint exported(int v) { return v; }\nlong exported(long v) { return v; }\n"
                                         "struct Base { int inherited = 0; int method(); };\n"
                                         "inline namespace extension { int extra = 0; }\nenum Choice { yes, no };\n}\n"
                                         "namespace alias = library;\n"
                                         "namespace facade { using namespace alias; using library::exported; }\n"
                                         "namespace facade { int own = 0; }\n"
                                         "struct Derived : library::Base { using library::Base::inherited; };\n"
                                         "int library::Base::method() { return inherited; }\n"
                                         "int lexical() { int local = 0; { using namespace library; int local = extra; local += yes; }\n"
                                         "  { int local = 2; local += facade::own; } if (local) int branch = 1; else int branch = 2; return local; }\n"
                                         "using BaseAlias = library::Base;\nusing BaseAgain = BaseAlias;\n"
                                         "struct Override : Receiver { int invoke() override { return 1; } };\n"
                                         "int observed = 0;\nvoid mutate(int& x) { x = 1; }\n"
                                         "int usage() { observed = 1; observed += 2; ++observed; mutate(observed); return observed; }\n"
                                         "struct Widget {\n"
                                         "  explicit Widget(int = 4);\n  Widget(const Widget&);\n"
                                         "  [[nodiscard]] int score([[maybe_unused]] int = 1 + 2) const;\n"
                                         "protected:\n  mutable int cached;\nprivate:\n  static int secret;\n};\n"
                                         "Widget::Widget(int amount) : cached(amount) {}\n"
                                         "Widget::Widget(const Widget& original) : cached(original.cached) {}\n"
                                         "int Widget::score(int adjustment) const { return cached + adjustment; }\n"
                                         "int Widget::secret = 0;\n"
                                         "void construct() { Widget direct(1); Widget listed{2}; Widget defaulted; Widget copied = direct; }\n"
                                         "struct Converted { Converted(int) {} };\nvoid consume(Converted) {}\n"
                                         "void convert() { consume(3); }\n"
                                         "#if __has_include(\"optional.hpp\")\n#include \"optional.hpp\"\n#endif\n";
        const auto preparations = tmp.dir / "preparations";
        const auto preparation_directories = tmp.dir / "preparation-directories";
        auto last_directory = [&] {
            std::istringstream lines{test::slurp(preparation_directories)};
            std::string line, last;
            while (std::getline(lines, line))
                if (!line.empty())
                    last = line;
            test::require(!last.empty(), "configuration did not report its installed source directory");
            return std::filesystem::path{last};
        };
        const std::string cmake_source = "file(APPEND \"" + preparations.generic_string() + "\" \"configure\\n\")\nfile(APPEND \"" +
                                         preparation_directories.generic_string() +
                                         "\" \"${CMAKE_CURRENT_SOURCE_DIR}\\n\")\n"
                                         "cmake_minimum_required(VERSION 3.20)\nproject(mcp_loop CXX)\nadd_executable(app "
                                         "main.cpp other.cpp)\n"
                                         // Keep debug locations relative when a worker receives a different build directory.
                                         "target_compile_options(app PRIVATE -nostdinc \"-fdebug-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}=.\" "
                                         "\"-fdebug-prefix-map=${CMAKE_CURRENT_BINARY_DIR}=.\")\n"
                                         "set_source_files_properties(main.cpp PROPERTIES COMPILE_DEFINITIONS VALUE_TYPE=int)\n"
                                         "set_source_files_properties(other.cpp PROPERTIES COMPILE_DEFINITIONS VALUE_TYPE=long)\n"
                                         "target_include_directories(app PRIVATE \"" +
                                         (tmp.dir / "sdk/include").generic_string() + "\")\nenable_testing()\nadd_test(NAME answer COMMAND app)\n";
        auto created = apply_changes(port, "app", test::source_version(port, "app"), "create",
                                     {{.kind = "create", .path = "main.cpp", .text = before},
                                      {.kind = "create", .path = "CMakeLists.txt", .text = cmake_source},
                                      {.kind = "create", .path = "shared.hpp", .text = shared_header},
                                      {.kind = "create", .path = "other.cpp", .text = other_source}});
        auto read = reading(R"({"project":"app","path":"main.cpp","agent":"reader"})");
        test::require(read.revision == created.version && read.text && read.text->contains("\tint twice(int x) { return x * 3; }\n"),
                      "read returns numbered source and its revision");
        const auto first_child_read =
            test::decode<tools::language_query::output>(agent("symbol_inspect", "{\"project\":\"app\",\"configuration\":\"cpp\",\"action\":\"definitions\","
                                                                                "\"target\":\"main.cpp#twice\",\"agent\":\"child\",\"parent\":\"reader\"}"));
        test::require(first_child_read.handle && first_child_read.version == created.version,
                      "a cold definitions query opens its own child session on the parent's worldline");
        const auto batched_request =
            "{\"project\":\"app\",\"configuration\":\"cpp-batched\",\"action\":\"symbols\",\"version\":" + json::write(created.version) + "}";
        auto waiting = test::decode<tools::language_query::output>(analysis(batched_request));
        test::require(waiting.status == "partial" && !waiting.coverage.missing.empty(), "one contribution is published with deferred coverage");
        const auto execute_cache = std::filesystem::path{worker_config.work_root + "-execute"} / "analysis";
        test::require(std::filesystem::is_directory(execute_cache) &&
                          std::ranges::any_of(std::filesystem::recursive_directory_iterator{execute_cache},
                                              [](const auto& item) { return item.is_directory() && item.path().filename() == "clice"; }),
                      "clice with compiler discovery must run in the execute role");
        auto deferred_parts = [](const auto& result, std::string_view path = {}) {
            std::size_t count = 0;
            for (const auto& missing : result.coverage.missing)
                if (missing.deferred && (path.empty() || std::ranges::contains(missing.scope.files, path)))
                    count += missing.units.size();
            return count;
        };
        const auto total_parts = deferred_parts(waiting) + 1;
        const auto main_parts = deferred_parts(waiting, "main.cpp");
        test::require(main_parts && deferred_parts(waiting, "other.cpp"), "both translation units must expose deferred contributions");
        auto completed_batch = waiting;
        std::size_t rounds = 1;
        while (completed_batch.status == "partial") {
            test::require(rounds < total_parts, "preparation did not advance");
            completed_batch = test::decode<tools::language_query::output>(analysis(batched_request));
            ++rounds;
        }
        expect(rounds == total_parts && completed_batch.reused_units == total_parts - 1 && completed_batch.version == waiting.version);
        const auto focused_request = R"({"project":"app","configuration":"cpp","action":"symbols","scope":{"files":["main.cpp"]}})";
        const auto focused = test::decode<tools::language_query::output>(analysis(focused_request));
        test::require(focused.status == "complete" && !focused.items.empty(), "file preparation did not publish its facts");
        const auto outside_request = R"({"project":"app","configuration":"cpp","action":"symbols","scope":{"files":["other.cpp"]}})";
        const auto outside = test::decode<tools::language_query::output>(analysis(outside_request, false));
        test::require(outside.status == "partial" && !outside.coverage.missing.empty(), "outside scope identifies preparation");
        const auto supplemented = test::decode<tools::language_query::output>(analysis(outside_request));
        expect(supplemented.status == "complete" && supplemented.version == focused.version);
        const auto project_request = R"({"project":"app","configuration":"cpp","action":"symbols"})";
        const auto incomplete_project = test::decode<tools::language_query::output>(analysis(project_request, false));
        test::require(!incomplete_project.coverage.missing.empty(), "project expansion reports missing coverage");
        auto symbols = analysis(project_request);
        expect(symbols.contains("twice") && symbols.contains(R"("analyzed":true)")) << symbols;
        auto published = test::decode<tools::language_query::output>(symbols);
        expect(published.reused_units == static_cast<std::uint64_t>(total_parts)) << "expanding to the project reuses both committed TUs";
        const auto source_directory = last_directory();
        expect(!std::filesystem::exists(source_directory / "build/native/app")) << "source analysis does not link an executable";
        auto emitted = test::decode<tools::language_query::output>(
            analysis(R"({"project":"app","configuration":"artifact","action":"relations","selector":{"name":{"text":"twice"}},"relations":["emits"]})"));
        test::require(emitted.relations.size() == 1, "debug information did not connect source to native artifact");
        const auto& emission = emitted.relations.front();
        expect(emission.detail && std::get<semantic::records::emission_detail>(emission.detail->variant()).evidence == "debug_location");
        expect(emission.from_context.has_value() && *emission.from_context != emission.ownership.context);
        expect(std::ranges::any_of(emitted.items, [](const auto& item) { return item.domain == "native" && item.name == "_Z5twicei"; }));
        expect(last_directory().string().starts_with(artifact_config.work_root) && source_directory.string().starts_with(worker_config.work_root) &&
               std::filesystem::exists(last_directory() / "build/native/app"))
            << "source shards cross workers and directory groups before native source mapping";
        auto reused_artifact = test::decode<tools::language_query::output>(analysis(
            R"({"project":"app","configuration":"artifact","action":"relations","selector":{"name":{"text":"twice"}},"relations":["emits"],"scope":{"files":["main.cpp"]}})"));
        expect(reused_artifact.status == "complete" && reused_artifact.relations.size() == 1u &&
               reused_artifact.coverage.requested.files == std::vector<std::string>{"main.cpp"} && test::slurp(artifact_reads) == "native\n");
        auto restart_artifact_worker = [&] {
            test::require(artifact_worker->stop() == 0, "artifact worker did not stop");
            artifact_config.name += "-restarted";
            test::spit(tmp.dir / "artifact-worker.json", json::write(artifact_config));
            artifact_worker = std::make_unique<test::child>(test::worker_command(SERVICE_EXECUTABLE, tmp.dir, {"artifact-worker.json"}));
            test::eventually(
                [&] {
                    test::require(!artifact_worker->finished(), artifact_worker->output());
                    const auto workers = test::request(port, http::method::GET, "/api/v1/workers");
                    return workers.status == 200 && workers.body.contains(artifact_config.name);
                },
                std::chrono::seconds{60});
        };
        auto artifact_relations = [&] {
            return test::decode<tools::language_query::output>(
                analysis(R"({"project":"app","configuration":"artifact","action":"relations","selector":{"name":{"text":"twice"}},"relations":["emits"]})"));
        };
        artifact_config.tools["unused"] = reader.string();
        restart_artifact_worker();
        const auto after_unrelated_tool = artifact_relations();
        expect(after_unrelated_tool.status == "complete" && after_unrelated_tool.reused_units == static_cast<std::uint64_t>(total_parts + 1) &&
               after_unrelated_tool.relations.size() == 1u && test::slurp(artifact_reads) == "native\n")
            << "an unrelated tool change preserves the native unit across worker restart: " << after_unrelated_tool.status
            << " reused=" << after_unrelated_tool.reused_units << " reads=" << test::slurp(artifact_reads);
        test::spit(reader, test::slurp(reader) + "# reader installation changed\n");
        restart_artifact_worker();
        const auto after_reader_change = artifact_relations();
        expect(after_reader_change.status == "complete" && after_reader_change.reused_units == static_cast<std::uint64_t>(total_parts) &&
               after_reader_change.relations.size() == 1u && test::slurp(artifact_reads) == "native\nnative\n")
            << "changing the reader reruns native extraction while reusing source units: " << after_reader_change.status
            << " reused=" << after_reader_change.reused_units << " reads=" << test::slurp(artifact_reads);
        tools::language_query::input reverse_emission{.project = "app",
                                                      .version = emitted.version,
                                                      .configuration = "artifact",
                                                      .action = std::string{"relations"},
                                                      .selector = semantic::selection{.entity = semantic::entity{emission.to, emission.ownership.context}},
                                                      .relations = std::vector<semantic::relation_kind>{"emits"},
                                                      .direction = std::string{"incoming"}};
        const auto back = test::decode<tools::language_query::output>(analysis(json::write(reverse_emission), false));
        expect(back.relations.size() == 1u && std::ranges::any_of(back.items, [](const auto& item) { return item.name == "twice"; }));
        auto plan =
            test::decode<tools::language_query::output>(analysis(R"({"project":"app","configuration":"paired","action":"plan","outputs":["primary"]})"));
        expect(plan.plan && plan.plan->stages == std::vector<std::string>{"analysis"});
        expect(plan.plan->directory_groups.size() == 1u && plan.plan->directory_groups.contains("workspace"));
        const auto before_preparation = test::slurp(preparations);
        const auto combined_request =
            R"({"project":"app","configuration":"paired","action":"symbols","outputs":["combined"],"selector":{"name":{"text":"twice"}}})";
        auto combined = test::decode<tools::language_query::output>(analysis(combined_request));
        test::require(combined.status == "partial" && !combined.coverage.missing.empty(), "a graph preserves each stage's remaining work");
        expect(test::slurp(preparations) == before_preparation + "configure\nconfigure\n")
            << "one directory prepares each configuration's same-named task once";
        const auto finish_graph = [&](tools::language_query::input request, tools::language_query::output result) {
            request.version = result.version;
            for (std::size_t round = 0; result.status == "partial"; ++round) {
                test::require(round < 3 * total_parts, "stage contribution preparation did not advance: " + json::write(result.coverage));
                result = test::decode<tools::language_query::output>(analysis(json::write(request)));
            }
            return result;
        };
        const auto prepare_graph = [&](const tools::language_query::input& request) {
            return finish_graph(request, test::decode<tools::language_query::output>(analysis(json::write(request))));
        };
        combined = finish_graph(test::decode<tools::language_query::input>(combined_request), std::move(combined));
        test::require(combined.status == "complete" && combined.items.size() == 2,
                      "profile outputs must preserve both stage interpretations: " + json::write(combined));
        expect(combined.items[0].symbol_id == combined.items[1].symbol_id && combined.items[0].context != combined.items[1].context);
        expect(combined.snapshots.size() == 1u && combined.version == published.version);
        expect(test::slurp(preparations) == before_preparation + "configure\nconfigure\n")
            << "a continuation on the same snapshot reuses the preparation while retaining completed contributions";
        const auto workspace_directory = last_directory();
        const auto before_isolated = test::slurp(preparations);
        auto separate = test::decode<tools::language_query::output>(
            analysis(R"({"project":"app","configuration":"isolated","action":"symbols","outputs":["combined"],"selector":{"name":{"text":"twice"}}})"));
        expect(separate.status == "complete" && separate.items.size() == 2u && test::slurp(preparations) == before_isolated + "configure\n")
            << "only the stage assigned to a separate directory prepares; the shared directory is already prepared";
        const tools::language_query::input paired_query{.project = "app",
                                                        .version = combined.version,
                                                        .configuration = "paired",
                                                        .action = std::string{"symbols"},
                                                        .selector = semantic::selection{.name = semantic::named{.text = "twice"}},
                                                        .outputs = std::vector<std::string>{"combined"}};
        const auto variants_result = test::decode<tools::language_query::output>(analysis(json::write(paired_query), false));
        test::require(variants_result.items.size() == 2 && variants_result.items[0].context != variants_result.items[1].context,
                      "both contexts must be returned together for the selected revision");
        const auto main_symbol = std::ranges::find(published.items, "main", &semantic::item::name);
        test::require(main_symbol != published.items.end(), "the main TU has no entry symbol");
        const auto main_context = main_symbol->context;
        std::vector<semantic::item> variants;
        auto header_view = test::decode<tools::language_query::output>(
            analysis(R"({"project":"app","configuration":"cpp","action":"symbols","scope":{"files":["shared.hpp"]}})"));
        expect(header_view.status == "complete" && header_view.reused_units == static_cast<std::uint64_t>(total_parts));
        for (const auto& item : header_view.items)
            if (item.name == "selected_value")
                variants.push_back(item);
        test::require(variants.size() == 2, "the shared header must retain exactly its two TU interpretations");
        expect(variants[0].symbol_id == variants[1].symbol_id && variants[0].context != variants[1].context);
        expect(variants[0].type_id != variants[1].type_id);
        tools::language_query::input header_query{.project = "app", .action = std::string{"inspect"}};
        header_query.version = published.version;
        header_query.configuration = "cpp";
        header_query.selector = semantic::selection{.entity = semantic::entity{.symbol_id = variants.front().symbol_id}};
        auto ambiguous = test::decode<tools::language_query::output>(analysis(json::write(header_query), false));
        expect(ambiguous.status == "ambiguous" && ambiguous.items.size() == 2u);
        for (const auto& variant : variants) {
            header_query.selector.value()->entity->context = variant.context;
            auto selected = test::decode<tools::language_query::output>(analysis(json::write(header_query), false));
            test::require(selected.status == "complete" && selected.items.size() == 1, "context did not select a complete header interpretation");
            auto alias = std::ranges::find(selected.types, *selected.items.front().type_id, &semantic::records::type::id);
            test::require(alias != selected.types.end() && alias->kind == "alias" && alias->arguments.size() == 1, "header alias type missing");
            auto primitive = std::ranges::find(selected.types, alias->arguments.front(), &semantic::records::type::id);
            expect(primitive != selected.types.end() && primitive->name == (variant.context == main_context ? "int" : "long"));
        }
        tools::language_query::input packet_query{.project = "app",
                                                  .version = published.version,
                                                  .configuration = "cpp",
                                                  .action = std::string{"inspect"},
                                                  .selector = semantic::selection{.name = semantic::named{"packet"}}};
        auto packet = test::decode<tools::language_query::output>(analysis(json::write(packet_query), false));
        test::require(packet.status == "complete" && packet.items.size() == 1 && !packet.types.empty(), "template instance missing");
        const auto& arguments = packet.types.front().application_arguments;
        test::require(arguments.size() == 5 && arguments[4].kind == "pack" && arguments[4].elements.size() == 2,
                      "ordered template arguments and parameter pack missing");
        expect(arguments[2].kind == "integral" && arguments[2].value == "7");
        expect(arguments[0].kind == "template" && arguments[3].kind == "null_pointer" && arguments[3].value == "nullptr");
        auto type_name = [&](const auto& argument) {
            test::require(argument.type.has_value(), "template argument type missing");
            auto type = std::ranges::find(packet.types, *argument.type, &semantic::records::type::id);
            test::require(type != packet.types.end(), "template argument type was not expanded");
            return type->name;
        };
        expect(type_name(arguments[2]) == "int" && type_name(arguments[4].elements[0]) == "long" && type_name(arguments[4].elements[1]) == "short");
        test::require(arguments[1].type.has_value() && arguments[3].type == arguments[1].type, "pointer argument type missing");
        auto pointer = std::ranges::find(packet.types, *arguments[1].type, &semantic::records::type::id);
        expect(pointer != packet.types.end() && pointer->kind == "pointer" && pointer->arguments == std::vector{*arguments[2].type});
        for (std::size_t i = 0; i < 2; ++i) {
            test::require(arguments[i].declaration.has_value(), "declaration argument missing");
            packet_query.selector = semantic::selection{.entity = semantic::entity{*arguments[i].declaration, packet.items.front().context}};
            auto target = test::decode<tools::language_query::output>(analysis(json::write(packet_query), false));
            expect(target.items.size() == 1u && target.items.front().name == (i == 0 ? "Tag" : "marker"));
        }
        auto generic = [&](std::string name, std::optional<std::string> kind = {}) {
            tools::language_query::input query{.project = "app",
                                               .version = published.version,
                                               .configuration = "cpp",
                                               .action = std::string{"inspect"},
                                               .selector = semantic::selection{.name = semantic::named{.text = name, .kind = kind}}};
            auto result = test::decode<tools::language_query::output>(analysis(json::write(query), false));
            test::require(result.status == "complete" && result.items.size() == 1 && !result.types.empty(),
                          "generic declaration missing: " + name + " (" + result.status + ", " + std::to_string(result.items.size()) + " candidates)");
            return result;
        };
        auto type_node = [&](const auto& result, const auto& id) -> const semantic::records::type& {
            auto found = std::ranges::find(result.types, id, &semantic::records::type::id);
            test::require(found != result.types.end(), "generic type node missing");
            return *found;
        };
        auto first_template = generic("first"), second_template = generic("second");
        const auto& first_signature = first_template.types.front();
        const auto& second_signature = second_template.types.front();
        test::require(first_signature.type_parameters.size() == 1 && second_signature.type_parameters.size() == 1, "function template parameters missing");
        const auto& first_parameter = type_node(first_template, first_signature.type_parameters.front());
        const auto& second_parameter = type_node(second_template, second_signature.type_parameters.front());
        expect(first_parameter.binder == first_template.items.front().symbol_id && second_parameter.binder == second_template.items.front().symbol_id);
        expect(first_parameter.id != second_parameter.id && first_parameter.parameter_index == 0u && second_parameter.parameter_index == 0u);
        expect(first_signature.return_type == first_parameter.id && first_signature.parameter_groups.front().parameters.front().type == first_parameter.id);
        auto outer = generic("Outer"), combine = generic("combine"), unused = generic("unused");
        const auto& method = combine.types.front();
        test::require(method.type_parameters.size() == 1 && method.return_type && method.parameter_groups.front().parameters.size() == 2,
                      "nested template signature missing");
        const auto& outer_parameter = type_node(combine, *method.return_type);
        const auto& inner_parameter = type_node(combine, method.type_parameters.front());
        expect(outer_parameter.binder == outer.items.front().symbol_id && inner_parameter.binder == combine.items.front().symbol_id);
        expect(method.parameter_groups.front().parameters[0].type == outer_parameter.id &&
               method.parameter_groups.front().parameters[1].type == inner_parameter.id);
        test::require(unused.types.front().type_parameters.size() == 1, "unused template parameter missing from signature");
        expect(type_node(unused, unused.types.front().type_parameters.front()).binder == unused.items.front().symbol_id);
        auto packet_template = generic("Packet", "type");
        test::require(packet_template.types.front().type_parameters.size() == 5, "mixed template head missing");
        for (std::size_t i = 0; i < 5; ++i) {
            const auto& parameter = type_node(packet_template, packet_template.types.front().type_parameters[i]);
            expect(parameter.binder == packet_template.items.front().symbol_id && parameter.parameter_index == i);
        }
        const auto& template_parameter = type_node(packet_template, packet_template.types.front().type_parameters.front());
        test::require(template_parameter.type_parameters.size() == 1, "template-template parameter head missing");
        expect(type_node(packet_template, template_parameter.type_parameters.front()).binder == template_parameter.declaration);
        std::vector<semantic::item> choices;
        for (const auto& item : published.items)
            if (item.name == "choose")
                choices.push_back(item);
        test::require(choices.size() == 2, "overload declarations missing");
        std::string candidate_reference;
        std::size_t resolved_calls = 0;
        for (const auto& choice : choices) {
            tools::language_query::input query{.project = "app",
                                               .version = published.version,
                                               .configuration = "cpp",
                                               .action = std::string{"references"},
                                               .selector = semantic::selection{.entity = semantic::entity{choice.symbol_id, choice.context}}};
            auto uses = test::decode<tools::language_query::output>(analysis(json::write(query), false));
            auto candidate = std::ranges::find_if(uses.references, [](const auto& use) { return use.resolution == "ambiguous"; });
            test::require(candidate != uses.references.end(), "dependent overload candidates missing");
            expect(!candidate->target && candidate->candidates.size() == 2u && !candidate->dispatch &&
                   candidate->roles == std::vector<semantic::role>{std::string{"call"}});
            expect(std::ranges::contains(candidate->candidates, choices[0].symbol_id) && std::ranges::contains(candidate->candidates, choices[1].symbol_id));
            if (candidate_reference.empty())
                candidate_reference = candidate->id;
            else
                expect(candidate_reference == candidate->id);
            for (const auto& use : uses.references)
                if (use.resolution == "resolved" && use.dispatch == "direct")
                    ++resolved_calls;
        }
        expect(resolved_calls == 2u);
        tools::language_query::input reference_query{.project = "app",
                                                     .version = published.version,
                                                     .configuration = "cpp",
                                                     .action = std::string{"references"},
                                                     .scope = tools::language_query::scope_filter{.files = std::vector<std::string>{"other.cpp"}}};
        auto all_uses = test::decode<tools::language_query::output>(analysis(json::write(reference_query), false));
        auto one_candidate = generic("one_candidate"), unbound = generic("unbound"), calls = generic("calls");
        auto use_from = [&](const auto& function) -> const semantic::records::reference& {
            auto found = std::ranges::find_if(all_uses.references, [&](const auto& use) {
                return use.from == function.items.front().symbol_id && std::ranges::contains(use.roles, std::string{"call"});
            });
            test::require(found != all_uses.references.end(), "unresolved call missing");
            return *found;
        };
        const auto& single = use_from(one_candidate);
        const auto& unknown = use_from(unbound);
        expect(single.resolution == "unresolved" && !single.target && single.candidates.size() == 1u && !single.dispatch);
        expect(unknown.resolution == "unresolved" && !unknown.target && unknown.candidates.empty());
        std::set<std::string, std::less<>> dispatches;
        for (const auto& use : all_uses.references)
            if (use.from == calls.items.front().symbol_id && use.dispatch)
                dispatches.insert(use.dispatch->str());
        expect(dispatches == std::set<std::string, std::less<>>{"direct", "indirect", "virtual"});
        tools::language_query::input scope_query{.project = "app",
                                                 .version = published.version,
                                                 .configuration = "cpp",
                                                 .action = std::string{"scopes"},
                                                 .scope = tools::language_query::scope_filter{.files = std::vector<std::string>{"other.cpp"}}};
        auto scope_result = test::decode<tools::language_query::output>(analysis(json::write(scope_query), false));
        auto entity = [&](std::string_view name, std::string_view kind = "") -> std::string {
            auto found = std::ranges::find_if(published.items, [&](const auto& item) { return item.name == name && (kind.empty() || item.kind == kind); });
            test::require(found != published.items.end(), "scope declaration missing");
            return found->symbol_id;
        };
        auto scopes_for = [&](const std::string& owner) {
            std::vector<const semantic::records::scope*> scopes;
            for (const auto& scope : scope_result.scopes)
                if (scope.semantic_owner == owner)
                    scopes.push_back(&scope);
            return scopes;
        };
        auto edge = [](const auto& scope, std::string_view kind, const std::string& target) {
            return std::ranges::any_of(scope.lookup, [&](const auto& edge) { return edge.kind == kind && edge.target == target; });
        };
        auto facade = scopes_for(entity("facade"));
        test::require(facade.size() == 2,
                      std::format("expected two reopened namespace scopes, received {} of {} scopes", facade.size(), scope_result.scopes.size()));
        expect(facade[0]->id != facade[1]->id && edge(*facade[0], "using_namespace", entity("library")) && facade[1]->lookup.empty());
        std::size_t imported = 0;
        for (const auto& choice : published.items)
            if (choice.name == "exported" && edge(*facade[0], "using_declaration", choice.symbol_id))
                ++imported;
        expect(imported == 2u);
        auto derived = scopes_for(entity("Derived"));
        test::require(derived.size() == 1, "derived scope missing");
        expect(edge(*derived.front(), "base", entity("Base")) && edge(*derived.front(), "using_declaration", entity("inherited", "field")));
        auto library = scopes_for(entity("library"));
        test::require(library.size() == 1, "library scope missing");
        expect(edge(*library.front(), "inline_namespace", entity("extension")) && edge(*library.front(), "unscoped_enum", entity("Choice")));
        auto lexical = scopes_for(entity("lexical"));
        test::require(lexical.size() == 7, "function and nested block scopes missing");
        expect(lexical[1]->lexical_parent == lexical[0]->id && lexical[2]->lexical_parent == lexical[1]->id && lexical[3]->lexical_parent == lexical[1]->id);
        expect(lexical[1]->declared_members.size() == 1u && lexical[2]->declared_members.size() == 1u && lexical[3]->declared_members.size() == 1u &&
               lexical[1]->declared_members != lexical[2]->declared_members && lexical[2]->declared_members != lexical[3]->declared_members);
        expect(edge(*lexical[2], "using_namespace", entity("library")) && lexical[1]->lookup.empty() && lexical[3]->lookup.empty());
        expect(lexical[4]->lexical_parent == lexical[1]->id && lexical[5]->lexical_parent == lexical[4]->id && lexical[6]->lexical_parent == lexical[4]->id &&
               lexical[5]->declared_members != lexical[6]->declared_members);
        auto method_scopes = scopes_for(entity("method"));
        test::require(method_scopes.size() == 3, "out-of-line method scopes missing");
        expect(method_scopes[0]->lexical_parent != method_scopes[1]->lexical_parent && method_scopes[2]->lexical_parent == method_scopes[1]->id);
        tools::language_query::input role_query{.project = "app",
                                                .version = published.version,
                                                .configuration = "cpp",
                                                .action = std::string{"references"},
                                                .selector = semantic::selection{.name = semantic::named{"observed"}}};
        auto observed = test::decode<tools::language_query::output>(analysis(json::write(role_query), false));
        std::map<std::vector<semantic::role>, std::size_t> roles;
        for (const auto& use : observed.references)
            ++roles[use.roles];
        expect(roles[std::vector<semantic::role>{std::string{"write"}}] == 1u &&
               roles[std::vector<semantic::role>{std::string{"read"}, std::string{"write"}}] == 3u &&
               roles[std::vector<semantic::role>{std::string{"read"}}] == 1u);
        tools::language_query::input relation_query{.project = "app",
                                                    .configuration = "cpp",
                                                    .action = std::string{"relations"},
                                                    .selector = semantic::selection{.name = semantic::named{"BaseAgain"}},
                                                    .relations = std::vector<semantic::relation_kind>{"aliases"},
                                                    .depth = 2};
        auto alias_graph = test::decode<tools::language_query::output>(analysis(json::write(relation_query)));
        test::require(alias_graph.relations.size() == 2, "both edges of the alias path must be returned together");
        std::set<std::pair<std::string, std::string>> aliases;
        for (const auto& edge : alias_graph.relations)
            aliases.emplace(edge.from, edge.to);
        expect(aliases.contains({entity("BaseAgain"), entity("BaseAlias")}) && aliases.contains({entity("BaseAlias"), entity("Base")}));
        expect(std::ranges::all_of(alias_graph.relations, [&](const auto& edge) {
            return edge.reference && std::ranges::any_of(alias_graph.references, [&](const auto& reference) {
                       return reference.id == edge.reference && std::ranges::contains(reference.roles, semantic::role::make<"type">());
                   });
        }));
        relation_query.selector = semantic::selection{.name = semantic::named{"Override::invoke"}};
        relation_query.relations = std::vector<semantic::relation_kind>{"overrides"};
        auto overrides = test::decode<tools::language_query::output>(analysis(json::write(relation_query)));
        test::require(overrides.relations.size() == 1, "override relationship missing");
        const auto& overridden = overrides.relations.front();
        expect(overridden.occurrence.has_value() && std::ranges::contains(overrides.occurrences, *overridden.occurrence, &semantic::records::occurrence::id));
        relation_query.selector = semantic::selection{.name = semantic::named{"deferred"}};
        relation_query.relations = std::vector<semantic::relation_kind>{"calls"};
        auto candidates = test::decode<tools::language_query::output>(analysis(json::write(relation_query)));
        test::require(candidates.relations.size() == 2 && candidates.references.size() == 1, "candidate call graph missing");
        expect(candidates.relations[0].resolution == "candidate" && candidates.relations[1].resolution == "candidate" &&
               candidates.relations[0].reference == candidates.relations[1].reference && candidates.items.size() == 3u);
        tools::language_query::input declaration_query{.project = "app",
                                                       .version = published.version,
                                                       .configuration = "cpp",
                                                       .action = std::string{"inspect"},
                                                       .selector = semantic::selection{.name = semantic::named{"Widget::score"}}};
        auto score = test::decode<tools::language_query::output>(analysis(json::write(declaration_query), false));
        test::require(score.items.size() == 1, "method selection did not resolve to one declaration");
        const auto& score_item = score.items.front();
        const auto declaration = std::ranges::find_if(
            score.symbols, [&](const auto& symbol) { return symbol.id == score_item.symbol_id && symbol.ownership.context == score_item.context; });
        test::require(declaration != score.symbols.end() && declaration->parameters.size() == 1, "method declaration details missing");
        const auto& score_record = *declaration;
        const auto& parameter = score_record.parameters.front();
        expect(score_record.visibility == "public" && std::ranges::contains(score_record.modifiers, "const") &&
               score_record.extensions.contains("cpp.attributes"));
        expect(parameter.group == 0u && parameter.index == 0u && parameter.name == "adjustment" && parameter.default_value == "1 + 2" &&
               parameter.annotations.contains("cpp.attributes"));
        declaration_query.selector = semantic::selection{.name = semantic::named{"Widget::cached"}};
        auto cached = test::decode<tools::language_query::output>(analysis(json::write(declaration_query), false));
        test::require(cached.symbols.size() == 1, "field declaration details missing");
        expect(cached.symbols.front().visibility == "protected" && std::ranges::contains(cached.symbols.front().modifiers, "mutable"));
        declaration_query.selector = semantic::selection{.name = semantic::named{"Widget::secret"}};
        auto secret = test::decode<tools::language_query::output>(analysis(json::write(declaration_query), false));
        test::require(secret.symbols.size() == 1, "static member declaration details missing");
        expect(secret.symbols.front().visibility == "private" && std::ranges::contains(secret.symbols.front().modifiers, "static"));
        relation_query.depth = 1;
        relation_query.include = std::vector<std::string>{"declarations"};
        for (const auto& name : {"direct", "listed", "defaulted", "copied", "convert"}) {
            relation_query.selector = semantic::selection{.name = semantic::named{name}};
            auto construction = test::decode<tools::language_query::output>(analysis(json::write(relation_query)));
            const auto constructor = std::ranges::find_if(construction.relations, [&](const auto& relation) {
                return std::ranges::any_of(construction.items, [&](const auto& item) {
                    return item.symbol_id == relation.to && item.kind == "constructor" && (item.name == "Widget" || item.name == "Converted");
                });
            });
            test::require(constructor != construction.relations.end() && constructor->reference.has_value(), "constructor call source missing");
            auto source = std::ranges::find(construction.references, *constructor->reference, &semantic::records::reference::id);
            test::require(source != construction.references.end(), "constructor source reference missing");
            expect(source->from == constructor->from && source->target == constructor->to && source->dispatch == "direct" &&
                   std::ranges::contains(source->roles, semantic::role::make<"call">()) &&
                   construction.relations.size() == (std::string_view{name} == "convert" ? 2u : 1u));
            if (std::string_view{name} == "defaulted" || std::string_view{name} == "convert")
                expect(std::ranges::contains(source->roles, semantic::role::make<"implicit">()));
            if (std::string_view{name} == "direct") {
                auto target = std::ranges::find(construction.symbols, constructor->to, &semantic::records::symbol::id);
                test::require(target != construction.symbols.end() && target->parameters.size() == 1, "constructor declaration missing");
                expect(std::ranges::contains(target->modifiers, "explicit") && target->parameters.front().name == "amount" &&
                       target->parameters.front().default_value == "4");
            }
        }
        auto sdk_symbol = std::ranges::find(published.items, "expected_answer", &semantic::item::name);
        test::require(sdk_symbol != published.items.end(), "SDK declaration missing from published symbols");
        tools::language_query::input sdk_query{.project = "app",
                                               .version = published.version,
                                               .configuration = "cpp",
                                               .action = std::string{"inspect"},
                                               .selector = semantic::selection{.entity = semantic::entity{.symbol_id = sdk_symbol->symbol_id}}};
        auto sdk_detail = test::decode<tools::language_query::output>(analysis(json::write(sdk_query), false));
        expect(std::ranges::any_of(sdk_detail.occurrences, [](const auto& occurrence) {
            const auto& location = occurrence.location.artifact;
            return location && !location->artifact.empty() && location->module == "sdk/native-test" && location->member == "include/answer.hpp";
        })) << "SDK declarations retain their object and member location in the fixed view";
        auto twice = std::ranges::find(published.items, "twice", &semantic::item::name);
        test::require(twice != published.items.end(), "published symbol missing");
        auto symbol_id = twice->symbol_id;
        tools::language_query::input inspect{.project = "app", .action = std::string{"inspect"}};
        inspect.version = published.version;
        inspect.configuration = "cpp";
        inspect.selector = semantic::selection{.entity = semantic::entity{.symbol_id = symbol_id}};
        auto detail_query = inspect;
        detail_query.selector.value()->entity->context = twice->context;
        auto detail = test::decode<tools::language_query::output>(analysis(json::write(detail_query), false));
        expect(detail.version == published.version && !detail.analyzed && detail.status == "complete");
        test::require(detail.items.size() == 1 && detail.items.front().symbol_id == symbol_id, "inspect did not select the published symbol");
        expect(symbol_id.starts_with("sym") && !symbol_id.starts_with("sym-") && twice->context.starts_with("ctx") && detail.environment &&
               detail.environment->starts_with("env") && detail.snapshots.front().snapshot.starts_with("snap"))
            << "the returned view uses public identifiers for round-trip selection and pinned inputs";
        expect(!detail.items.front().definitions.empty() && detail.items.front().definitions.front().position->line == 2u);
        test::require(detail.items.front().type_id.has_value(), "declaration has no structured type");
        auto signature = std::ranges::find(detail.types, *detail.items.front().type_id, &semantic::records::type::id);
        test::require(signature != detail.types.end() && signature->kind == "function", "function signature missing");
        test::require(signature->return_type.has_value() && signature->parameter_groups.size() == 1 &&
                          signature->parameter_groups.front().parameters.size() == 1,
                      "function signature is incomplete");
        auto integer = std::ranges::find(detail.types, *signature->return_type, &semantic::records::type::id);
        expect(integer != detail.types.end() && integer->kind == "primitive" && integer->name == "int");
        expect(signature->parameter_groups.front().parameters.front().type == *signature->return_type);
        expect(detail.items.front().source && detail.items.front().source->contains("return x * 3;"))
            << "inspect returns the definition's body text: " << json::write(detail.items.front().source);
        auto references = inspect;
        references.action = std::string{"references"};
        auto first_use = test::decode<tools::language_query::output>(analysis(json::write(references), false));
        test::require(first_use.references.size() == 2, "reference query did not return all uses");
        expect(first_use.references.front().target == symbol_id);
        expect(first_use.references.front().location.position->line == 3u);
        auto scopes = test::decode<tools::language_query::output>(
            analysis(R"({"project":"app","configuration":"cpp","action":"scopes","scope":{"files":["main.cpp"]}})"));
        test::require(!scopes.scopes.empty(), "no semantic scopes");
        const std::string replaced_expression = "return x * 3";
        const std::string replacement_expression = "int factor = 2; return x * factor";
        const auto replacement = before.find(replaced_expression);
        auto selected = std::ranges::find_if(scopes.scopes, [&](const auto& scope) {
            return scope.kind == "function" && scope.location.source && scope.location.source->begin <= replacement && scope.location.source->end > replacement;
        });
        test::require(selected != scopes.scopes.end(), "function scope missing");
        auto range = *selected->location.source;
        const auto scope_lines = std::format("main.cpp:{}-{}", selected->location.position->line, selected->location.position->end_line);
        auto scoped_text = reading(json::write(json::object{{"project", "app"}, {"path", scope_lines}}));
        expect(scoped_text.text && scoped_text.text->contains(before.substr(range.begin, range.end - range.begin)));
        auto edit = [&](std::string operation) {
            return json::write(json::object{{"project", "app"},
                                            {"agent", "fixer"},
                                            {"operation_id", std::move(operation)},
                                            {"path", "main.cpp"},
                                            {"old_string", replaced_expression},
                                            {"new_string", replacement_expression}});
        };
        // The write holds the function it lands in; the hold persists across a source restart and fences other writers.
        const auto original_edit = changing(edit("fix-function"));
        const auto original_version = test::source_version(port, "app");
        const auto retried = changing(edit("fix-function"));
        expect(retried.revision == original_edit.revision && retried.replayed.value_or(false)) << json::write(retried);
        const auto held = holders();
        test::require(held.size() == 1u && held.front().scope.contains("twice"), "the write held no scope");
        const auto token = held.front().handle;
        const auto held_scope = held.front().scope;
        expect(source->stop() == 0);
        source = start_source(tmp.dir, source_port);
        const auto conflicting_write = json::write(json::object{{"project", "app"},
                                                                {"operation_id", "rewrite-held-scope"},
                                                                {"path", "main.cpp"},
                                                                {"old_string", replacement_expression},
                                                                {"new_string", replaced_expression}});
        // The default handle reads the current file first; its edit then lands in the scope the fixer holds.
        reading(R"({"project":"app","path":"main.cpp"})");
        const auto conflict_reply = agent("edit", conflicting_write, true);
        expect(conflict_reply.contains(R"("code":"scope_conflict")")) << conflict_reply;
        // A disjoint edit in this file moves the function without invalidating its anchored lock.
        const std::string prefix = "// concurrent note\n";
        auto edited = apply_changes(port, "app", created.version, "notes", {{.kind = "edit", .path = "main.cpp", .offset = 0, .count = 0, .text = prefix}});
        auto reread = reading(R"({"project":"app","path":"main.cpp"})");
        expect(reread.revision == edited.version && reread.text && reread.text->starts_with("1\t// concurrent note\n2\t#include <answer.hpp>\n") &&
               reread.text->contains("\tint twice(int x) { int factor = 2; return x * factor; }\n"))
            << json::write(reread);
        expect(std::ranges::any_of(holders(), [&](const auto& moved) { return moved.handle == token && moved.scope == held_scope; }));
        auto compared = line("source_diff", "{\"project\":\"app\",\"base\":{\"version\":" + json::write(created.version) +
                                                "},\"head\":{\"version\":" + json::write(edited.version) + "}}");
        expect(compared.changes && compared.changes->size() == 1u && compared.files && compared.files->size() == 1u);
        expect(compared.diff && compared.diff->starts_with("--- a/main.cpp\n+++ b/main.cpp\n@@ ") && compared.diff->contains("+// concurrent note"));
        expect(edited.files && edited.files->size() == 1u && edited.files->at(0).path == "main.cpp");
        reading(R"({"project":"app","agent":"fixer","path":"main.cpp"})");
        // A whole file the handle read before and that has not changed since answers in one line.
        auto unchanged = reading(R"({"project":"app","agent":"fixer","path":"main.cpp"})");
        expect(unchanged.unchanged_since.has_value() && !unchanged.text) << json::write(unchanged);
        // The plugin closes the handle when its agent ends, which releases the scopes its writes hold.
        const auto closed = test::request(port, http::method::POST, "/api/v1/projects/app/handles/close", R"({"agent":"fixer"})");
        expect(closed.status == 200) << closed.body;
        expect(std::ranges::none_of(holders(), [&](const auto& left) { return left.handle == token; }));
        auto historical = test::decode<tools::language_query::output>(analysis(json::write(inspect), false));
        expect(historical.version == created.version && historical.version == published.version);
        auto second_use = test::decode<tools::language_query::output>(analysis(json::write(references), false));
        expect(second_use.version == published.version &&
               std::ranges::equal(second_use.references, first_use.references, {}, &semantic::records::reference::id, &semantic::records::reference::id));
        inspect.configuration = "cpp";
        inspect.version = edited.version;
        auto updated = test::decode<tools::language_query::output>(analysis(json::write(inspect)));
        expect(updated.items.size() == 1u && updated.items.front().symbol_id == symbol_id);
        expect(updated.reused_units == static_cast<std::uint64_t>(total_parts - 1))
            << "editing a body reuses declarations in that TU and every unchanged file-context contribution";
        expect(updated.version != published.version && updated.version == edited.version);
        const auto changed_artifact = test::decode<tools::language_query::output>(
            analysis(R"({"project":"app","configuration":"artifact","action":"relations","selector":{"name":{"text":"twice"}},"relations":["emits"]})"));
        expect(changed_artifact.version == edited.version && changed_artifact.relations.size() == 1u &&
               test::slurp(artifact_reads) == "native\nnative\nnative\n")
            << "changed artifact and source shards replace the native contribution";
        const auto linked_without_debug = test::decode<tools::language_query::output>(
            analysis(R"({"project":"app","configuration":"artifact-without-debug","action":"relations","relations":["emits"],"direction":"outgoing"})"));
        std::set<std::string, std::less<>> linked_names;
        std::set<semantic::symbol_id> source_overloads;
        for (const auto& edge : linked_without_debug.relations) {
            test::require(edge.detail && std::get<semantic::records::emission_detail>(edge.detail->variant()).evidence == "linkage_name",
                          "the executable without debug info must use linkage evidence");
            for (const auto& item : linked_without_debug.items)
                if (item.symbol_id == edge.to && item.domain == "native" && item.name.starts_with("_Z6choose")) {
                    linked_names.insert(item.name);
                    source_overloads.insert(edge.from);
                }
        }
        expect(source_overloads.size() == 2u && linked_names == std::set<std::string, std::less<>>{"_Z6choosei", "_Z6choosel"})
            << config::write(linked_without_debug);
        references.version = updated.version;
        auto moved_use = test::decode<tools::language_query::output>(analysis(json::write(references), false));
        expect(moved_use.references.size() == 2 && moved_use.references.front().location.position->line == 4u);
        tools::language_query::input alternating{.project = "app",
                                                 .version = original_version,
                                                 .configuration = "paired",
                                                 .action = std::string{"symbols"},
                                                 .selector = semantic::selection{.name = semantic::named{.text = "twice"}},
                                                 .outputs = {{"combined"}}};
        auto branch = prepare_graph(alternating);
        expect(branch.status == "complete" && branch.version == original_version && branch.reused_units > 0u && branch.items.size() == 2u &&
               branch.snapshots.size() == 1u && branch.snapshots.front().worldline == "main");
        expect(last_directory() == workspace_directory && test::slurp(workspace_directory / "main.cpp") == after)
            << "a different worldline uses the existing profile slot and installs its source";
        alternating.version = edited.version;
        auto returned = prepare_graph(alternating);
        expect(returned.status == "complete" && returned.version == edited.version && returned.items.size() == 2u && returned.snapshots.size() == 1u &&
               returned.snapshots.front().worldline == "main");
        expect(last_directory() == workspace_directory && test::slurp(workspace_directory / "main.cpp") == prefix + after)
            << "returning to main synchronizes from the slot's actual installed source";
        auto pinned = [&](std::string operation) {
            return "{\"project\":\"app\",\"operation\":" + json::write(operation) +
                   ",\"configurations\":[\"native\"],\"version\":" + json::write(edited.version) + "}";
        };
        struct build_output {
            std::vector<builds::exported_file> exports;
        };
        struct execution {
            bool ok;
            std::string revision;
            std::vector<build_output> results;
        };
        auto built = test::decode<execution>(agent("execute", pinned("build")));
        expect(built.ok && built.revision == *edited.version);
        auto tested = test::decode<execution>(agent("execute", pinned("package")));
        expect(tested.ok && tested.revision == *edited.version) << config::write(tested);
        test::require(tested.ok && !tested.results.at(0).exports.empty(), "test produced no artifact");
        auto exported = tested.results.at(0).exports.at(0);
        expect(exported.executable && exported.delivery_error.empty());
        auto chunk_args = [&](std::string project, std::uint64_t offset, std::uint64_t length) {
            return "{\"project\":" + json::write(project) + ",\"digest\":" + json::write(exported.digest) + ",\"offset\":" + std::to_string(offset) +
                   ",\"length\":" + std::to_string(length) + "}";
        };
        agent("artifact", chunk_args("app", 0, 0), true);
        agent("artifact", chunk_args("app", exported.size + 1, 1024), true);
        std::string binary;
        for (std::uint64_t offset = 0;;) {
            auto chunk = test::decode<tools::artifact::output>(agent("artifact", chunk_args("app", offset, 4096)));
            test::require(chunk.offset == offset && chunk.total == exported.size, "artifact range differs");
            auto bytes = tools::lines::unbase64(chunk.data_base64);
            test::require(chunk.next_offset == offset + bytes.size(), "artifact did not advance");
            binary += bytes;
            if (chunk.eof)
                break;
            offset = chunk.next_offset;
        }
        expect(binary.size() == exported.size);
        auto local = tmp.dir / "downloaded-app";
        test::spit(local, binary);
        std::filesystem::permissions(local, std::filesystem::perms::owner_exec, std::filesystem::perm_options::add);
        test::child deployed{test::command(local, tmp.dir)};
        expect(deployed.wait() == 0) << "the retrieved executable runs locally";
        expect(!std::filesystem::exists(tmp.dir / "source/.analysis"));
        expect(artifact_worker->stop() == 0 && worker.stop() == 0 && gateway.stop() == 0);
        {
            semantic::store stored{std::filesystem::path{doc.server.storage} / ".semantic", {.bytes = 0}, [] {
                                       return std::chrono::system_clock::now() - std::chrono::hours{48};
                                   }};
            nodes::local_node source_records{tmp.dir / "source" / constants::repositories_directory / "app", false, true};
            const auto artifact_view = publication_selection{changed_artifact}.load(stored, source_records);
            const auto cpp_before = publication_selection{published}.load(stored, source_records);
            const auto cpp_after = publication_selection{updated}.load(stored, source_records);
            auto declaration_channel = [&](const auto& view) -> std::string {
                for (const auto& piece : view->pieces) {
                    const auto& unit = piece->unit;
                    const auto key = json::read<language::cpp::contribution_key>(unit.recipe.unit.name);
                    if (key && key->translation_unit == "main.cpp" && key->contribution == "declarations") {
                        const auto channel = std::ranges::find(unit.output_channels, "declarations", &semantic::channel::name);
                        test::require(channel != unit.output_channels.end(), "C++ declaration channel missing");
                        return channel->value;
                    }
                }
                throw std::runtime_error("C++ main declaration contribution missing");
            };
            expect(declaration_channel(cpp_before) == declaration_channel(cpp_after))
                << "body-only and source-position edits preserve the declaration channel across real clice TU recomputation";
            std::string declaration_shard;
            for (const auto& piece : cpp_before->pieces) {
                const auto key = json::read<language::cpp::contribution_key>(piece->unit.recipe.unit.name);
                if (key && key->translation_unit == "main.cpp" && key->contribution == "declarations")
                    declaration_shard = piece->id;
            }
            expect(!declaration_shard.empty() && std::ranges::any_of(cpp_after->pieces, [&](const auto& piece) { return piece->id == declaration_shard; }))
                << "a real edit reuses the same immutable declaration shard within the recomputed TU";
            expect(std::ranges::any_of(cpp_after->pieces, [](const auto& piece) {
                return std::ranges::any_of(
                    piece->symbols(), [](const auto& symbol) { return symbol.name == "expected_answer" && symbol.extensions.contains("cpp.constant_digest"); });
            })) << "clice's evaluated SDK constant reaches the persistent declaration input";
            expect(std::ranges::any_of(artifact_view->pieces, [](const auto& piece) {
                return piece->unit.recipe.unit.provider == "native-artifact" &&
                       std::ranges::any_of(piece->unit.observed_dependencies,
                                           [](const auto& read) {
                                               return read.kind == semantic::dependency_kind::enumeration && read.selection &&
                                                      std::ranges::contains(read.selection->files, "main.cpp");
                                           }) &&
                       std::ranges::any_of(piece->unit.observed_dependencies, [](const auto& read) {
                           return read.kind == semantic::dependency_kind::source && read.key == "main.cpp" && !read.value.empty();
                       });
            })) << "native source mapping persists both file membership and content reads";
            const auto pinned = publication_selection{published}.load(stored, source_records);
            std::map<std::string, std::string, std::less<>> sources;
            for (const auto& piece : pinned->pieces) {
                for (const auto& input : piece->unit.direct_inputs)
                    if (input.kind == semantic::input_kind::file)
                        sources[input.name] = input.object;
                for (const auto& read : piece->unit.observed_dependencies)
                    if (read.kind == semantic::dependency_kind::source)
                        sources[read.key] = read.value;
            }
            const auto& unit = pinned->pieces.front()->unit;
            expect(std::ranges::any_of(unit.direct_inputs, [](const auto& input) { return input.kind == semantic::input_kind::tool && !input.object.empty(); }))
                << "clice compiler observations reach the persisted Fughetta contribution";
            expect(std::ranges::any_of(unit.direct_inputs,
                                       [](const auto& input) {
                                           return input.kind == semantic::input_kind::provider && input.type == "clice/configuration" && !input.object.empty();
                                       }) &&
                   std::ranges::none_of(unit.direct_inputs, [](const auto& input) { return input.kind == semantic::input_kind::artifact; }))
                << "clice's selected compilation records replace the whole preparation artifact input";
            const auto options = unit.recipe.options;
            stored.sweep();
            test::require(!stored.candidates("app", options, {{"app", sources}}).empty(),
                          "byte pressure must retain candidates whose shards are pinned by the checkpoint");
        }
        test::child restored_gateway{test::gateway_command(SERVICE_EXECUTABLE, tmp.dir, {"config.json"})};
        test::ready(restored_gateway, port);
        test::child restored_worker{test::worker_command(SERVICE_EXECUTABLE, tmp.dir, {"worker.json"})};
        test::eventually(
            [&] {
                test::require(!restored_worker.finished(), restored_worker.output());
                auto workers = test::request(port, http::method::GET, "/api/v1/workers");
                return workers.status == 200 && workers.body != "[]";
            },
            std::chrono::seconds{60});
        auto continued_project = test::decode<tools::language_query::output>(
            analysis("{\"project\":\"app\",\"configuration\":\"cpp\",\"action\":\"symbols\",\"version\":" + json::write(created.version) + "}"));
        expect(continued_project.status == "complete" && continued_project.version == created.version && continued_project.environment == focused.environment &&
               continued_project.items.size() > 1u && continued_project.reused_units == static_cast<std::uint64_t>(total_parts))
            << "preparation reuses contributions retained after restart: " << config::write(continued_project);
        const auto after_reclamation = test::decode<tools::language_query::output>(analysis(batched_request, false));
        expect(after_reclamation.status == "complete" && after_reclamation.version == waiting.version)
            << "the same source revision uses the completed publication after restart";
        auto recovered = test::decode<tools::language_query::output>(analysis(json::write(inspect)));
        expect(recovered.status == "complete" && recovered.reused_units == static_cast<std::uint64_t>(total_parts) && recovered.version == edited.version &&
               recovered.items.size() == 1u && recovered.items.front().symbol_id == symbol_id)
            << "restarted services reuse retained contributions for the previously analyzed edited revision: " << config::write(recovered);
        // The restarted gateway has no completed tasks for this composed profile.
        auto main_query = alternating;
        alternating.version = original_version;
        auto concurrent = std::async(std::launch::async, [&] { return prepare_graph(main_query); });
        branch = prepare_graph(alternating);
        returned = concurrent.get();
        expect(branch.status == "complete" && branch.version == original_version && branch.items.size() == 2u && branch.snapshots.size() == 1u &&
               branch.snapshots.front().worldline == "main")
            << config::write(branch);
        expect(returned.status == "complete" && returned.version == edited.version && returned.items.size() == 2u && returned.snapshots.size() == 1u &&
               returned.snapshots.front().worldline == "main")
            << config::write(returned);
        for (auto [result, definition_line] : {std::pair{&branch, 2u}, std::pair{&returned, 3u}})
            expect(std::ranges::all_of(result->items, [&](const auto& item) {
                return item.definitions.size() == 1u && item.definitions.front().source->path == "main.cpp" &&
                       item.definitions.front().position->line == definition_line;
            })) << "both output stages retain their worldline's source positions during concurrent queries";
        expect(branch.version != returned.version) << "concurrent queries retain their own source revisions";
        auto added = applied("{\"project\":\"app\",\"observed\":" + json::write(edited.version) +
                             ",\"operation_id\":\"optional-header\",\"changes\":[{\"kind\":\"create\",\"path\":\"optional.hpp\",\"text\":\"inline int "
                             "optional_value = 7;\\n\"}]}");
        auto optional_query = R"({"project":"app","configuration":"cpp","action":"symbols","selector":{"name":{"text":"optional_value"}}})";
        auto appeared = test::decode<tools::language_query::output>(analysis(optional_query));
        expect(appeared.status == "complete" && appeared.reused_units >= static_cast<std::uint64_t>(main_parts) && !appeared.items.empty())
            << "a newly present include invalidates the TU that observed its absence: " << appeared.status << " reused=" << appeared.reused_units
            << " items=" << appeared.items.size();
        applied("{\"project\":\"app\",\"observed\":" + json::write(added.version) +
                ",\"operation_id\":\"remove-optional-header\",\"changes\":[{\"kind\":\"remove\",\"path\":\"optional.hpp\"}]}");
        auto withdrawn = test::decode<tools::language_query::output>(analysis(optional_query));
        expect(withdrawn.status == "complete" && withdrawn.reused_units == static_cast<std::uint64_t>(total_parts) && withdrawn.items.empty())
            << "removing the include restores the earlier contribution without retaining the deleted declaration";
        const std::string generator = R"python(import json, pathlib, sys
directory = pathlib.Path("generated")
directory.mkdir(exist_ok=True)
files = []
if pathlib.Path("choice.txt").read_text() == "yes":
    (directory / "value.hpp").write_text("inline int generated_value = 9;\n")
    files.append("generated/value.hpp")
pathlib.Path(sys.argv[1]).write_text(json.dumps({"files": files}))
)python";
        const std::string generated_include = "\n#if __has_include(\"generated/value.hpp\")\n#include \"generated/value.hpp\"\n#endif\n";
        auto generated_source =
            applied("{\"project\":\"app\",\"observed\":" + json::write(withdrawn.version) +
                    ",\"operation_id\":\"add-generator\",\"changes\":[{\"kind\":\"create\",\"path\":\"generate.py\",\"text\":" + json::write(generator) +
                    "},{\"kind\":\"create\",\"path\":\"choice.txt\",\"text\":\"yes\"},{\"kind\":\"edit\",\"path\":\"other.cpp\",\"offset\":" +
                    std::to_string(other_source.size()) + ",\"count\":0,\"text\":" + json::write(generated_include) + "}]}");
        builds::config<"command"> generation_options;
        generation_options.operations["generate"] = {.argv = {"python3", "generate.py", "${reports}/generated.json"},
                                                     .outputs = {{"headers", {"directory", "generated", "directory"}}}};
        // Every configuration on the native build directory generates before it configures.
        const std::vector<std::string> native_directory{"native", "cpp", "cpp-batched", "artifact", "paired", "isolated"};
        for (const auto& name : native_directory) {
            auto& generated_build = project_settings.configurations.at(name);
            generated_build.builders["generator"] = builds::builder{builds::with<"command">{.options = generation_options}};
            generated_build.tasks["generate"] = {.builder = "generator", .operation = "generate", .generated_manifest = "generated.json"};
            generated_build.tasks.at("configure").after.push_back("generate");
        }
        save_settings();
        const auto generated_query = R"({"project":"app","configuration":"cpp","action":"symbols","selector":{"name":{"text":"generated_value"}}})";
        auto generated = test::decode<tools::language_query::output>(analysis(generated_query));
        expect(generated.status == "complete" && !generated.items.empty());
        const publication_selection generated_with_header{generated};
        const auto generated_directory = last_directory();
        auto paired_generated = prepare_graph({.project = "app",
                                               .configuration = "paired",
                                               .action = std::string{"symbols"},
                                               .selector = semantic::selection{.name = semantic::named{.text = "generated_value"}},
                                               .outputs = std::vector<std::string>{"combined"}});
        expect(paired_generated.status == "complete" && paired_generated.items.size() == 2u)
            << "another stage in the same directory retains the graph's generated files";
        auto withdrawn_generated =
            applied("{\"project\":\"app\",\"observed\":" + json::write(generated_source.version) +
                    ",\"operation_id\":\"withdraw-generated\",\"changes\":[{\"kind\":\"edit\",\"path\":\"choice.txt\",\"offset\":0,\"count\":3,\"text\":"
                    "\"no\"}]}");
        auto retracted = test::decode<tools::language_query::output>(analysis(generated_query));
        expect(retracted.status == "complete" && retracted.items.empty() && retracted.reused_units >= static_cast<std::uint64_t>(main_parts) &&
               !std::filesystem::exists(generated_directory / "generated/value.hpp"))
            << "the producer retracts its former header before analysis and preserves the unrelated TU";
        applied("{\"project\":\"app\",\"observed\":" + json::write(withdrawn_generated.version) +
                ",\"operation_id\":\"restore-generated\",\"changes\":[{\"kind\":\"edit\",\"path\":\"choice.txt\",\"offset\":0,\"count\":2,\"text\":\"yes\"}]}");
        generated = test::decode<tools::language_query::output>(analysis(generated_query));
        expect(generated.status == "complete" && !generated.items.empty());
        for (const auto& name : native_directory)
            std::erase(project_settings.configurations.at(name).tasks.at("configure").after, "generate");
        save_settings();
        auto retired = test::decode<tools::language_query::output>(analysis(generated_query));
        expect(retired.status == "complete" && retired.items.empty() && last_directory() == generated_directory &&
               !std::filesystem::exists(generated_directory / "generated/value.hpp"))
            << "a producer leaving the graph withdraws its files from the reused directory";
        // A pure sealed body edit bypasses compilation completely via CRDT anchor reprojection.
        {
            auto current_main = test::decode<tools::source_operations::output>(test::worldline(port, "app", "read", R"("path":"main.cpp")"));
            const std::string old_factor = "int factor = 2;";
            const std::string new_factor = "int factor = 2;\n    factor += 3;";
            const auto factor_pos = current_main.text->find(old_factor);
            test::require(factor_pos != std::string::npos, "factor statement missing");
            tools::language_query::input baseline = inspect;
            baseline.version = current_main.version;
            analysis(json::write(baseline));
            // Comment-only edit on top of the file bypasses compilation via CRDT reprojection (including diagnostics/inspect).
            auto comment_edit = applied("{\"project\":\"app\",\"observed\":" + json::write(current_main.version) +
                                        ",\"operation_id\":\"comment-only-zero-compile\",\"changes\":[{\"kind\":\"edit\",\"path\":\"main.cpp\",\"offset\":0,"
                                        "\"count\":0,\"text\":\"// zero-compile comment\\n\"}]}");
            tools::language_query::input comment_query = inspect;
            comment_query.version = comment_edit.version;
            auto comment_reprojected = test::decode<tools::language_query::output>(analysis(json::write(comment_query), false));
            expect(!comment_reprojected.analyzed && comment_reprojected.version == comment_edit.version)
                << "comment-only edit must answer inspect with zero compilation";
            // A sealed body edit after a published view of the comment revision keeps that view's facts usable.
            tools::language_query::input comment_base = inspect;
            comment_base.version = comment_edit.version;
            analysis(json::write(comment_base));
            const auto shifted_factor_pos = factor_pos + std::string{"// zero-compile comment\n"}.size();
            auto body_only_edit = applied(R"({"project":"app","observed":)" + json::write(comment_edit.version) +
                                          ",\"operation_id\":\"sealed-body-only\",\"changes\":[{\"kind\":\"edit\",\"path\":\"main.cpp\",\"offset\":" +
                                          std::to_string(shifted_factor_pos) + ",\"count\":" + std::to_string(old_factor.size()) +
                                          ",\"text\":" + json::write(new_factor) + "}]}");
            expect(body_only_edit.reach && *body_only_edit.reach == "body_only");
            auto zero_compile = inspect;
            zero_compile.version = body_only_edit.version;
            auto reprojected = test::decode<tools::language_query::output>(analysis(json::write(zero_compile), false));
            expect(!reprojected.analyzed && reprojected.version == body_only_edit.version) << "sealed body edit must answer inspect with zero compilation";
            expect(reprojected.items.size() == 1u && reprojected.items.front().source && reprojected.items.front().source->contains("factor += 3;"))
                << "zero-compile inspect must reproject body anchors and return updated body text";
        }
        expect(restored_worker.stop() == 0 && restored_gateway.stop() == 0 && source->stop() == 0);
        {
            semantic::store persisted{std::filesystem::path{doc.server.storage} / ".semantic"};
            nodes::local_node source_records{tmp.dir / "source" / constants::repositories_directory / "app", false, true};
            auto parts = [&](const publication_selection& selected, const std::optional<std::string>& tu = {}) {
                std::map<semantic::unit_id, std::vector<semantic::shard_id>> out;
                const auto loaded = selected.load(persisted, source_records);
                for (const auto& piece : loaded->pieces) {
                    const auto& unit = piece->unit;
                    const auto key = json::read<language::cpp::contribution_key>(unit.recipe.unit.name);
                    if (key && (!tu || key->translation_unit == *tu))
                        out[unit.id].push_back(piece->id);
                }
                for (auto& [unit, shards] : out)
                    std::ranges::sort(shards);
                return out;
            };
            expect(bool(parts(publication_selection{recovered}, "main.cpp") == parts(publication_selection{appeared}, "main.cpp")))
                << "an optional include retains every unaffected main-TU immutable contribution";
            expect(bool(parts(publication_selection{recovered}) == parts(publication_selection{withdrawn})))
                << "withdrawing the include restores the exact earlier complete contribution set";
            expect(bool(parts(generated_with_header, "main.cpp") == parts(publication_selection{retracted}, "main.cpp")))
                << "generated-output retraction retains unrelated TU parts by identity";
        }
    };
};
} // namespace

auto main(int argc, const char** argv) -> int {
    boost::ut::suite<"analysis">{cases};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
