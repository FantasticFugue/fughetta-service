#include <re2/re2.h>
import launch;

// Enumerations live in a named namespace: JSON reflection spells an enumerator
// from its qualified name, which an anonymous namespace would hide.
namespace tasks {
enum class tool : std::uint8_t {
    read,
    grep,
    edit,
    write,
    move,
    remove,
    run,
    wait_for,
    query,
    cancel,
    configurations,
    symbol,
    usages,
    impact,
    diff,
    undo,
    redo,
    history,
    fork,
    configure
};
enum class side : std::uint8_t { fughetta, control };
} // namespace tasks

namespace {
using json::array;
using json::object;
using json::value;
using tasks::side;
using tasks::tool;
using namespace std::chrono_literals;

auto field(const value& item, std::string_view name) -> value {
    auto fields = item.to_object();
    test::require(bool(fields), "expected JSON object");
    auto found = fields->get(name);
    test::require(bool(found), "missing field " + std::string{name});
    return *found;
}
auto property(const value& item, std::string_view name) -> std::optional<value> {
    if (auto fields = item.to_object())
        if (auto found = fields->get(name))
            return *found;
    return {};
}
auto string(const value& item) -> std::string {
    auto text = item.to_string();
    test::require(bool(text), "expected JSON string");
    return *text;
}

auto pointer(const value& body, std::string_view path) -> value {
    auto found = body;
    while (!path.empty()) {
        test::require(path.starts_with('/'), "invalid JSON Pointer");
        path.remove_prefix(1);
        auto slash = path.find('/');
        std::string token;
        for (auto segment = path.substr(0, slash); !segment.empty(); segment.remove_prefix(1)) {
            if (segment.starts_with("~0") || segment.starts_with("~1")) {
                token += segment[1] == '0' ? '~' : '/';
                segment.remove_prefix(1);
            } else {
                token += segment.front();
            }
        }
        if (auto items = found.to_array()) {
            auto index = std::stoull(token);
            found = items->at(index);
        } else {
            found = field(found, token);
        }
        if (slash == path.npos)
            break;
        path.remove_prefix(slash);
    }
    return found;
}

void equal(const value& wanted, const value& actual, const std::string& path) {
    auto expected_fields = wanted.to_object();
    auto actual_fields = actual.to_object();
    if (expected_fields && actual_fields && expected_fields->size() == actual_fields->size()) {
        for (const auto& [key, item] : *expected_fields) {
            auto selected = actual_fields->get(key);
            auto escaped = key;
            for (std::size_t i = 0; i < escaped.size(); ++i)
                if (escaped[i] == '/' || escaped[i] == '~') {
                    escaped.replace(i, 1, escaped[i] == '/' ? "~1" : "~0");
                    ++i;
                }
            test::require(bool(selected), path + "/" + escaped + ": missing field");
            equal(item, *selected, path + "/" + escaped);
        }
        return;
    }
    auto expected_items = wanted.to_array();
    auto actual_items = actual.to_array();
    if (expected_items && actual_items && expected_items->size() == actual_items->size()) {
        for (std::size_t i = 0; i < expected_items->size(); ++i)
            equal((*expected_items)[i], (*actual_items)[i], path + "/" + std::to_string(i));
        return;
    }
    const auto expected_number = wanted.to_int64();
    const auto actual_number = actual.to_int64();
    if (expected_number && actual_number && *expected_number == *actual_number)
        return;
    test::require(wanted == actual, path + ": expected " + json::write(wanted) + ", got " + json::write(actual));
}

// A task: a fixed project, a prompt and a judge over the JSON answer of a live
// omp run. The judge maps a JSON Pointer into the answer to its expectation.

// observed: the answered value appears in a tool result, so the answer reports
// what a call returned. computed: the answered value appears in the output of a
// shell command the agent ran beside Fughetta, so the agent derived it from
// what it retrieved. counts: the answered number equals the completed calls of
// that tool. concluded: the answered string equals the outcome of the last run
// of the named target, passed or failed.
struct expectation {
    std::optional<value> equals;
    std::optional<std::string> pattern;
    std::optional<double> at_least;
    std::optional<bool> observed;
    std::optional<bool> computed;
    std::optional<tool> counts;
    std::optional<std::string> concluded;
    // An array of at least this many distinct strings, each in a tool result.
    std::optional<std::uint64_t> distinct;
    // One of the strings of the array at this answer pointer.
    std::optional<std::string> among;
    // With observed: the value is in a result of the last completed call of this tool or a later call.
    std::optional<tool> after;
    // Each string of the array is in the assignment of a different subagent.
    std::optional<bool> assigned;
};
// context: what the arm's environment adds to the prompt, such as how the
// project's operations run on a host without Fughetta. required: the tools a
// Fughetta run must call. shell: whether the agent may run shell commands
// beside the arm's Fughetta tools.
struct toolset {
    std::vector<tool> tools;
    std::optional<std::vector<tool>> required;
    std::optional<std::string> context;
    std::optional<bool> shell;
};
struct arms {
    toolset fughetta;
    std::optional<toolset> control;
};
// Another agent's edit made before a live run: it keeps the scope of its write locked and closes its handle release_after seconds after the
// run's first refused edit.
struct holder {
    std::string path, old_string, new_string;
    std::uint32_t release_after;
};
struct task {
    std::string id;
    std::uint8_t phase;
    std::string prompt;
    value schema;
    std::map<std::string, expectation, std::less<>> judge;
    struct arms arms;
    std::string project;
    std::optional<std::string> config;
    std::optional<struct holder> holder;
};

template <class T> auto read_file(const std::filesystem::path& file) -> T {
    auto parsed = json::read<T, json::strict>(test::slurp(file));
    test::require(bool(parsed), file.string() + ": " + (parsed ? std::string{} : parsed.error().message));
    return std::move(*parsed);
}

template <class E> auto spelled(E item) -> std::string { return string(json::to_value(item)); }

// What a run did, for the expectations that look past the answer: the text of
// every completed tool result and the completed calls per tool.
// results: every string leaf of every tool result. outputs: the output of
// every shell command run beside Fughetta. calls: completed calls by tool.
// used: every tool called, whatever its outcome. conclusions: the latest
// outcome of each target's runs, passed or failed. counted: whether calls and
// conclusions cover every run the agent made.
// since: for each tool, the number of results gathered before its last completed call.
// assignments: the task each subagent was given. jobs: the target of each run
// job. latest: the job of each target's last run.
struct evidence {
    std::vector<std::string> results, outputs, assignments;
    std::map<std::string, std::uint64_t, std::less<>> calls;
    std::map<std::string, std::size_t, std::less<>> since;
    std::set<std::string, std::less<>> used;
    std::map<std::string, std::string, std::less<>> conclusions, jobs, latest;
    bool counted = false;
};

// Whether text holds needle as a whole token, so a size of 1 is not found
// inside 1024 or inside a digest.
auto holds(std::string_view text, std::string_view needle) -> bool {
    if (needle.empty())
        return false;
    const auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; };
    for (auto at = text.find(needle); at != std::string_view::npos; at = text.find(needle, at + 1)) {
        const auto end = at + needle.size();
        if ((at == 0 || !word(text[at - 1]) || !word(needle.front())) && (end == text.size() || !word(text[end]) || !word(needle.back())))
            return true;
    }
    return false;
}
auto held(std::span<const std::string> texts, std::string_view needle) -> bool {
    return std::ranges::any_of(texts, [&](const auto& text) { return holds(text, needle); });
}
// Matches each name to a different assignment that holds it.
auto assign(std::span<const std::string> names, std::span<const std::string> tasks, std::vector<bool>& taken) -> bool {
    if (names.empty())
        return true;
    for (std::size_t i = 0; i < tasks.size(); ++i)
        if (!taken[i] && holds(tasks[i], names.front())) {
            taken[i] = true;
            if (assign(names.subspan(1), tasks, taken))
                return true;
            taken[i] = false;
        }
    return false;
}

// The status of a Fughetta run conclusion in a structured result, passed or failed.
auto conclusion(const value& structured) -> std::optional<std::string> {
    if (auto concluded = property(structured, "conclusion"))
        if (auto status = property(*concluded, "status"))
            if (auto text = status->to_string())
                return *text;
    return {};
}

// Records a run conclusion against its target. A run that outlasts its budget
// returns a job; wait_for and query name only the job, so its target comes from
// the run that started it. A new run replaces the target's conclusion, and only
// its own job concludes the target afterwards.
void record_conclusion(evidence& run, const std::optional<value>& arguments, const value& structured) {
    const auto returned = property(structured, "job");
    const auto text = [](const value& item) { return item.to_string().value_or(json::write(item)); };
    std::string target;
    if (auto named = arguments ? property(*arguments, "target") : std::nullopt) {
        target = text(*named);
        run.conclusions.erase(target);
        run.latest.erase(target);
        if (returned) {
            run.jobs.insert_or_assign(text(*returned), target);
            run.latest.insert_or_assign(target, text(*returned));
        }
    } else if (auto job = arguments ? property(*arguments, "job") : std::nullopt) {
        const auto started = run.jobs.find(text(*job));
        if (started == run.jobs.end())
            return;
        target = started->second;
        if (const auto last = run.latest.find(target); last == run.latest.end() || last->second != text(*job))
            return;
    } else
        return;
    if (auto status = conclusion(structured))
        run.conclusions.insert_or_assign(target, *status);
}

// The structured result a run, wait_for, query or cancel text stands for: a
// model client gets only the text, whose first line is "@N target status...,
// job name", so a live run is judged from it.
auto presented_job(std::string_view text) -> std::optional<value> {
    const auto line = text.substr(0, text.find('\n'));
    const auto named = line.rfind(", job ");
    if (!line.starts_with('@') || named == std::string_view::npos)
        return {};
    auto words = line.substr(0, named) | std::views::split(' ') | std::views::transform([](auto word) { return std::string_view{word}; });
    const std::vector<std::string_view> parts(words.begin(), words.end());
    if (parts.size() < 3)
        return {};
    object job{{"job", std::string{line.substr(named + 6)}}};
    if (const auto status = parts[2]; status != "running")
        job.emplace_back("conclusion", object{{"status", std::string{status}}});
    return value{std::move(job)};
}

// Collects every string leaf of a result, so an answer can be found in the
// text a call returned whatever the result's shape.
void leaves(const value& item, std::vector<std::string>& out) {
    if (auto text = item.to_string())
        out.push_back(*text);
    else if (auto fields = item.to_object())
        for (const auto& [key, part] : *fields)
            leaves(part, out);
    else if (auto items = item.to_array())
        for (const auto& part : *items)
            leaves(part, out);
}

// Returns one message per failed expectation; an empty result passes.
auto judge(const task& spec, const value& answer, const evidence& run) -> std::vector<std::string> {
    std::vector<std::string> failures;
    for (const auto& [path, wanted] : spec.judge) {
        std::optional<value> actual;
        try {
            actual = pointer(answer, path);
        } catch (const std::exception&) {
            failures.push_back(path + ": missing");
            continue;
        }
        if (wanted.equals) {
            try {
                equal(*wanted.equals, *actual, path);
            } catch (const std::exception& error) {
                failures.emplace_back(error.what());
            }
        }
        if (wanted.pattern) {
            const auto text = actual->to_string();
            if (!text || !RE2::FullMatch(*text, *wanted.pattern))
                failures.push_back(path + ": " + json::write(*actual) + " does not match " + *wanted.pattern);
        }
        if (wanted.at_least) {
            const auto number = json::from_value<double>(*actual);
            if (!number || *number < *wanted.at_least)
                failures.push_back(path + ": " + json::write(*actual) + " is below " + std::format("{}", *wanted.at_least));
        }
        if (wanted.observed.value_or(false)) {
            const auto text = actual->to_string().value_or(json::write(*actual));
            std::span<const std::string> results = run.results;
            if (wanted.after && run.counted) {
                const auto since = run.since.find(spelled(*wanted.after));
                results = since == run.since.end() ? results.last(0) : results.subspan(since->second);
            }
            if (!held(results, text))
                failures.push_back(path + ": " + json::write(*actual) + " appears in no tool result" +
                                   (wanted.after && run.counted ? " since the last " + spelled(*wanted.after) + " call" : ""));
        }
        if (wanted.distinct || wanted.assigned) {
            std::vector<std::string> names;
            for (const auto& item : actual->to_array().value_or(array{}))
                if (auto name = item.to_string(); name && !std::ranges::contains(names, *name))
                    names.push_back(*name);
            if (wanted.distinct && names.size() < *wanted.distinct)
                failures.push_back(path + ": " + json::write(*actual) + " holds fewer than " + std::to_string(*wanted.distinct) + " distinct names");
            for (const auto& name : names)
                if (wanted.distinct && !held(run.results, name))
                    failures.push_back(path + ": " + name + " appears in no tool result");
            std::vector<bool> taken(run.assignments.size());
            if (wanted.assigned.value_or(false) && run.counted && !assign(names, run.assignments, taken))
                failures.push_back(path + ": " + json::write(*actual) + " were not each assigned to a different subagent");
        }
        if (wanted.among) {
            std::optional<value> names;
            try {
                names = pointer(answer, *wanted.among);
            } catch (const std::exception&) {
            }
            if (!names || !std::ranges::contains(names->to_array().value_or(array{}), *actual))
                failures.push_back(path + ": " + json::write(*actual) + " is not one of " + *wanted.among);
        }
        if (wanted.counts && run.counted) {
            const auto found = run.calls.find(spelled(*wanted.counts));
            const auto made = found == run.calls.end() ? 0 : found->second;
            if (actual->to_int64() != std::optional<std::int64_t>{static_cast<std::int64_t>(made)})
                failures.push_back(path + ": " + json::write(*actual) + " differs from " + std::to_string(made) + " " + spelled(*wanted.counts) + " calls");
        }
        if (wanted.computed.value_or(false)) {
            const auto text = actual->to_string().value_or(json::write(*actual));
            if (!held(run.outputs, text))
                failures.push_back(path + ": " + json::write(*actual) + " appears in no shell output");
        }
        if (wanted.concluded && run.counted) {
            const auto last = run.conclusions.find(*wanted.concluded);
            if (last == run.conclusions.end())
                failures.push_back(path + ": no run of " + *wanted.concluded + " concluded");
            else if (actual->to_string().value_or("") != last->second)
                failures.push_back(path + ": " + json::write(*actual) + " differs from the last run of " + *wanted.concluded + ", which " + last->second);
        }
    }
    return failures;
}

// A managed workspace seeded with a task's project, for a model client to run
// the task against over HTTP.
class workspace {
    test::scratch root_{"tasks", TASKS_BUILD_ROOT};
    std::uint16_t port_ = test::port();
    std::unique_ptr<test::child> service_;

public:
    workspace(const task& spec, const std::filesystem::path& directory) {
        auto doc = test::document(root_.dir, port_, test::port());
        if (spec.config)
            doc.projects.at("app") = test::decode<config::settings>(test::slurp(directory / *spec.config));
        doc.runtime = {.threads = 8, .jobs = 1, .workers = 1};
        const auto file = root_.dir / "config.json";
        test::spit(file, json::write(doc));
        service_ = std::make_unique<test::child>(test::service_command(SERVICE_EXECUTABLE, root_.dir, {"--workspace-config", file.string()}));
        test::ready(*service_, port_);
        test::eventually(
            [&] {
                test::require(!service_->finished(), service_->output());
                auto health = test::request(port_, http::method::GET, "/healthz");
                return health.status == 200 && property(test::decode<value>(health.body), "lifecycle") == value{"ready"};
            },
            60s);
        const auto root = directory / spec.project;
        for (const auto& entry : std::filesystem::recursive_directory_iterator{root})
            if (entry.is_regular_file()) {
                const auto path = entry.path().lexically_relative(root).generic_string();
                test::tool(port_, "write",
                           json::write(object{{"project", "app"},
                                              {"agent", "fixture"},
                                              {"operation_id", "fixture-seed-" + path},
                                              {"path", path},
                                              {"content", test::slurp(entry.path())}}));
            }
        test::request(port_, http::method::POST, "/api/v1/projects/app/handles/close", R"({"agent":"fixture"})");
    }

    auto port() const -> std::uint16_t { return port_; }

    auto metrics() const -> std::string {
        auto response = test::request(port_, http::method::GET, "/metrics");
        test::require(response.status == 200, response.body);
        return response.body;
    }
    ~workspace() {
        if (service_ && !service_->finished()) {
            try {
                service_->stop();
            } catch (const std::exception& error) {
                std::cerr << error.what() << '\n';
            }
        }
    }
    void stop() {
        const auto status = service_->stop();
        test::require(status == 0, service_->output());
        service_.reset();
    }
};

struct usage {
    std::uint64_t calls, failed_calls, input_tokens, cached_input_tokens, output_tokens;
};
struct run_result {
    usage counts{};
    evidence seen;
    // Calls outside the arm's tools, one message each.
    std::vector<std::string> outside;
    std::optional<value> answer;
};

// The parts of an `omp --mode json` event the judgment reads. Assistant
// messages hold usage and the answer; a finished tool execution holds the
// call's name and result. Fughetta tools are named `mcp__fughetta_<tool>`.
struct omp_content {
    std::string type;
    std::optional<std::string> text;
};
struct omp_usage {
    std::uint64_t input, output, cacheRead, cacheWrite;
};
struct omp_message {
    std::string role;
    std::optional<std::vector<omp_content>> content;
    std::optional<omp_usage> usage;
    std::optional<std::string> model;
};
struct omp_result {
    std::optional<std::vector<omp_content>> content;
};
struct omp_event {
    std::string type;
    std::optional<omp_message> message;
    std::optional<std::string> toolCallId;
    std::optional<std::string> toolName;
    std::optional<value> args;
    std::optional<omp_result> result;
    std::optional<bool> isError;
};

// The first JSON object in an answer, which a model may wrap in prose or a
// code fence; the prose may hold braces of its own.
auto answer_object(std::string_view text) -> std::optional<value> {
    for (auto first = text.find('{'); first != std::string_view::npos; first = text.find('{', first + 1)) {
        std::size_t depth = 0;
        bool quoted = false;
        for (auto at = first; at < text.size(); ++at) {
            const char c = text[at];
            if (quoted) {
                if (c == '\\')
                    ++at;
                else if (c == '"')
                    quoted = false;
            } else if (c == '"') {
                quoted = true;
            } else if (c == '{') {
                ++depth;
            } else if (c == '}' && --depth == 0) {
                if (auto parsed = json::read<value>(text.substr(first, at - first + 1)); parsed && std::holds_alternative<object>(parsed->data))
                    return std::move(*parsed);
                break;
            }
        }
    }
    return std::nullopt;
}

// Reads a live omp run of one arm. The Fughetta arm may call only its
// Fughetta tools, and omp's bash when the arm allows a shell; the control arm
// may call only omp's own tools. Input tokens count every prompt token sent,
// cached or not.
auto omp_run(const std::filesystem::path& file, side which, bool shell, std::string& model) -> run_result {
    constexpr std::string_view prefix = "mcp__fughetta_";
    std::ifstream input{file};
    test::require(bool(input), "cannot open " + file.string());
    run_result result;
    // A call's arguments arrive with its start event; its end event carries only the result.
    std::map<std::string, value> arguments;
    for (std::string line; std::getline(input, line);) {
        if (line.empty())
            continue;
        auto event = json::read<omp_event>(line);
        test::require(bool(event), file.string() + ": " + (event ? std::string{} : event.error().message));
        if (event->type == "message_end" && event->message && event->message->role == "assistant") {
            const auto& message = *event->message;
            if (message.usage) {
                const auto& used = *message.usage;
                result.counts.input_tokens += used.input + used.cacheRead + used.cacheWrite;
                result.counts.cached_input_tokens += used.cacheRead;
                result.counts.output_tokens += used.output;
            }
            if (message.model)
                model = *message.model;
            for (const auto& part : message.content.value_or(std::vector<omp_content>{}))
                if (part.type == "text" && part.text)
                    if (auto answer = answer_object(*part.text))
                        result.answer = std::move(*answer);
            continue;
        }
        if (event->type == "tool_execution_start" && event->toolCallId && event->args)
            arguments.insert_or_assign(*event->toolCallId, *event->args);
        if (event->type != "tool_execution_end" || !event->toolName)
            continue;
        if (const auto started = event->toolCallId ? arguments.find(*event->toolCallId) : arguments.end(); started != arguments.end())
            event->args = started->second;
        const auto& name = *event->toolName;
        const bool completed = !event->isError.value_or(false);
        ++(completed ? result.counts.calls : result.counts.failed_calls);
        const bool fughetta = name.starts_with(prefix);
        const auto tool_name = fughetta ? name.substr(prefix.size()) : name;
        // omp lists every tool the server lists, so a Fughetta run may call any surface tool, and its required tools must still be called.
        // Interim tools outside the surface still fail the run.
        const bool beside = which == side::fughetta && shell && name == "bash";
        const bool allowed =
            which == side::control ? !name.starts_with("mcp__") : beside || (fughetta && bool(json::from_value<tool>(value{std::string{tool_name}})));
        if (!allowed)
            result.outside.push_back(name);
        std::vector<std::string> texts;
        for (const auto& part : event->result ? event->result->content.value_or(std::vector<omp_content>{}) : std::vector<omp_content>{})
            if (part.text)
                texts.push_back(*part.text);
        if (fughetta) {
            result.seen.used.insert(tool_name);
            if (completed) {
                ++result.seen.calls[tool_name];
                result.seen.since.insert_or_assign(tool_name, result.seen.results.size());
            }
            for (const auto& text : texts)
                if (auto structured = presented_job(text))
                    record_conclusion(result.seen, event->args, *structured);
        }
        std::ranges::move(texts, std::back_inserter(beside ? result.seen.outputs : result.seen.results));
    }
    result.seen.counted = which == side::fughetta;
    return result;
}

// Judges a live omp run and prints its row; the run itself is not kept.
void judge_live(const std::filesystem::path& directory, const std::filesystem::path& events, side which) {
    const auto spec = read_file<task>(directory / "task.json");
    test::require(which == side::fughetta || bool(spec.arms.control), spec.id + " has no control arm");
    const auto& arm = which == side::fughetta ? spec.arms.fughetta : *spec.arms.control;
    std::string model;
    const auto result = omp_run(events, which, arm.shell.value_or(false), model);
    auto failures = result.answer ? judge(spec, *result.answer, result.seen) : std::vector<std::string>{"no JSON answer"};
    std::vector<std::string> missing;
    if (which == side::fughetta)
        for (const auto required : arm.required.value_or(std::vector<tool>{}))
            if (!result.seen.calls.contains(spelled(required)))
                missing.push_back(spelled(required));
    std::cout << json::write(object{{"task", spec.id},
                                    {"arm", spelled(which)},
                                    {"model", model},
                                    {"calls", result.counts.calls},
                                    {"failed_calls", result.counts.failed_calls},
                                    {"input_tokens", result.counts.input_tokens},
                                    {"cached_input_tokens", result.counts.cached_input_tokens},
                                    {"output_tokens", result.counts.output_tokens},
                                    {"calls_by_tool", json::to_value(result.seen.calls)},
                                    {"passed", failures.empty() && missing.empty() && result.outside.empty()},
                                    {"failures", json::to_value(failures)},
                                    {"missing_tools", json::to_value(missing)},
                                    {"outside_tools", json::to_value(result.outside)}})
              << '\n';
}

auto task_directories(const std::filesystem::path& root) -> std::vector<std::filesystem::path> {
    std::vector<std::filesystem::path> found;
    for (const auto& entry : std::filesystem::directory_iterator{root})
        if (std::filesystem::exists(entry.path() / "task.json"))
            found.push_back(entry.path());
    std::ranges::sort(found);
    return found;
}

void check_task(const task& spec, const std::filesystem::path& directory) {
    const auto where = directory.filename().string() + ": ";
    test::require(spec.phase >= 1 && spec.phase <= 9, where + "phase outside 1..9");
    const auto project = directory / spec.project;
    test::require(std::filesystem::is_directory(project) && !std::filesystem::is_empty(project), where + "empty project " + spec.project);
    if (spec.config)
        test::decode<config::settings>(test::slurp(directory / *spec.config));
    auto check_arm = [&](const toolset& arm, side which) {
        for (const auto required : arm.required.value_or(std::vector<tool>{}))
            test::require(std::ranges::contains(arm.tools, required), where + spelled(which) + " requires " + spelled(required) + " outside its tools");
    };
    check_arm(spec.arms.fughetta, side::fughetta);
    if (spec.arms.control)
        check_arm(*spec.arms.control, side::control);
}

// Validates every task definition: ids T1 to T10, each once.
void check_tasks(const std::filesystem::path& root) {
    std::set<std::string, std::less<>> ids, expected;
    for (const auto& directory : task_directories(root)) {
        const auto spec = read_file<task>(directory / "task.json");
        check_task(spec, directory);
        test::require(ids.insert(spec.id).second, "repeated task id " + spec.id);
    }
    for (int i = 1; i <= 10; ++i)
        expected.insert(std::format("T{}", i));
    test::require(ids == expected, "tasks must be exactly T1..T10");
}

// Writes the prompt and the answer schema for a manual model run of one arm.
void write_prompt(const std::filesystem::path& directory, const std::filesystem::path& output, side which) {
    const auto spec = read_file<task>(directory / "task.json");
    test::require(which == side::fughetta || bool(spec.arms.control), spec.id + " has no control arm");
    const auto& arm = which == side::fughetta ? spec.arms.fughetta : *spec.arms.control;
    std::filesystem::create_directories(output);
    test::spit(output / "task.txt", spec.prompt + (arm.context ? "\n\n" + *arm.context : std::string{}) + '\n');
    test::spit(output / "schema.json", json::write(spec.schema) + '\n');
}
} // namespace

int main(int argc, char** argv) try {
    test::require(argc >= 3, "usage: tasks <root> check | tasks <task> prompt|judge|serve ...");
    const std::filesystem::path directory{argv[1]};
    const std::string_view mode{argv[2]};
    if (mode == "check") {
        check_tasks(directory);
        return 0;
    }
    if (mode == "prompt") {
        test::require(argc == 4 || argc == 5, "usage: tasks <task> prompt <output> [fughetta|control]");
        const auto which = json::from_value<side>(value{std::string{argc == 5 ? argv[4] : "fughetta"}});
        test::require(bool(which), "unknown arm");
        write_prompt(directory, argv[3], *which);
        return 0;
    }
    if (mode == "judge") {
        test::require(argc == 5, "usage: tasks <task> judge <omp-events.jsonl> fughetta|control");
        const auto which = json::from_value<side>(value{std::string{argv[4]}});
        test::require(bool(which), "unknown arm");
        judge_live(directory, argv[3], *which);
        return 0;
    }
    if (mode == "serve") {
        // A model client runs the task against this workspace over HTTP; the workspace stops when standard input closes.
        const auto spec = read_file<task>(directory / "task.json");
        workspace service{spec, directory};
        std::jthread releaser;
        if (spec.holder) {
            const auto& held = *spec.holder;
            const auto port = service.port();
            test::tool(port, "read", json::write(object{{"project", "app"}, {"agent", "holder"}, {"path", held.path}}));
            test::tool(port, "edit",
                       json::write(object{{"project", "app"},
                                          {"agent", "holder"},
                                          {"operation_id", "holder-edit"},
                                          {"path", held.path},
                                          {"old_string", held.old_string},
                                          {"new_string", held.new_string}}));
            releaser = std::jthread{[&service, port, after = std::chrono::seconds{held.release_after}](std::stop_token stop) {
                const std::string refused = R"(tool_calls_total{tool="edit",result="error"} )";
                while (!stop.stop_requested()) {
                    const auto text = service.metrics();
                    if (const auto at = text.find(refused); at != std::string::npos && text.compare(at + refused.size(), 1, "0") != 0)
                        break;
                    std::this_thread::sleep_for(200ms);
                }
                for (auto until = std::chrono::steady_clock::now() + after; !stop.stop_requested() && std::chrono::steady_clock::now() < until;)
                    std::this_thread::sleep_for(200ms);
                if (!stop.stop_requested())
                    test::request(port, http::method::POST, "/api/v1/projects/app/handles/close", R"({"agent":"holder"})");
            }};
        }
        std::cout << json::write(object{{"url", std::format("http://127.0.0.1:{}/mcp/p/app", service.port())}, {"token", "sk_test"}}) << '\n' << std::flush;
        for (std::string line; std::getline(std::cin, line);) {
        }
        if (releaser.joinable()) {
            releaser.request_stop();
            releaser.join();
        }
        service.stop();
        return 0;
    }
    throw std::invalid_argument("unknown mode " + std::string{mode});
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
