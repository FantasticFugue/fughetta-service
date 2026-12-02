export module build;
import std;
import meta;
import json;
import content;
export import provider;
export import report;
export import cmake;
export import bazel;
export import cargo;
export import commands;
export import vcpkg;
export import typescript;
export import bun;
export import uv;
export import ty;
export import ruff;
export import gradle;
export import msbuild;
export import projectmodel;

export namespace builds {
struct timings {
    std::optional<double> client_sync_seconds{}, sync_seconds{}, queue_seconds{}, dependency_seconds{}, worker_seconds{}, preparation_seconds{},
        execution_seconds{};
};

// One builder of a configuration: a build system by name and that system's options.
template <meta::fixed_string Name> struct with {
    using implementation = builds::adapter<Name>;
    static constexpr std::string_view name = Name.view();
    literal<Name> adapter{};
    config<Name> options;
    json::named<"requires", requirements> needs{};
    environment env{};
};

// The build systems and artifact formats this program knows; a configuration names one of them or is refused when parsed.
template <meta::fixed_string... Names> struct catalog {
    static_assert((system<adapter<Names>> && ...));
    static_assert(meta::distinct(std::array{std::string_view{Names}...}));
    using builder = json::tagged<"adapter", with<Names>...>;
};
template <meta::fixed_string... Names> struct formats {
    static_assert((layout<format<Names>> && ...));
    // Calls `f` with the format named `name`; false when no format has that name.
    template <class F> static auto find(std::string_view name, F&& f) -> bool { return ((name == Names.view() && (f(format<Names>{}), true)) || ...); }
};
// The report protocols; a step's report names one of them.
template <meta::fixed_string... Names> struct protocols {
    static_assert((parses<protocol<Names>> && ...));
    static auto known(std::string_view name) -> bool { return ((name == Names.view()) || ...); }
    static auto read(std::string_view name, std::string_view text) -> reading {
        reading out;
        (void)((name == Names.view() && (out = protocol<Names>::read(text), true)) || ...);
        return out;
    }
    static constexpr std::array names{Names.view()...};
};
using adapters = catalog<"cmake", "bazel", "command", "vcpkg", "tsc", "bun", "uv", "ty", "ruff", "gradle", "msbuild", "cargo">;
using artifacts = formats<"compilation_database", "project_model">;
using report_protocols = protocols<"junit", "bep", "libtest", "codequality", "sarif", "lcov", "ctest", "cmake_codemodel">;
using builder = adapters::builder;

struct task {
    std::string builder;
    std::string operation;
    std::vector<std::string> after{};
    std::map<std::string, reference, std::less<>> inputs{};
    builds::parameters parameters{};
    // Reports the task's steps write besides the ones their adapter declares: a command or `uv run` that starts pytest with
    // --junit-xml=${reports}/pytest.xml names {"protocol": "junit", "file": "pytest.xml"}.
    std::vector<report> reports{};
    std::optional<std::string> generated_manifest{};
};
struct operation {
    std::vector<std::string> tasks;
    std::optional<std::string> receiver{};
    // Named files or directories, relative to the working tree, delivered after this operation.
    std::map<std::string, std::string, std::less<>> exports{};
};
// A run configuration: a target run with its own parameters, environment and limits, after the targets in `before`, its
// receiving task's steps started in `working_dir` of the tree.
struct run {
    std::string target;
    builds::parameters parameters{};
    environment env{};
    builds::limits limits{};
    std::vector<std::string> before{};
    std::optional<std::string> working_dir{};
};
struct configuration {
    std::map<std::string, builder, std::less<>> builders{};
    std::map<std::string, task, std::less<>> tasks{};
    std::map<std::string, operation, std::less<>> operations{};
    std::map<std::string, reference, std::less<>> outputs{};
    std::map<std::string, run, std::less<>> runs{};
    json::named<"requires", requirements> needs{};
    environment env{};
    bool enabled = true;
    builds::limits limits{};
    // Only build directories whose contents can be moved to a different checkout.
    std::vector<std::string> relocatable_build_dirs{};
};
// Two definitions of one configuration share a name; builders, tasks, operations and run configurations have one
// name space.
struct name_conflict : std::invalid_argument {
    using std::invalid_argument::invalid_argument;
};
// Refuses a name that two of `groups` share; `Kinds` name the groups in the refusal.
template <meta::fixed_string... Kinds, class... Groups>
    requires(sizeof...(Kinds) == sizeof...(Groups))
void distinct_names(const Groups&... groups) {
    std::map<std::string_view, std::string_view, std::less<>> seen;
    auto add = [&](std::string_view kind, const auto& group) {
        for (const auto& [name, _] : group)
            if (const auto [taken, fresh] = seen.try_emplace(name, kind); !fresh)
                throw name_conflict(std::format("{} {} has the name of a {}; one configuration names each definition once", kind, name, taken->second));
    };
    (add(Kinds.view(), groups), ...);
}
// The nodes a request evaluates: an operation's tasks, one task, the task producing one output, or a run configuration's
// target after its `before` targets, each with its prerequisites.
struct operation_target {
    std::string name;
};
struct task_target {
    std::string name;
};
struct run_target {
    std::string name;
};
using target = std::variant<operation_target, task_target, reference, run_target>;
// A request names its target as an operation, a task, a configuration output, a run configuration or `task.output`.
struct request {
    std::string target;
    builds::parameters parameters{};
};

auto adapter_of(const builder& b) -> std::string_view;
// The option schema of every build system, by name.
auto schemas() -> const std::map<std::string, json::value, std::less<>>&;
// The operations a builder offers, each with the parameters, inputs and outputs it declares; refuses invalid options.
auto operations_of(const builder& b) -> std::map<std::string, operation_spec, std::less<>>;
void validate(const configuration& c);
// What `name` selects in `c`, if anything.
auto find(const configuration& c, std::string_view name) -> std::optional<target>;
// What `name` selects in `c`; an unknown name is refused with the names `c` offers.
auto resolve(const configuration& c, std::string_view name) -> target;
// Expands the target's tasks and only their prerequisites.
auto prepare(const configuration& c, const request& request) -> plan;
// Expands the selected producers and their prerequisites, preserving consumer input order.
auto prepare_inputs(const configuration& c, const std::vector<input>& inputs) -> plan;
// Binds a step to a tree on this machine, its mapped tools, the parallel jobs it may use and the directory of its reports.
auto locate(step value, const std::filesystem::path& tree, const toolset& tools, std::uint32_t jobs, const std::filesystem::path& reports = {},
            const std::filesystem::path& dependency_cache = {}, const std::filesystem::path& dependency_upstream = {}, const toolset& sdks = {},
            toolset* used_tools = nullptr) -> step;
// What the reports a bound step left in `reports` say, with paths made relative to `tree`; a missing report adds nothing,
// and one that cannot be read says so as a diagnostic.
auto collect(const step& bound, const std::filesystem::path& reports, const std::filesystem::path& tree) -> reading;
auto inspect(const context& artifact, const std::filesystem::path& tree) -> artifact_result;
// The run configurations what `task` of `c` found can start: a test suite runs the test task of the same builder filtered to
// it, an executable the run task of the same builder; a name the configuration already defines, or one that is not a valid
// name, is left out, and a test suite keeps a name an executable shares.
auto runs_of(const configuration& c, std::string_view task, const std::vector<runnable>& found) -> std::map<std::string, run, std::less<>>;
// Adds the discovered run configurations whose names `c` leaves free.
void adopt(configuration& c, const std::map<std::string, run, std::less<>>& discovered);
} // namespace builds
