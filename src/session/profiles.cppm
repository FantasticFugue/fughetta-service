export module profiles;
import std;
import native;
import async;
import meta;
import json;
import content;
import records;
export import evaluation;
export import helper;
import toolchain;
export import build;
export import clice;
export import llvm;
export import jvm;
export import clr;
export import pinvoke;
export import jni;
export import pybind;
export import typescript;
export import ty;
export import ruff;
export import rust;
export import kotlin;
export import scala;
export import fsharp;
export import csharp;

export namespace language {
template <class Implementation> auto port_type(std::string_view port) -> std::string_view {
    if constexpr (requires { Implementation::input_type(port); })
        return Implementation::input_type(port);
    else
        return port;
}

template <class Implementation> auto executes_project_code(const typename Implementation::options& options) -> bool {
    if constexpr (requires { options.env.empty(); })
        if (!options.env.empty())
            return true;
    return Implementation::executes_project_code(options);
}

// The language server of an analysis: a provider by name and that provider's options.
template <meta::fixed_string Name> struct with {
    using implementation = server<Name>;
    static constexpr std::string_view name = Name.view();
    builds::literal<Name> provider{};
    config<Name> options;
};

// The language servers this program knows; an analysis names one of them or is refused when parsed.
template <meta::fixed_string... Names> struct catalog {
    static_assert(((frontend<server<Names>> + domain_reader<server<Names>> + bridge<server<Names>> == 1) && ...));
    static_assert(meta::distinct(std::array{std::string_view{Names}...}));
    using choice = json::tagged<"provider", with<Names>...>;
    static auto validators() -> const std::vector<input_validator>& {
        static const auto registry = [] {
            std::vector<input_validator> out;
            auto add = [&]<meta::fixed_string Name>() {
                for (auto validator : language::input_validators<server<Name>>()) {
                    if (std::ranges::any_of(out, [&](const input_validator& known) { return known.type == validator.type; }))
                        throw std::invalid_argument("duplicate provider input validator: " + std::string{validator.type});
                    out.push_back(std::move(validator));
                }
            };
            (add.template operator()<Names>(), ...);
            return out;
        }();
        return registry;
    }
    template <class Visitor> static auto dispatch(std::string_view provider, Visitor&& visitor) {
        using first = std::tuple_element_t<0, std::tuple<server<Names>...>>;
        using result = decltype(visitor.template operator()<first>());
        using entry = std::pair<std::string_view, result (*)(std::remove_reference_t<Visitor>&)>;
        static constexpr std::array<entry, sizeof...(Names)> table{
            {{Names.view(), +[](std::remove_reference_t<Visitor>& call) -> result { return call.template operator()<server<Names>>(); }}...}};
        const auto found = std::ranges::find(table, provider, &entry::first);
        if (found == table.end())
            throw std::invalid_argument("unknown analysis provider: " + std::string{provider});
        return found->second(visitor);
    }
    static auto describe() -> std::vector<description> {
        std::vector<description> out;
        auto add = [&]<meta::fixed_string Name>() {
            using implementation = server<Name>;
            typename implementation::options options;
            description value{
                .id = std::string{Name.view()}, .roles = {role<implementation>}, .configuration_schema = json::schema<typename implementation::options>()};
            if constexpr (frontend<implementation>)
                value.emits = emitted<implementation>();
            if constexpr (domain_reader<implementation>)
                value.reads = std::string{implementation::domain::name};
            for (const auto name : implementation::facts)
                value.facts.emplace_back(std::string{name});
            value.channels = implementation::channels();
            value.conventions = language::conventions<implementation>();
            value.operations = language::operations<implementation>();
            value.unit_kind = implementation::unit_kind;
            value.adapter = implementation::adapter::transport;
            if constexpr (requires { implementation::update_granularity; })
                value.update_granularity = implementation::update_granularity;
            value.needs = implementation::requirements(options);
            value.executes_project_code = language::executes_project_code<implementation>(options);
            if constexpr (requires { implementation::model_code; })
                value.model_code = implementation::model_code;
            if constexpr (requires { implementation::negotiated; })
                value.negotiated = implementation::negotiated;
            if constexpr (requires { implementation::dependency_reads; })
                value.dependency_reads = implementation::dependency_reads;
            value.ports.push_back({"source", "source_snapshot", port_direction::input, true});
            for (auto input : implementation::inputs) {
                bool required = true, multiple = false;
                if constexpr (requires { implementation::required_inputs(options); })
                    required = std::ranges::contains(implementation::required_inputs(options), input);
                if constexpr (requires { implementation::multiple_inputs; })
                    multiple = implementation::multiple_inputs;
                if constexpr (requires { implementation::multiple_input(input); })
                    multiple = implementation::multiple_input(input);
                value.ports.push_back({std::string{input}, std::string{port_type<implementation>(input)}, port_direction::input, required, multiple});
                if constexpr (requires { implementation::consumed_facts(input); })
                    value.ports.back().facts = implementation::consumed_facts(input);
            }
            value.ports.push_back({"facts", "semantic_shard", port_direction::output, true, true});
            for (const auto& [suffix, language] : implementation::documents)
                if (!std::ranges::contains(value.languages, language))
                    value.languages.emplace_back(language);
            out.push_back(std::move(value));
        };
        (add.template operator()<Names>(), ...);
        return out;
    }
    // The language ID provider `name` tells the server a document at `path` is in; none when it does not read the document.
    static auto document(std::string_view name, std::string_view path) -> std::optional<std::string_view> {
        auto extension = std::filesystem::path(path).extension().string();
        if (extension.empty())
            return std::nullopt;
        std::optional<std::string_view> out;
        auto look = [&](const auto& documents) {
            for (auto& [suffix, id] : documents)
                if (suffix == std::string_view{extension}.substr(1))
                    out = id;
        };
        (void)((name == Names.view() && (look(server<Names>::documents), true)) || ...);
        return out;
    }
};
using providers = catalog<"clice", "rust", "typescript", "ty", "ruff", "native-artifact", "jvm-artifact", "clr-artifact", "python-runtime", "pinvoke", "jni",
                          "pybind", "kotlin", "scala", "fsharp", "csharp", "external">;
using provider = providers::choice;
inline auto describe_provider(const provider& configured) -> description {
    return configured.visit([](const auto& value) -> description {
        using implementation = typename std::remove_cvref_t<decltype(value)>::implementation;
        if constexpr (requires { implementation::registration(value.options); }) {
            auto out = implementation::registration(value.options);
            // A registered helper is a frontend unless it names the domain it reads.
            out.roles = {out.reads ? roles::reader : roles::frontend};
            out.adapter = adapter_kind::helper;
            out.needs = implementation::requirements(value.options);
            out.executes_project_code = language::executes_project_code<implementation>(value.options);
            for (const auto& [_, language] : value.options.documents)
                if (!std::ranges::contains(out.languages, language))
                    out.languages.push_back(language);
            return out;
        } else {
            const auto entries = providers::describe();
            auto out = *std::ranges::find_if(entries, [](const description& entry) { return entry.id == std::remove_cvref_t<decltype(value)>::name; });
            out.needs = implementation::requirements(value.options);
            out.executes_project_code = language::executes_project_code<implementation>(value.options);
            if constexpr (requires { implementation::required_inputs(value.options); }) {
                const auto required = implementation::required_inputs(value.options);
                for (auto& port : out.ports)
                    if (port.direction == port_direction::input && port.type != "source_snapshot")
                        port.required = std::ranges::contains(required, port.name);
            }
            return out;
        }
    });
}
inline auto make_adapter(native::scheduler scheduler, io::command command, session_state identity,
                         std::map<std::string, std::vector<std::string>, std::less<>> commands = {}, toolchain::identity runtime = {},
                         document_loader loader = {}, std::optional<description> registration = {}, object_loader objects = {},
                         std::filesystem::path cache = {}) -> std::unique_ptr<adapter> {
    if (registration) {
        if (registration->id != identity.provider || registration->adapter != adapter_kind::helper)
            throw std::invalid_argument("external provider registration does not describe its session");
        auto result =
            std::make_unique<helper_adapter>(scheduler, std::move(command), std::move(identity), std::move(commands), std::move(runtime), std::move(loader));
        result->dependency_reads(registration->dependency_reads);
        result->objects(std::move(objects));
        result->cache(std::move(cache));
        return result;
    }
    return providers::dispatch(identity.provider, [&]<class Implementation>() -> std::unique_ptr<adapter> {
        auto result = std::make_unique<typename Implementation::adapter>(scheduler, std::move(command), std::move(identity), std::move(commands),
                                                                         std::move(runtime), std::move(loader));
        if constexpr (std::same_as<typename Implementation::adapter, helper_adapter> && requires { Implementation::dependency_reads; })
            result->dependency_reads(Implementation::dependency_reads);
        result->objects(std::move(objects));
        result->cache(std::move(cache));
        return result;
    });
}

struct execution {
    json::named<"requires", builds::requirements> needs{};
    builds::limits limits{};
    semantic::budget budget{};
    std::optional<std::string> directory_group{};
};
struct defaults {
    std::optional<std::uint64_t> relation_depth{};
    language::execution execution{};
};
struct build_input {
    std::string configuration, task, output;
};
struct reference {
    std::string stage, output;
};
// A semantic output in another Fughetta project. A call fixes its version
// before preparing any consumer; continuation retains that same selection.
struct project_input {
    std::string project, worldline, configuration, output;
    std::optional<std::string> version;
};
using input = std::variant<build_input, reference, project_input>;
struct stage {
    provider server;
    std::string build_configuration{};
    std::map<std::string, std::vector<language::input>, std::less<>> inputs{};
    std::vector<std::string> after{};
    language::execution execution{};
};
struct configuration {
    language::defaults defaults{};
    std::map<std::string, stage, std::less<>> stages;
    std::map<std::string, std::vector<reference>, std::less<>> outputs;
};
struct dependency_computation {
    configuration profile;
    std::map<std::string, builds::configuration, std::less<>> builds;
    std::map<std::string, std::string, std::less<>> toolchains;
    std::string project;
};
struct computation {
    configuration profile;
    std::map<std::string, builds::configuration, std::less<>> builds;
    std::map<std::string, std::string, std::less<>> toolchains;
    std::string project;
    // Flattened by explicit project/worldline/configuration/output selection.
    std::map<std::string, dependency_computation, std::less<>> dependencies;
};
} // namespace language

export namespace recipes {
using kind = json::literal<"cpp-cmake", "cpp-cmake-vcpkg", "cpp-cmake-conan", "cpp-meson", "kotlin-gradle", "kotlin-gradle-jni", "dotnet-msbuild", "python-uv",
                           "python-cpp-pybind", "python-meson-native", "custom-command">;

struct overrides {
    std::optional<json::object> build;
    std::optional<json::object> analysis;
};

struct preset {
    std::optional<kind> recipe;
    std::optional<std::string> source_dir, build_dir, cmake_preset, toolchain_file, native_source_dir, native_artifact;
    std::optional<std::string> python_module, python_distribution, python_declarations;
    std::optional<std::string> compilation_database, compilation_database_root;
    std::optional<std::vector<std::string>> extra_cmake_args, targets, test_command, command, projects, python_trace_imports;
    std::optional<std::vector<std::string>> conan_generators;
    std::optional<bool> conan_cmake_layout;
    std::optional<bool> export_compile_commands;
    std::optional<builds::environment> env;
    std::optional<recipes::overrides> overrides;
};

using presets = std::map<std::string, preset, std::less<>>;

struct expanded {
    builds::configuration build;
    language::configuration analysis;
};

auto expand(const std::string& name, const preset& choice) -> expanded;
auto overlay(json::value base, const json::value& patch) -> json::value;
} // namespace recipes

namespace recipes {
namespace {
template <class T> auto decode(const json::value& value, std::string_view field) -> T {
    auto decoded = json::from_value<T, json::defaults, json::strict>(value);
    if (!decoded)
        throw std::invalid_argument(std::format("{}: {}", field, decoded.error().what()));
    return std::move(*decoded);
}

auto path(const std::string& part) -> std::string { return "${tree}/" + part; }

void step(builds::configuration& build, const std::string& name, builds::adapter<"command">::operation command, std::vector<std::string> after = {},
          const std::vector<std::string>& tools = {}) {
    const auto builder_name = tools.empty() ? "commands" : name;
    auto& builder = build.builders.try_emplace(builder_name, builds::with<"command">{}).first->second;
    auto& selected = std::get<builds::with<"command">>(builder.variant());
    selected.options.operations.emplace(name, std::move(command));
    builds::combine(selected.needs.get(), builds::tools(tools));
    build.tasks[name] = {.builder = builder_name, .operation = name, .after = std::move(after)};
}

void test(builds::configuration& build, const preset& choice, const std::string& source, const std::string& after, const builds::environment& env = {}) {
    if (!choice.test_command)
        return;
    step(build, "test", {.argv = *choice.test_command, .working_dir = source, .env = env}, {after});
    build.operations["test"] = {.tasks = {"test"}};
}

auto facts(const std::string& stage) -> language::reference { return {stage, "facts"}; }

template <meta::fixed_string Provider>
void stage(language::configuration& analysis, const std::string& config, const std::string& id,
           std::map<std::string, std::vector<language::input>, std::less<>> inputs = {}, language::config<Provider> options = {}) {
    analysis.stages.emplace(id, language::stage{.server = language::with<Provider>{.provider = {Provider.view()}, .options = std::move(options)},
                                                .build_configuration = config,
                                                .inputs = std::move(inputs)});
    analysis.outputs["facts"].push_back(facts(id));
}

void clice(language::configuration& analysis, const std::string& name, const std::string& id, const std::string& task, const preset& choice) {
    if (choice.compilation_database) {
        if (!choice.compilation_database_root)
            throw std::invalid_argument("compilation_database_root is required with compilation_database");
        stage<"clice">(analysis, name, id, {},
                       {.existing_database = language::clice_database{*choice.compilation_database, *choice.compilation_database_root}});
    } else {
        if (choice.compilation_database_root)
            throw std::invalid_argument("compilation_database is required with compilation_database_root");
        stage<"clice">(analysis, name, id, {{"compilation_database", {language::build_input{name, task, "compilation_database"}}}});
    }
}

void cmake(expanded& recipe, const std::string& name, const preset& choice, kind type, const std::string& source, const std::string& directory) {
    auto& build = recipe.build;
    builds::config<"cmake"> options{.source_dir = source,
                                    .build_dir = directory,
                                    .preset = choice.cmake_preset.value_or(""),
                                    .toolchain_file = choice.toolchain_file.value_or(""),
                                    .targets = choice.targets.value_or(std::vector<std::string>{}),
                                    .export_compile_commands = choice.export_compile_commands.value_or(true)};
    if (type == "cpp-cmake-vcpkg" && !choice.toolchain_file)
        options.toolchain_file = builds::worker_vcpkg_toolchain;

    std::vector<std::string> before;
    if (type == "cpp-cmake-conan") {
        auto conan = directory + "/conan";
        std::vector<std::string> install{"conan",     "install",
                                         ".",         "--output-folder",
                                         path(conan), "--build=missing",
                                         "-s",        "build_type=Debug",
                                         "-c",        "tools.cmake.cmaketoolchain:generator=Ninja"};
        if (choice.conan_generators)
            for (const auto& generator : *choice.conan_generators)
                install.insert(install.end(), {"-g", generator});
        step(build, "dependencies", {.argv = std::move(install), .working_dir = source, .source_dirs = {source}, .build_dirs = {conan}});
        if (!choice.toolchain_file)
            options.toolchain_file = conan + (choice.conan_cmake_layout.value_or(false) ? "/build/Debug/generators/" : "/") + "conan_toolchain.cmake";
        before.push_back("dependencies");
    }
    if (choice.native_artifact)
        options.outputs["native"] = {"native-artifact", *choice.native_artifact};
    build.builders["main"] = builds::with<"cmake">{.options = std::move(options)};
    build.tasks["configure"] = {.builder = "main", .operation = "configure", .after = std::move(before)};
    build.tasks["build"] = {.builder = "main", .operation = "build", .after = {"configure"}};
    build.operations["build"] = {.tasks = {"build"}};
    if (!choice.test_command) {
        build.tasks["test"] = {.builder = "main", .operation = "test", .after = {"build"}};
        build.operations["test"] = {.tasks = {"test"}};
    }
    if (choice.export_compile_commands.value_or(true))
        build.outputs["database"] = {"configure", "compilation_database"};
    clice(recipe.analysis, name, type == "kotlin-gradle-jni" ? name + "-cpp" : name, "configure", choice);
}

void meson(expanded& recipe, const std::string& name, const preset& choice, const std::string& source, const std::string& directory) {
    auto& build = recipe.build;
    step(build, "configure",
         {.argv = {"meson", "setup", "--reconfigure", "--backend=ninja", path(directory), path(source)},
          .outputs = {{"compilation_database", {"compilation_database", directory + "/compile_commands.json"}}},
          .source_dirs = {source},
          .build_dirs = {directory}},
         {}, {"ninja"});
    auto compile = std::vector<std::string>{"meson", "compile", "-C", path(directory), "-j", "${jobs}"};
    if (choice.targets)
        compile.insert(compile.end(), choice.targets->begin(), choice.targets->end());
    step(build, "build", {.argv = std::move(compile), .build_dirs = {directory}, .append_targets = true}, {"configure"});
    build.operations["build"] = {.tasks = {"build"}};
    if (!choice.test_command) {
        step(build, "test", {.argv = {"meson", "test", "-C", path(directory), "--print-errorlogs"}, .build_dirs = {directory}}, {"build"});
        build.operations["test"] = {.tasks = {"test"}};
    }
    build.outputs["database"] = {"configure", "compilation_database"};
    clice(recipe.analysis, name, name, "configure", choice);
}

void gradle(expanded& recipe, const std::string& name, const preset& choice, const std::string& source, const std::string& directory, bool jni) {
    auto& build = recipe.build;
    builds::config<"gradle"> options{.source_dir = source, .model_dir = directory + "/gradle"};
    if (choice.targets)
        options.compile_tasks = *choice.targets;
    build.builders["gradle"] = builds::with<"gradle">{.options = std::move(options)};
    const std::map<std::string, builds::reference, std::less<>> dependencies{{"dependencies", {"gradle-prepare", "dependencies"}}};
    build.tasks["gradle-prepare"] = {.builder = "gradle", .operation = "prepare"};
    build.tasks["gradle-model"] = {.builder = "gradle", .operation = "model", .inputs = dependencies};
    build.tasks["gradle-compile"] = {.builder = "gradle", .operation = "compile", .inputs = dependencies};
    build.outputs["model"] = {"gradle-model", "model"};
    const auto jvm = jni ? name + "-jvm" : name;
    stage<"kotlin">(recipe.analysis, name, jvm, {{"project_model", {language::build_input{name, "gradle-model", "model"}}}});
    if (!jni)
        build.operations["build"] = {.tasks = {"gradle-compile"}};
    else
        build.operations["build"] = {.tasks = {"gradle-compile", "build"}, .receiver = "gradle-compile"};
    if (!choice.test_command) {
        build.tasks["gradle-test"] = {.builder = "gradle", .operation = "test", .after = {"gradle-compile"}};
        if (jni)
            build.tasks.at("gradle-test").after.push_back("build");
        build.operations["test"] = {.tasks = {"gradle-test"}};
    } else {
        test(build, choice, source, "gradle-compile");
        if (jni)
            build.tasks.at("test").after.push_back("build");
    }
    if (jni) {
        const auto cpp = name + "-cpp";
        std::vector<language::input> native{facts(cpp)};
        if (choice.native_artifact) {
            const auto artifact = name + "-native";
            stage<"native-artifact">(recipe.analysis, name, artifact,
                                     {{"artifact", {language::build_input{name, "build", "native"}}}, {"source_facts", {facts(cpp)}}}, {.module = name});
            native.push_back(facts(artifact));
        }
        stage<"jni">(recipe.analysis, name, name, {{"managed", {facts(jvm)}}, {"native", std::move(native)}});
    }
}

void dotnet(expanded& recipe, const std::string& name, const preset& choice, const std::string& source, const std::string& directory) {
    auto& build = recipe.build;
    auto projects = choice.projects.value_or(std::vector<std::string>{});
    builds::config<"msbuild"> options{
        .source_dir = source, .model_dir = directory + "/msbuild", .projects = projects, .properties = {{"Configuration", "Debug"}}};
    build.builders["dotnet"] = builds::with<"msbuild">{.options = std::move(options)};
    const std::map<std::string, builds::reference, std::less<>> assets{{"assets", {"restore", "assets"}}};
    build.tasks["restore"] = {.builder = "dotnet", .operation = "restore"};
    build.tasks["model"] = {.builder = "dotnet", .operation = "model", .inputs = assets};
    build.tasks["compile"] = {.builder = "dotnet", .operation = "compile", .inputs = assets};
    build.operations["build"] = {.tasks = {"compile"}};
    build.outputs["model"] = {"model", "model"};
    test(build, choice, source, "compile");
    const bool fs = std::ranges::any_of(projects, [](const auto& project) { return project.ends_with(".fsproj"); });
    const bool cs = std::ranges::any_of(projects, [](const auto& project) { return project.ends_with(".csproj"); });
    const std::map<std::string, std::vector<language::input>, std::less<>> input{{"project_model", {language::build_input{name, "model", "model"}}}};
    if (fs)
        stage<"fsharp">(recipe.analysis, name, cs ? name + "-fsharp" : name, input);
    if (cs)
        stage<"csharp">(recipe.analysis, name, fs ? name + "-csharp" : name, input);
}

void uv(expanded& recipe, const preset& choice, const std::string& source, const std::string& directory) {
    auto& build = recipe.build;
    build.builders["uv"] = builds::with<"uv">{.options = {.project_dir = source,
                                                          .env_dir = directory + "/venv",
                                                          .build_dir = directory + "/dist",
                                                          .run_command = choice.test_command.value_or(std::vector<std::string>{}),
                                                          .locked = false}};
    build.tasks["sync"] = {.builder = "uv", .operation = "sync"};
    build.operations["build"] = {.tasks = {"sync"}};
    build.outputs["environment"] = {"sync", "python_environment"};
    if (choice.test_command) {
        build.tasks["test"] = {.builder = "uv", .operation = "run", .after = {"sync"}};
        build.operations["test"] = {.tasks = {"test"}};
    }
}

void python_native(expanded& recipe, const std::string& name, const preset& choice, const std::string& source, const std::string& directory, bool meson) {
    if (!choice.python_module || choice.python_module->empty())
        throw std::invalid_argument("python_module must name the importable native extension");
    if (choice.export_compile_commands == false)
        throw std::invalid_argument("export_compile_commands must be enabled for the clice stage");
    auto& build = recipe.build;
    const auto environment = directory + "/venv";
    const auto backend = directory + "/native";
    const auto report = directory + "/runtime.json";
    const auto library = directory + "/extension.bin";
    const builds::environment uv_env{{"UV_PROJECT_ENVIRONMENT", path(environment)}};
    auto argv = std::vector<std::string>{"uv", "sync", "--no-editable"};
    if (choice.python_distribution)
        argv.insert(argv.end(), {"--reinstall-package", *choice.python_distribution});
    else
        argv.push_back("--reinstall");
    auto option = [&](std::string value) {
        if (choice.python_distribution)
            argv.push_back("--config-settings-package=" + *choice.python_distribution + ":" + value);
        else
            argv.push_back("--config-setting=" + value);
    };
    option("build-dir=" + path(backend));
    auto build_env = uv_env;
    if (meson) {
        option("setup-args=-Dbuildtype=debug");
        option("setup-args=-Dstrip=false");
        if (choice.extra_cmake_args || choice.toolchain_file || choice.cmake_preset)
            throw std::invalid_argument("CMake options apply only to the CMake-based Python recipe");
    } else {
        builds::config<"cmake"> cmake{.source_dir = source,
                                      .build_dir = backend,
                                      .toolchain_file = choice.toolchain_file.value_or(""),
                                      .configure_options = choice.extra_cmake_args.value_or(std::vector<std::string>{}),
                                      .export_compile_commands = true};
        builds::adapter<"cmake">::validate(cmake);
        option("cmake.define.CMAKE_EXPORT_COMPILE_COMMANDS=ON");
        option("cmake.build-type=Debug");
        option("install.strip=false");
        if (!cmake.toolchain_file.empty())
            option("cmake.define.CMAKE_TOOLCHAIN_FILE=" + (builds::absolute_path(cmake.toolchain_file) ? cmake.toolchain_file : path(cmake.toolchain_file)));
        if (choice.cmake_preset) {
            option("cmake.args=--preset");
            option("cmake.args=" + *choice.cmake_preset);
        }
        for (const auto& arg : cmake.configure_options)
            option("cmake.args=" + arg);
        if (choice.targets)
            for (const auto& target : *choice.targets)
                option("build.targets=" + target);
        build_env["CMAKE_GENERATOR"] = "Ninja";
    }
    step(build, "build",
         {.argv = std::move(argv),
          .working_dir = source,
          .env = std::move(build_env),
          .outputs = {{"compilation_database", {"compilation_database", backend + "/compile_commands.json"}},
                      {"python_environment", {"python_environment", environment, "directory"}}},
          .source_dirs = {source},
          .build_dirs = {directory}});
    build.operations["build"] = {.tasks = {"build"}};
    build.outputs["database"] = {"build", "compilation_database"};
    build.outputs["environment"] = {"build", "python_environment"};

    if (choice.test_command) {
        auto argv = std::vector<std::string>{"uv", "run", "--no-sync"};
        argv.insert(argv.end(), choice.test_command->begin(), choice.test_command->end());
        step(build, "test", {.argv = std::move(argv), .working_dir = source, .env = uv_env}, {"build"});
        build.operations["test"] = {.tasks = {"test"}};
    }

    auto observe = std::vector<std::string>{"uv",
                                            "run",
                                            "--no-sync",
                                            "python",
                                            "-I",
                                            "${tool:python-runtime}",
                                            *choice.python_module,
                                            "--native-host",
                                            "${tool:fughetta-llvm}",
                                            "--output",
                                            path(report),
                                            "--native-artifact",
                                            path(library)};
    if (choice.python_trace_imports)
        for (const auto& module : *choice.python_trace_imports)
            observe.insert(observe.end(), {"--trace-import", module});
    step(build, "runtime",
         {.argv = std::move(observe),
          .working_dir = source,
          .env = uv_env,
          .outputs = {{"report", {"python-runtime", report}}, {"extension", {"native-artifact", library}}},
          .build_dirs = {directory}},
         {"build"}, {"python-runtime", "fughetta-llvm"});

    const auto cpp = name + "-cpp", python = name + "-python", runtime = name + "-runtime", native = name + "-native";
    clice(recipe.analysis, name, cpp, "build", choice);
    stage<"ty">(recipe.analysis, name, python, {{"python_environment", {language::build_input{name, "build", "python_environment"}}}}, {.python = environment});
    std::map<std::string, std::vector<language::input>, std::less<>> runtime_inputs{{"artifact", {language::build_input{name, "runtime", "report"}}}};
    if (choice.python_declarations)
        runtime_inputs["source_facts"] = {facts(python)};
    stage<"python-runtime">(recipe.analysis, name, runtime, std::move(runtime_inputs), {.declarations = choice.python_declarations});
    stage<"native-artifact">(recipe.analysis, name, native,
                             {{"artifact", {language::build_input{name, "runtime", "extension"}}}, {"source_facts", {facts(cpp)}}}, {.module = name});
    stage<"pybind">(recipe.analysis, name, name, {{"managed", {facts(runtime)}}, {"native", {facts(native)}}},
                    {.extension_modules = {{*choice.python_module, name}}});
}
} // namespace

auto overlay(json::value base, const json::value& patch) -> json::value {
    auto* object = std::get_if<json::object>(&base.data);
    const auto* fields = std::get_if<json::object>(&patch.data);
    if (!object || !fields)
        return patch;
    for (const auto& [key, value] : *fields)
        (*object)[key] = overlay(std::move((*object)[key]), value);
    return base;
}

auto expand(const std::string& name, const preset& choice) -> expanded {
    if (!choice.recipe)
        throw std::invalid_argument("recipe is required");
    auto type = *choice.recipe;
    auto source = choice.source_dir.value_or(".");
    auto directory = choice.build_dir.value_or("build/fughetta/" + name);
    builds::relative(source, true);
    builds::relative(directory);
    if (choice.test_command && choice.test_command->empty())
        throw std::invalid_argument("test_command must name an executable");

    expanded result;
    const bool cmake_based = type.is<"cpp-cmake">() || type.is<"cpp-cmake-vcpkg">() || type.is<"cpp-cmake-conan">() || type.is<"kotlin-gradle-jni">();
    if (cmake_based)
        cmake(result, name, choice, type, choice.native_source_dir.value_or(source), directory);
    if (type.is<"cpp-meson">())
        meson(result, name, choice, source, directory);
    if (type.is<"kotlin-gradle">() || type.is<"kotlin-gradle-jni">())
        gradle(result, name, choice, source, directory, type.is<"kotlin-gradle-jni">());
    else if (type.is<"dotnet-msbuild">())
        dotnet(result, name, choice, source, directory);
    else if (type.is<"python-uv">())
        uv(result, choice, source, directory);
    else if (type.is<"python-cpp-pybind">() || type.is<"python-meson-native">())
        python_native(result, name, choice, source, directory, type.is<"python-meson-native">());
    else if (type.is<"custom-command">()) {
        if (!choice.command || choice.command->empty())
            throw std::invalid_argument("command must name an executable");
        step(result.build, "build", {.argv = *choice.command, .working_dir = source, .source_dirs = {source}, .append_targets = true, .append_args = true});
        if (choice.targets)
            result.build.tasks.at("build").parameters.targets = *choice.targets;
        result.build.operations["build"] = {.tasks = {"build"}};
        test(result.build, choice, source, "build");
    } else if (cmake_based || type.is<"cpp-meson">()) {
        test(result.build, choice, source, "build");
    }
    if (choice.env)
        result.build.env = *choice.env;
    if (choice.overrides) {
        if (choice.overrides->build)
            result.build = decode<builds::configuration>(overlay(json::to_value(result.build), *choice.overrides->build), "overrides.build");
        if (choice.overrides->analysis)
            result.analysis = decode<language::configuration>(overlay(json::to_value(result.analysis), *choice.overrides->analysis), "overrides.analysis");
    }
    if (cmake_based) {
        const auto& task = result.build.tasks.at("configure");
        auto& builder = result.build.builders.at(task.builder);
        if (auto* selected = std::get_if<builds::with<"cmake">>(&builder.variant())) {
            auto& options = selected->options;
            if (!options.export_compile_commands && !choice.compilation_database)
                throw std::invalid_argument("export_compile_commands must be enabled for the clice stage");
            if (!options.export_compile_commands)
                result.build.outputs.erase("database");
            if (choice.extra_cmake_args)
                options.configure_options.insert(options.configure_options.end(), choice.extra_cmake_args->begin(), choice.extra_cmake_args->end());
        }
    }
    return result;
}
} // namespace recipes
