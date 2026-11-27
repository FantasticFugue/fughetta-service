export module tools:surface;
import utility;
import std;
import json;
import coroutine;
import meta;
import mcp;
import world;

export import :common;

// The tool surface every agent sees: twenty tools with flat, strict arguments. A tool that the service does not answer yet refuses
// with not_implemented and names the tool that answers in the meantime; each one is connected, and its interim tool removed, by the
// stage that replaces it.
export namespace tools::surface {
inline constexpr mcp::tool_annotations execution_annotations{
    .readOnlyHint = false, .destructiveHint = true, .idempotentHint = false, .openWorldHint = true, .title = "Run project code"};

// Who may call a tool. A child agent's handle names its parent; the plugin hides main-agent tools from children, and the service
// refuses them too.
enum class callers : std::uint8_t { any, main_agent };

template <meta::fixed_string Name, meta::fixed_string Description, class Input, meta::fixed_string Interim, const mcp::tool_annotations* Annotations,
          callers Callers = callers::any>
struct pending : tool<Name, Description, Annotations> {
    using input = Input;
    struct output {};
    static constexpr bool main_agent_only = Callers == callers::main_agent;
    static auto run(services&, mcp::call_context, input, mcp::notifier&, const worlds::actor&) -> coroutine::task<output> {
        throw tool_error("not_implemented", std::format("{} is not connected yet. {}", Name.view(), Interim.view()));
        co_return {};
    }
};

using source_path = json::described<"Source location: dir/, src/*.cppm, a.cpp, a.cpp:120-180 or a.cpp#parse", std::string>;
using optional_path = json::described<"Source location: dir/, src/*.cppm, a.cpp, a.cpp:120-180 or a.cpp#parse", std::optional<std::string>>;
using contributions = json::described<"Contributions: @12, @8..@12, a direction name or a handle name", std::string>;
using optional_contributions = json::described<"Contributions: @12, @8..@12, a direction name or a handle name", std::optional<std::string>>;
using direction = json::described<"Direction name; omit for the main line", std::optional<std::string>>;
using configuration_name = json::described<"Build configuration; omit for the default", std::optional<std::string>>;
using job_name = json::described<"Job name returned by run", std::string>;
using optional_job = json::described<"Job name returned by run", std::optional<std::string>>;

struct read_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    source_path path{};
};
struct grep_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    json::described<"Regular expression", std::string> pattern{};
    json::described<"Directory, file or glob to search; omit for the whole project", std::optional<std::string>> path{};
};
struct edit_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    source_path path{};
    json::described<"Text to replace; it must occur exactly once in the range path selects unless replace_all is set", std::string> old_string{};
    json::described<"Replacement text", std::string> new_string{};
    json::described<"Replace every occurrence", std::optional<bool>> replace_all{};
};
struct write_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    source_path path{};
    json::described<"Complete file content", std::string> content{};
};
struct move_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    source_path path{};
    json::described<"Destination path", std::string> to{};
};
struct remove_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    source_path path{};
};

struct run_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    json::described<"Operation, task, task.output or run configuration", std::string> target{};
    configuration_name configuration{};
    json::described<"Build targets, if the task accepts them", std::optional<std::vector<std::string>>> targets{};
    json::described<"Test filter, if the task accepts one", std::optional<std::string>> filter{};
    json::described<"Test labels, if the task accepts them", std::optional<std::string>> labels{};
    json::described<"Arguments passed to the task", std::optional<std::vector<std::string>>> args{};
    json::described<"Environment variables for the task", std::optional<std::map<std::string, std::string, std::less<>>>> env{};
};
struct wait_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    optional_job job{};
    json::described<"Locked scope to wait for, instead of a job", std::optional<std::string>> path{};
};
struct query_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    optional_job job{};
    json::described<"Scope whose lock to read", std::optional<std::string>> path{};
    json::described<"Output of the job to fetch", std::optional<std::string>> output{};
};
struct cancel_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    job_name job{};
};
struct configurations_input {
    injected<supplied::project> project{};
    json::described<"Build configuration to describe; omit to list every configuration", std::optional<std::string>> configuration{};
    json::described<"Operation, task, builder or run configuration to describe", std::optional<std::string>> target{};
};

struct symbol_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    source_path path{};
};
struct usages_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    source_path path{};
    json::described<"Dependency kind; omit for every kind", std::optional<json::literal<"references", "calls", "overrides", "binds", "emits">>> kind{};
    json::described<"callers (the default) or callees", std::optional<json::literal<"callers", "callees">>> direction{};
    json::described<"Hops to follow; defaults to 1", std::optional<std::uint32_t>> depth{};
};
struct impact_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    json::described<"Changed location; omit for every write of this handle", std::optional<std::string>> path{};
};

struct diff_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    contributions select{};
    optional_path path{};
};
struct activation_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    contributions select{};
    direction in{};
};
struct history_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    optional_contributions select{};
    json::described<"Only contributions that touch this location", std::optional<std::string>> path{};
};
struct fork_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    json::described<"Name of the new direction", std::string> in{};
    json::described<"Contributions the direction starts with, such as another direction; omit to start empty", std::optional<std::string>> select{};
};
struct configure_input {
    injected<supplied::project> project{};
    injected<supplied::handle> handle{};
    injected<supplied::operation> operation_id{};
    json::described<"Build configuration; created when it does not exist", std::string> configuration{};
    json::described<"Task, operation, builder or run configuration to define", std::string> target{};
    json::described<"Definition; omit to delete the target", std::optional<json::value>> value{};
};

using read = pending<"read",
                     "Read a file as numbered lines, list a directory, read lines a.cpp:120-180 or the definition a.cpp#name. "
                     "Long files are cut at the response budget with the path of the next part.",
                     read_input, "Use source_read meanwhile.", &read_only_annotations>;
using grep = pending<"grep",
                     "Search file contents with a regular expression and return path:line:text. "
                     "Over the response budget it returns match counts per file; narrow path to see the lines.",
                     grep_input, "Use source_search meanwhile.", &read_only_annotations>;
using edit = pending<"edit",
                     "Replace old_string with new_string in one file. a.cpp:120-180 or a.cpp#name limits the match to that range. "
                     "Returns the changed lines, the reach of the change and the file's syntax errors.",
                     edit_input, "Use source_edit meanwhile.", &write_annotations>;
using write = pending<"write", "Write a whole file, creating it when absent. The service stores the smallest difference. Returns what edit returns.",
                      write_input, "Use source_edit meanwhile.", &write_annotations>;
using move = pending<"move", "Rename a file or directory. Files keep their identity across the rename.", move_input, "Use source_edit with a move change meanwhile.", &write_annotations>;
using remove = pending<"remove", "Remove a file or directory. undo restores it.", remove_input, "Use source_edit with a remove change meanwhile.", &write_annotations>;

using run = pending<"run",
                    "Run an operation, task, task output or run configuration on the current source. Returns the conclusion, "
                    "diagnostics, failed tests, the log tail and outputs when it finishes within a short budget; otherwise the "
                    "job name to pass to wait_for.",
                    run_input, "Use execute meanwhile.", &execution_annotations>;
using wait_for = pending<"wait_for",
                         "Wait until a job finishes or a locked scope is released. Returns the finished job's result, or the "
                         "scope's current content. Returns waiting when the service timeout passes first.",
                         wait_input, "Use execute with job meanwhile.", &read_only_annotations>;
using query = pending<"query",
                      "Read without waiting: a job's state, result and outputs; one output's content; the lock on a scope; "
                      "or, with no arguments, this handle's jobs and locks.",
                      query_input, "Use execute with job, or artifact, meanwhile.", &read_only_annotations>;
using cancel = pending<"cancel", "Cancel a job.", cancel_input, "Use execute with cancel meanwhile.", &write_annotations>;
using configurations =
    pending<"configurations",
            "List build configurations and their operations and run configurations; with configuration, its operations, tasks "
            "and outputs; with target, its definition, inputs, outputs, requirements and the fields its builder accepts.",
            configurations_input, "Use project_info meanwhile.", &read_only_annotations>;

using symbol = pending<"symbol",
                       "What a symbol is and how to use it: resolved signature, type behind aliases, how to build its parameters "
                       "and use its result, producers and consumers, inferred local types and its definition.",
                       symbol_input, "Use symbol_inspect meanwhile.", &read_only_annotations>;
using usages = pending<"usages",
                       "Who depends on a symbol: path:line grouped by kind, with the role and the enclosing symbol. "
                       "direction callees follows what it uses instead.",
                       usages_input, "Use symbol_relations meanwhile.", &read_only_annotations>;
using impact = pending<"impact",
                       "What a change breaks: invalidated units, affected call sites, and the targets and test filters to rerun. "
                       "Omit path for every write of this handle.",
                       impact_input, "Use symbol_check with action impact meanwhile.", &read_only_annotations>;

using diff = pending<"diff", "Unified diff of the selected contributions.", diff_input, "Use source_diff meanwhile.", &read_only_annotations>;
using redo = pending<"redo",
                     "Activate contributions on the main line or on direction in. Adopting a direction is redo with its name.",
                     activation_input, "Use contributions with action redo meanwhile.", &write_annotations>;
using undo = pending<"undo", "Deactivate contributions on the main line or on direction in.", activation_input, "Use contributions with action reverse meanwhile.",
                     &write_annotations>;

using history = pending<"history",
                        "Contributions with revision, intent, handle, direction, whether active and exported, the prompt behind them, "
                        "their dependencies and run results. path keeps those touching that location.",
                        history_input, "Use contributions meanwhile.", &read_only_annotations, callers::main_agent>;
using fork = pending<"fork",
                     "Open a direction: a set of contributions kept off the main line. Returns how to name it in a sub-agent's prompt.",
                     fork_input, "Directions are not available yet.", &write_annotations, callers::main_agent>;
using configure = pending<"configure",
                          "Define a task, operation, builder or run configuration in a build configuration, creating the configuration "
                          "when needed. Omit value to delete the target.",
                          configure_input, "Use project_configure on the configuration endpoint meanwhile.", &write_annotations, callers::main_agent>;
} // namespace tools::surface
