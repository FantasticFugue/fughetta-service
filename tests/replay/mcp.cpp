#include <re2/re2.h>
import launch;
import difference;
class replay_tokenizer {
    static constexpr std::string_view whitespace = R"([\x09-\x0D\x20\x85\p{Z}])";
    RE2 pieces_{R"([^\r\n\p{L}\p{N}]?[\p{Lu}\p{Lt}\p{Lm}\p{Lo}\p{M}]*[\p{Ll}\p{Lm}\p{Lo}\p{M}]+(?i:'s|'t|'re|'ve|'m|'ll|'d)?|)"
                R"([^\r\n\p{L}\p{N}]?[\p{Lu}\p{Lt}\p{Lm}\p{Lo}\p{M}]+[\p{Ll}\p{Lm}\p{Lo}\p{M}]*(?i:'s|'t|'re|'ve|'m|'ll|'d)?|)"
                R"(\p{N}{1,3}| ?[^\x09-\x0D\x20\x85\p{Z}\p{L}\p{N}]+[\r\n/]*|[\x09-\x0D\x20\x85\p{Z}]*[\r\n]+)"};
    RE2 spaces_{std::string{whitespace} + "+"};
    std::map<std::string, unsigned, std::less<>> ranks_;

    static auto unbase64(std::string_view text) -> std::string {
        constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        unsigned bits = 0, used = 0;
        std::string bytes;
        for (const char digit : text) {
            if (digit == '=')
                break;
            auto value = alphabet.find(digit);
            if (value == alphabet.npos)
                throw std::runtime_error("invalid tokenizer ranks");
            bits = (bits << 6) | static_cast<unsigned>(value);
            used += 6;
            if (used >= 8) {
                used -= 8;
                bytes.push_back(static_cast<char>(bits >> used));
            }
        }
        return bytes;
    }

    auto piece(std::string_view text) const -> std::size_t {
        if (ranks_.contains(text))
            return 1;
        std::vector<std::size_t> offsets(text.size() + 1);
        std::iota(offsets.begin(), offsets.end(), 0);
        while (offsets.size() > 2) {
            auto selected = offsets.end();
            auto best = std::numeric_limits<unsigned>::max();
            for (auto it = offsets.begin() + 1; it + 1 != offsets.end(); ++it) {
                auto rank = ranks_.find(text.substr(it[-1], it[1] - it[-1]));
                if (rank != ranks_.end() && rank->second < best) {
                    best = rank->second;
                    selected = it;
                }
            }
            if (selected == offsets.end())
                break;
            offsets.erase(selected);
        }
        return offsets.size() - 1;
    }

public:
    explicit replay_tokenizer(const std::filesystem::path& path) {
        std::ifstream input{path};
        std::string token;
        unsigned rank = 0;
        while (input >> token >> rank)
            ranks_.emplace(unbase64(token), rank);
        if (ranks_.size() != 199998 || !pieces_.ok() || !spaces_.ok())
            throw std::runtime_error("cannot load o200k_base ranks or rules");
    }

    auto count(std::string_view text) const -> std::size_t {
        std::size_t count = 0;
        while (!text.empty()) {
            std::string_view match;
            if (!pieces_.Match(text, 0, text.size(), RE2::ANCHOR_START, &match, 1)) {
                if (!spaces_.Match(text, 0, text.size(), RE2::ANCHOR_START, &match, 1))
                    throw std::runtime_error("invalid UTF-8 in tokenizer input");
                if (match.size() < text.size()) {
                    auto last = match.size() - 1;
                    while ((static_cast<unsigned char>(match[last]) & 0xc0) == 0x80)
                        --last;
                    if (last)
                        match = match.substr(0, last);
                }
            }
            count += piece(match);
            text.remove_prefix(match.size());
        }
        return count;
    }
};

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
// previous: the tool surface before phase 2; host: the agent's own shell;
// specified: the tool surface in TODO.md.
enum class surface : std::uint8_t { previous, host, specified };
enum class readiness : std::uint8_t { replayed, tools_missing };
} // namespace tasks

namespace {
using json::array;
using json::object;
using json::value;
using tasks::readiness;
using tasks::side;
using tasks::surface;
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
auto string(const value& item, std::string_view name) -> std::string { return string(field(item, name)); }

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

using aliases = std::map<std::string, value, std::less<>>;
auto substitute(value item, const aliases& bindings) -> value {
    if (auto alias = property(item, "$ref"))
        return bindings.at(string(*alias));
    if (auto fields = item.to_object()) {
        for (auto& [key, part] : *fields)
            part = substitute(std::move(part), bindings);
        return std::move(*fields);
    }
    if (auto items = item.to_array()) {
        for (auto& part : *items)
            part = substitute(std::move(part), bindings);
        return std::move(*items);
    }
    return item;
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

// A replay task: a fixed project, a prompt and a judge over the JSON answer.
// The judge maps a JSON Pointer into the answer to its expectation.

// observed: the answered value appears in a recorded tool result, so the
// answer reports what a call returned. computed: the answered value appears in
// the output of a shell command the agent ran beside Fughetta, so the agent
// derived it from what it retrieved. counts: the answered number equals the
// completed calls of that tool on the specified surface, or the host commands
// that ran one of the arm's operations. concluded: the answered string equals
// the outcome of the last run of the named target, passed or failed.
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
// project's operations run on a host without Fughetta. operations: for each
// target, the text that marks a host command as a run of it. shell: whether
// the agent may run shell commands beside the arm's Fughetta tools.
struct toolset {
    std::vector<tool> tools;
    std::optional<std::vector<tool>> required;
    std::optional<std::string> context;
    std::optional<std::map<std::string, std::string, std::less<>>> operations;
    std::optional<bool> shell;
};
struct arms {
    toolset fughetta;
    std::optional<toolset> control;
};
struct usage {
    std::uint64_t calls, failed_calls, input_tokens, cached_input_tokens, output_tokens;
    friend auto operator==(const usage&, const usage&) -> bool = default;
};
// passed: the judgment recorded with the trajectory. A stored run that the
// judge now decides differently fails the summary.
struct trajectory {
    side arm;
    std::string file, model, reasoning, recorded;
    enum surface surface;
    bool passed;
    std::optional<usage> baseline;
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
    readiness status;
    std::string prompt;
    value schema;
    std::map<std::string, expectation, std::less<>> judge;
    struct arms arms;
    std::string project;
    std::optional<std::string> config;
    std::optional<struct holder> holder;
    std::optional<std::vector<trajectory>> trajectories;
};

template <class T> auto read_file(const std::filesystem::path& file) -> T {
    auto parsed = json::read<T, json::strict>(test::slurp(file));
    test::require(bool(parsed), file.string() + ": " + (parsed ? std::string{} : parsed.error().message));
    return std::move(*parsed);
}

template <class E> auto spelled(E item) -> std::string { return string(json::to_value(item)); }

// What a run did, for the expectations that look past the answer: the text of
// every completed tool result and the completed calls per tool. counted is
// false when the calls are not on the specified surface.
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

// The status of a Fughetta run conclusion in a tool result, passed or failed.
// An MCP response names the structured result structuredContent; a Codex
// event names it structured_content.
auto conclusion(const value& result, std::string_view structured_field) -> std::optional<std::string> {
    if (auto structured = property(result, structured_field))
        if (auto concluded = property(*structured, "conclusion"))
            if (auto status = property(*concluded, "status"))
                if (auto text = status->to_string())
                    return *text;
    return {};
}

// Records a run conclusion against its target. A run that outlasts its budget
// returns a job; wait_for and query name only the job, so its target comes from
// the run that started it. A new run replaces the target's conclusion, and only
// its own job concludes the target afterwards.
void record_conclusion(evidence& run, const std::optional<value>& arguments, const value& result, std::string_view structured_field) {
    const auto structured = property(result, structured_field);
    const auto returned = structured ? property(*structured, "job") : std::nullopt;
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
    if (auto status = conclusion(result, structured_field))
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

auto rows(std::istream& input) -> std::vector<value> {
    std::vector<value> result;
    for (std::string line; std::getline(input, line);)
        if (!line.empty())
            result.push_back(test::decode<value>(line));
    return result;
}
auto rows(const std::filesystem::path& file) -> std::vector<value> {
    std::ifstream input{file};
    test::require(bool(input), "cannot open " + file.string());
    return rows(input);
}

class workspace {
    test::scratch root_{"replay", REPLAY_BUILD_ROOT};
    std::uint16_t source_port_ = test::port(), port_ = test::port();
    std::unique_ptr<test::child> source_, gateway_;

public:
    explicit workspace(const value& scenario, const std::filesystem::path& directory, bool idle = false, bool managed = false) {
        auto doc = test::document(root_.dir, port_, source_port_);
        auto& project = doc.projects.at("app");
        if (auto config = property(scenario, "config"))
            project = config->to_string() ? test::decode<config::settings>(test::slurp(directory / string(*config)))
                                          : test::decode<config::settings>(json::write(*config));
        if (idle)
            doc.limits.session_idle_seconds = 2;
        auto file = root_.dir / "config.json";
        managed = managed || property(scenario, "worker") == value{true};
        if (managed)
            doc.runtime = {.threads = 8, .jobs = 1, .workers = 1};
        const auto storage = std::filesystem::path{doc.server.storage};
        const auto source_storage = managed ? storage / "source" : root_.dir / "source";
        auto restore = [&](std::string_view key, const std::filesystem::path& destination) {
            if (const auto snapshot = property(scenario, key)) {
                std::filesystem::create_directories(destination.parent_path());
                std::filesystem::copy(directory / string(*snapshot), destination,
                                      std::filesystem::copy_options::recursive | std::filesystem::copy_options::skip_symlinks);
            }
        };
        restore("source_state", source_storage);
        restore("semantic_state", storage / ".semantic");
        test::spit(file, json::write(doc));
        if (managed) {
            gateway_ = std::make_unique<test::child>(test::service_command(SERVICE_EXECUTABLE, root_.dir, {"--workspace-config", file.string()}));
        } else {
            source_ = std::make_unique<test::child>(
                test::source_command(SERVICE_EXECUTABLE, root_.dir, {"--port", std::to_string(source_port_), "--storage", source_storage.string()}));
            gateway_ = std::make_unique<test::child>(test::gateway_command(SERVICE_EXECUTABLE, root_.dir, {file.string()}));
            test::ready(*source_, source_port_);
        }
        test::ready(*gateway_, port_);
        if (managed)
            test::eventually(
                [&] {
                    test::require(!gateway_->finished(), gateway_->output());
                    auto health = test::request(port_, http::method::GET, "/healthz");
                    return health.status == 200 && property(test::decode<value>(health.body), "lifecycle") == value{"ready"};
                },
                60s);
        seed(scenario, directory);
    }

    void seed(const value& scenario, const std::filesystem::path& directory, std::string_view prefix = {}) const {
        const auto fixture = property(scenario, "fixture");
        if (!fixture)
            return;
        // A fixture is a directory seeded whole, or a map from path to file.
        std::map<std::string, std::filesystem::path, std::less<>> files;
        if (const auto tree = fixture->to_string()) {
            const auto root = directory / *tree;
            for (const auto& entry : std::filesystem::recursive_directory_iterator{root})
                if (entry.is_regular_file())
                    files.emplace(entry.path().lexically_relative(root).generic_string(), entry.path());
        } else {
            for (const auto& [path, file] : fixture->to_object().value())
                files.emplace(path, directory / string(file));
        }
        if (files.empty())
            return;
        for (const auto& [path, file] : files)
            test::tool(port_, "write",
                       json::write(object{{"project", "app"},
                                          {"agent", "fixture"},
                                          {"operation_id", std::string{prefix} + "fixture-seed-" + path},
                                          {"path", std::string{prefix} + path},
                                          {"content", test::slurp(file)}}));
        test::request(port_, http::method::POST, "/api/v1/projects/app/handles/close", R"({"agent":"fixture"})");
    }

    auto root() const -> std::string { return root_.dir.string(); }
    auto port() const -> std::uint16_t { return port_; }

    using notification = std::function<void(const value&)>;
    auto call(const value& request, std::string path, bool stream = false, const notification& notify = {}) const -> test::response {
        test::require(path == "/mcp" || path == "/mcp/config" || path == "/mcp/p/app", "invalid replay route");
        auto body = json::write(request);
        if (!stream)
            return test::request(port_, http::method::POST, std::move(path), std::move(body));
        native::context context;
        auto io = context.get_scheduler();
        auto run = [&]() -> coroutine::task<test::response> {
            auto peer = co_await io::connect(io, {net::ip::address_v4::loopback(), port_});
            test::http_stream transport{peer};
            http::v1::client client{transport};
            http::request head{.method = http::method::POST,
                               .target = std::move(path),
                               .scheme = "http",
                               .authority = "localhost",
                               .fields = {{"authorization", "Bearer sk_test"},
                                          {"accept", "text/event-stream"},
                                          {"content-type", "application/json"},
                                          {"content-length", std::to_string(body.size())},
                                          {"host", "localhost"}}};
            http::span_body payload{std::as_bytes(std::span{body.data(), body.size()})};
            auto response = co_await http::coroutine::request(client, std::move(head), payload);
            std::array<std::byte, 4096> buffer;
            std::string pending, result;
            bool event_stream = std::ranges::any_of(
                response.head.fields, [](const auto& header) { return header.name == "content-type" && header.value.starts_with("text/event-stream"); });
            while (auto count = co_await http::coroutine::read(response.body, buffer)) {
                pending.append(reinterpret_cast<const char*>(buffer.data()), count);
                if (!event_stream)
                    continue;
                for (auto end = pending.find("\n\n"); end != pending.npos; end = pending.find("\n\n")) {
                    auto frame = pending.substr(0, end);
                    pending.erase(0, end + 2);
                    auto data = frame.find("data: ");
                    if (data == frame.npos)
                        continue;
                    auto raw = frame.substr(data + 6);
                    auto event = test::decode<value>(raw);
                    if (property(event, "method") && notify)
                        notify(event);
                    else if (property(event, "id"))
                        result = std::move(raw);
                }
            }
            co_return test::response{response.head.status.code(), event_stream ? std::move(result) : std::move(pending)};
        };
        auto outcome = cores::run(context, coroutine::deadline(io, test::request_timeout, run()));
        test::require(outcome && outcome->has_value(), "MCP stream deadline exceeded");
        return std::move(**outcome);
    }
    auto metrics() const -> std::string {
        auto response = test::request(port_, http::method::GET, "/metrics");
        test::require(response.status == 200, response.body);
        return response.body;
    }
    auto logs() const -> std::string {
        auto received = gateway_->output();
        if (source_)
            received += source_->output();
        return received;
    }
    ~workspace() {
        for (auto* process : {gateway_.get(), source_.get()})
            if (process && !process->finished()) {
                try {
                    process->stop();
                } catch (const std::exception& error) {
                    std::cerr << error.what() << '\n';
                }
            }
    }
    void stop() {
        auto finish = [](std::unique_ptr<test::child> process) {
            if (process) {
                const auto status = process->stop();
                test::require(status == 0, process->output());
            }
        };
        finish(std::move(gateway_));
        finish(std::move(source_));
    }
};

void assert_response(const value& entry, const value& body, aliases& bound, std::string_view root) {
    const auto check = property(entry, "check");
    if (!check) {
        equal(substitute(field(entry, "body"), bound), body, "");
        return;
    }
    for (const auto& assertion : check->to_array().value()) {
        const auto path = string(assertion, "path");
        auto actual = pointer(body, path);
        if (property(assertion, "temporary_root") == value{true}) {
            auto text = string(actual);
            for (auto offset = text.find(root); offset != text.npos; offset = text.find(root, offset + 6))
                text.replace(offset, root.size(), "$ROOT");
            actual = std::move(text);
        }
        if (const auto name = property(assertion, "bind")) {
            const auto key = string(*name);
            test::require(!bound.contains(key), path + ": repeated binding " + key);
            if (property(assertion, "nonempty") == value{true})
                test::require(!string(actual).empty(), path + ": expected a nonempty value");
            if (const auto fresh = property(assertion, "distinct"))
                for (const auto& other : fresh->to_array().value())
                    test::require(bound.at(string(other)) != actual, path + ": expected a distinct value, got " + json::write(actual));
            bound.emplace(key, actual);
        }
        if (const auto expected = property(assertion, "equals"))
            equal(substitute(*expected, bound), actual, path);
        if (const auto minimum = property(assertion, "at_least")) {
            auto number = json::from_value<double>(actual);
            test::require(number && *number >= json::from_value<double>(*minimum).value(),
                          path + ": expected value at least " + json::write(*minimum) + ", got " + json::write(actual));
        }
        if (const auto part = property(assertion, "contains"))
            test::require(string(actual).contains(string(*part)), path + ": expected text containing " + json::write(*part) + ", got " + json::write(actual));
    }
}

class transcript {
    workspace& service_;
    const std::vector<value>& trace_;
    const replay_tokenizer& tokenizer_;
    value budget_;
    aliases bindings_;
    std::size_t cursor_ = 1, calls_ = 0, total_ = 0;
    std::string prefix_;
    std::ostream* candidate_;
    // What each subagent handle sent and received.
    std::map<std::string, std::string, std::less<>> children_;

    void tokens(const value& body) {
        std::size_t count = 0;
        if (auto error = property(body, "error")) {
            count = tokenizer_.count(json::write(*error));
        } else if (const auto paths = property(budget_, property(body, "result") ? "visible" : "notification_visible")) {
            for (const auto& item : paths->to_array().value()) {
                auto visible = pointer(body, string(item));
                auto text = visible.to_string();
                count += tokenizer_.count(text ? *text : json::write(visible));
            }
        }
        total_ += count;
        test::require(std::cmp_less_equal(count, field(budget_, "response").to_int64().value()), std::format("response counted {} tokens", count));
    }

    void receive(const value& sent, std::string_view direction, int status, const value& body) {
        const auto& expected = trace_.at(cursor_++);
        equal(value{direction}, field(expected, "direction"), "/direction");
        equal(field(sent, "client"), field(expected, "client"), "/client");
        equal(field(sent, "correlation"), field(expected, "correlation"), "/correlation");
        if (direction == "receive")
            equal(field(expected, "status"), status, "/status");
        if (candidate_) {
            auto captured = expected.to_object().value();
            captured["body"] = body;
            *candidate_ << json::write(captured) << '\n';
        }
        tokens(body);
        assert_response(expected, body, bindings_, service_.root());
    }

    void prefix_paths(value& selection) const {
        if (auto* fields = std::get_if<object>(&selection.data)) {
            if (auto path = fields->find("path"); path != fields->end())
                path->second = prefix_ + string(path->second);
            if (auto changes = fields->find("changes"); changes != fields->end())
                if (auto* entries = std::get_if<array>(&changes->second.data))
                    for (auto& edit : *entries)
                        prefix_paths(edit);
        }
    }

    void send(bool idle) {
        const auto& sent = trace_.at(cursor_++);
        ++calls_;
        equal(value{"send"}, field(sent, "direction"), "/direction");
        auto request = substitute(property(sent, "template").value_or(field(sent, "body")), bindings_);
        test::require(property(request, "id") == property(field(sent, "body"), "id"), "/id: request alias changed the captured correlation");
        if (auto* message = std::get_if<object>(&request.data)) {
            auto params = message->find("params");
            if (params != message->end())
                if (auto* parameters = std::get_if<object>(&params->second.data)) {
                    auto arguments = parameters->find("arguments");
                    if (arguments != parameters->end())
                        if (auto* args = std::get_if<object>(&arguments->second.data)) {
                            if (!prefix_.empty())
                                prefix_paths(arguments->second);
                            if (idle && parameters->get("name").value_or(nullptr) == value{"scope"} &&
                                args->get("action").value_or(nullptr) == value{"close"}) {
                                cursor_ = trace_.size();
                                --calls_;
                                return;
                            }
                        }
                }
        }
        if (candidate_)
            *candidate_ << json::write(sent) << '\n';
        auto notify = [&](const value& notification) {
            receive(sent, "notification", 200, notification);
            while (cursor_ < trace_.size() && property(trace_[cursor_], "after") == field(sent, "correlation"))
                send(false);
        };
        auto result = service_.call(request, string(sent, "path"), property(sent, "stream") == value{true}, notify);
        auto body = result.body.empty() ? value{} : test::decode<value>(result.body);
        receive(sent, "receive", result.status, body);
        if (auto outcome = property(body, "result"); outcome && property(request, "method") == value{"tools/call"}) {
            const auto name = string(pointer(request, "/params/name"));
            if (property(*outcome, "isError") != value{true}) {
                ++seen.calls[name];
                seen.since.insert_or_assign(name, seen.results.size());
            }
            leaves(*outcome, seen.results);
            seen.used.insert(name);
            record_conclusion(seen, property(field(request, "params"), "arguments"), *outcome, "structuredContent");
            // A subagent's handle names its parent; what it sent and received is
            // where its assignment, such as the direction it works on, shows.
            if (auto meta = property(field(request, "params"), "_meta"))
                if (auto agent = property(*meta, "fughetta/agent"); agent && property(*meta, "fughetta/parent"))
                    children_[string(*agent)] += json::write(request) + json::write(*outcome);
        }
    }

public:
    transcript(workspace& service, const std::vector<value>& trace, const replay_tokenizer& tokenizer, std::string prefix, std::ostream* candidate)
        : service_(service), trace_(trace), tokenizer_(tokenizer), budget_(field(trace.front(), "budget")), prefix_(std::move(prefix)), candidate_(candidate) {
        test::require(string(budget_, "tokenizer") == "o200k_base", "unknown tokenizer");
    }

    // The final answer of the replayed agent, from the trace's answer row.
    std::optional<value> answer;
    // The results and completed calls of the replayed tools.
    evidence seen{.counted = true};

    auto run(const std::filesystem::path& scenario, bool idle) -> std::size_t {
        try {
            if (candidate_)
                *candidate_ << json::write(trace_.front()) << '\n';
            while (cursor_ < trace_.size()) {
                if (const auto& row = trace_[cursor_]; property(row, "direction") == value{"answer"}) {
                    test::require(!answer, "repeated answer row");
                    answer = field(row, "body");
                    if (candidate_)
                        *candidate_ << json::write(row) << '\n';
                    ++cursor_;
                    continue;
                }
                send(idle);
            }
            test::require(std::cmp_less_equal(total_, field(budget_, "total").to_int64().value()), std::format("task counted {} tokens", total_));
            for (auto& [_, exchanged] : children_)
                seen.assignments.push_back(std::move(exchanged));
            children_.clear();
            return calls_;
        } catch (const std::exception& e) {
            throw std::runtime_error(std::format("{} call {}: {}", scenario.filename().string(), calls_, e.what()));
        }
    }
};

auto replay(workspace& service, const std::vector<value>& trace, const replay_tokenizer& tokenizer, const std::filesystem::path& scenario, bool idle = false,
            std::string prefix = {}, std::ostream* candidate = nullptr) -> std::size_t {
    return transcript{service, trace, tokenizer, std::move(prefix), candidate}.run(scenario, idle);
}

// Replays a task trace and judges its answer row against task.json.
void replay_task(workspace& service, const std::vector<value>& trace, const replay_tokenizer& tokenizer, const std::filesystem::path& directory,
                 std::ostream* candidate) {
    transcript session{service, trace, tokenizer, {}, candidate};
    session.run(directory, false);
    const auto file = directory / "task.json";
    if (!std::filesystem::exists(file)) {
        test::require(!session.answer, "answer row without task.json");
        return;
    }
    const auto spec = read_file<task>(file);
    test::require(bool(session.answer), "task trace needs an answer row");
    // Like a stored trajectory, a trace recorded on the specified surface keeps to the arm's tools.
    const auto where = json::from_value<surface>(field(trace.front(), "surface"));
    test::require(bool(where), spec.id + ": the trace header names no surface");
    if (*where == surface::specified) {
        const auto& arm = spec.arms.fughetta;
        for (const auto& name : session.seen.used)
            test::require(std::ranges::any_of(arm.tools, [&](tool t) { return spelled(t) == name; }), spec.id + " called " + name + " outside its tools");
        for (const auto required : arm.required.value_or(std::vector<tool>{}))
            test::require(session.seen.calls.contains(spelled(required)), spec.id + " never completed " + spelled(required));
    } else
        test::require(*where == surface::previous, spec.id + ": a trace replays Fughetta tools");
    const auto failures = judge(spec, *session.answer, session.seen);
    test::require(failures.empty(), spec.id + " answer: " + (failures.empty() ? std::string{} : failures.front()));
}

using samples = std::map<std::string, std::uint64_t, std::less<>>;
auto metrics(const workspace& service) -> samples {
    std::istringstream source{service.metrics()};
    samples result;
    for (std::string line; std::getline(source, line);) {
        if (line.empty() || line.front() == '#')
            continue;
        const auto split = line.rfind(' ');
        result.emplace(line.substr(0, split), std::stoull(line.substr(split + 1)));
    }
    return result;
}

auto coordination_count(const samples& current, std::string_view key) -> std::uint64_t {
    const auto name = std::format("gateway_{}{{project=\"app\"}}", key);
    const auto found = current.find(name);
    test::require(found != current.end(), "missing coordination metric " + name);
    return found->second;
}

auto drained(const samples& current) -> bool {
    return coordination_count(current, "active_sessions") == 0 && coordination_count(current, "source_observations") == 0;
}

auto median(std::vector<std::uint64_t> values) -> double {
    std::ranges::sort(values);
    return static_cast<double>(values[values.size() / 2]);
}

void soak(const std::vector<value>& trace, const replay_tokenizer& tokenizer, const std::filesystem::path& scenario, bool idle,
          const std::filesystem::path& threshold_file) {
    const auto file = std::filesystem::path{REPLAY_BUILD_ROOT} / (idle ? "soak-idle.jsonl" : "soak-close.jsonl");
    std::ofstream output{file};
    test::require(bool(output), "cannot create " + file.string());
    auto write = [&](object row) { output << json::write(row) << '\n' << std::flush; };
    workspace service{trace.front(), scenario, idle, true};
    write({{"phase", "cold"}, {"scenario", scenario.filename().string()}, {"metrics", json::to_value(metrics(service))}});
    constexpr std::size_t warmup = 3, width = 3, windows = 5;
    std::vector<samples> measured;
    for (std::size_t round = 0; round < warmup + width * windows; ++round) {
        const auto prefix = std::format("round-{}/", round);
        service.seed(trace.front(), scenario, prefix);
        const auto last_call = replay(service, trace, tokenizer, scenario, idle, prefix);
        const auto busy = metrics(service);
        if (idle)
            test::require(!drained(busy), std::format("round {} reached idle sample without live coordination", round));
        write({{"phase", "after-replay"}, {"round", round}, {"path_prefix", prefix}, {"trace_call", last_call}, {"metrics", json::to_value(busy)}});
        auto low = busy;
        const auto deadline = std::chrono::steady_clock::now() + 8s;
        while (!drained(low)) {
            test::require(std::chrono::steady_clock::now() < deadline, std::format("round {} retained coordination resources: {}", round, json::write(low)));
            std::this_thread::sleep_for(250ms);
            low = metrics(service);
        }
        test::require(coordination_count(low, "scope_locks") == coordination_count(busy, "scope_locks"),
                      std::format("round {} changed occupied scopes during idle reclamation", round));
        write({{"phase", round < warmup ? "warmup" : "steady"},
               {"round", round},
               {"path_prefix", prefix},
               {"trace_call", last_call},
               {"metrics", json::to_value(low)}});
        if (round >= warmup)
            measured.push_back(std::move(low));
    }
    service.stop();

    const auto limits = threshold_file.empty() ? value{} : field(test::decode<value>(test::slurp(threshold_file)), idle ? "idle" : "close");
    std::set<std::string> subjects;
    for (const auto& round : measured)
        for (const auto& [key, bytes] : round)
            if (key.starts_with("gateway_process_resident_bytes{")) {
                subjects.insert(key);
                (void)bytes;
            }
    std::size_t complete = 0;
    bool growth = false;
    for (const auto& key : subjects) {
        if (!std::ranges::all_of(measured, [&](const auto& round) { return round.contains(key); })) {
            write({{"metric", key}, {"state", "missing-or-replaced"}});
            continue;
        }
        ++complete;
        std::vector<double> series;
        for (std::size_t window = 0; window < windows; ++window) {
            std::vector<std::uint64_t> points;
            for (std::size_t offset = 0; offset < width; ++offset)
                points.push_back(measured[window * width + offset].at(key));
            series.push_back(median(std::move(points)));
        }
        double numerator = 0, denominator = 0;
        const auto midpoint = (windows - 1) / 2.0;
        for (std::size_t i = 0; i < series.size(); ++i) {
            const auto x = (static_cast<double>(i) - midpoint) * width;
            numerator += x * series[i];
            denominator += x * x;
        }
        const auto slope = numerator / denominator;
        const auto increase = series.back() - series.front();
        const bool sustained = series[windows - 1] > series[windows - 2] && series[windows - 2] > series[windows - 3];
        write({{"metric", key}, {"medians", json::to_value(series)}, {"bytes_per_round", slope}, {"increase_bytes", increase}, {"sustained", sustained}});
        if (!threshold_file.empty()) {
            const auto role_start = key.find("role=\"") + 6;
            const auto role = key.substr(role_start, key.find('"', role_start) - role_start);
            const auto limit = field(limits, role);
            growth = growth || (sustained && slope > json::from_value<double>(field(limit, "bytes_per_round")).value() &&
                                increase > json::from_value<double>(field(limit, "increase_bytes")).value());
        }
    }
    std::cout << "Resource series: " << file.string() << '\n';
    for (auto role : {"gateway", "source", "worker"})
        if (!std::ranges::any_of(subjects, [role](const auto& key) { return key.contains(std::format("role=\"{}\"", role)); }))
            write({{"role", role}, {"state", "no-samples"}});
    test::require(complete > 0, "no stable RSS observations in Release run");
    test::require(!growth, "sustained Release resource growth: " + file.string());
}

// One `codex exec --json` event. Fields the summary does not use are ignored.
struct codex_item {
    std::string type;
    std::optional<std::string> status, server, tool, text, command, aggregated_output, prompt;
    std::optional<std::int64_t> exit_code;
    std::optional<value> arguments, result;
};
struct codex_usage {
    std::uint64_t input_tokens, cached_input_tokens, output_tokens;
};
struct codex_event {
    std::string type;
    std::optional<codex_item> item;
    std::optional<codex_usage> usage;
};

struct run_result {
    usage counts{};
    evidence seen;
    // Calls outside the arm's tools, one message each.
    std::vector<std::string> outside;
    std::optional<value> answer;
};

// Reads a trajectory and checks every call against the arm: on the specified
// surface only the arm's Fughetta tools, on the previous surface only
// Fughetta tools, and on the host only shell commands and native file edits.
// On the host, a command containing one of the arm's operations counts as a
// run, concluded by its exit code. On the specified surface, an arm with shell
// may also run commands, whose output is kept apart from the tool results.
auto codex_run(const std::filesystem::path& file, const toolset& arm, surface where) -> run_result {
    std::ifstream input{file};
    test::require(bool(input), "cannot open " + file.string());
    run_result result;
    for (std::string line; std::getline(input, line);) {
        if (line.empty())
            continue;
        auto event = json::read<codex_event>(line);
        test::require(bool(event), file.string() + ": " + (event ? std::string{} : event.error().message));
        if (event->usage) {
            result.counts.input_tokens += event->usage->input_tokens;
            result.counts.cached_input_tokens += event->usage->cached_input_tokens;
            result.counts.output_tokens += event->usage->output_tokens;
        }
        if (event->type != "item.completed" || !event->item)
            continue;
        const auto& item = *event->item;
        if (item.type == "command_execution" || item.type == "mcp_tool_call" || item.type == "file_change") {
            const bool completed = item.status == "completed";
            ++(completed ? result.counts.calls : result.counts.failed_calls);
            const bool fughetta = item.type == "mcp_tool_call" && item.server == "fughetta";
            const auto name = item.type == "mcp_tool_call" ? item.server.value_or("") + "." + item.tool.value_or("")
                              : item.type == "file_change" ? std::string{"file_change"}
                                                           : std::string{"shell"};
            const bool shell = item.type == "command_execution" && arm.shell.value_or(false);
            const bool allowed = where == surface::host ? !fughetta && item.type != "mcp_tool_call"
                                 : where == surface::previous
                                     ? fughetta
                                     : shell || (fughetta && std::ranges::any_of(arm.tools, [&](tool t) { return spelled(t) == item.tool; }));
            if (!allowed)
                result.outside.push_back(name);
            if (fughetta) {
                result.seen.used.insert(*item.tool);
                if (completed) {
                    ++result.seen.calls[*item.tool];
                    result.seen.since.insert_or_assign(*item.tool, result.seen.results.size());
                }
            }
            if (where == surface::host && item.type == "command_execution" && arm.operations) {
                // One command can run several operations, as a build and the test after it; it counts as one run, and its exit
                // code concludes every operation it ran.
                bool ran = false;
                for (const auto& [target, marker] : *arm.operations)
                    if (item.command.value_or("").contains(marker)) {
                        ran = true;
                        result.seen.conclusions.insert_or_assign(target, item.exit_code == std::optional<std::int64_t>{0} ? "passed" : "failed");
                    }
                if (ran)
                    ++result.seen.calls[spelled(tool::run)];
            }
            if (item.result) {
                leaves(*item.result, result.seen.results);
                record_conclusion(result.seen, item.arguments, *item.result, "structured_content");
            }
            if (item.aggregated_output)
                (where == surface::host ? result.seen.results : result.seen.outputs).push_back(*item.aggregated_output);
        } else if (item.type == "collab_tool_call" && item.tool == "spawn_agent" && item.status == "completed" && item.prompt) {
            result.seen.assignments.push_back(*item.prompt);
        } else if (item.type == "agent_message" && item.text) {
            if (auto answer = json::read<value>(*item.text))
                result.answer = std::move(*answer);
        }
    }
    result.seen.counted = where == surface::specified || (where == surface::host && arm.operations.has_value());
    return result;
}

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
        // omp lists every tool the server lists, so a live Fughetta run may call any surface tool; the arm's tools only bound replayed
        // trajectories, and its required tools must still be called. Interim tools outside the surface still fail the run.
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
                    record_conclusion(result.seen, event->args, object{{"structured_content", *structured}}, "structured_content");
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
    const auto trace = directory / "trace.jsonl";
    test::require((spec.status == readiness::replayed) == std::filesystem::exists(trace), where + "status replayed must match the presence of trace.jsonl");
    if (spec.status == readiness::replayed) {
        const auto header = rows(trace).front();
        test::require(property(header, "fixture") == value{spec.project}, where + "trace fixture differs from the task project");
    }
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

auto trajectory_row(const task& spec, const std::filesystem::path& directory, const trajectory& run) -> object {
    const auto where = std::format("{} {}: ", spec.id, spelled(run.arm));
    const auto& arm = run.arm == side::fughetta ? spec.arms.fughetta : spec.arms.control.value();
    const auto result = codex_run(directory / run.file, arm, run.surface);
    test::require(bool(result.answer), where + "trajectory has no JSON answer");
    if (run.baseline)
        test::require(result.counts == *run.baseline,
                      where + "measured " + json::write(json::to_value(result.counts)) + ", baseline " + json::write(json::to_value(*run.baseline)));
    const auto failures = judge(spec, *result.answer, result.seen);
    auto missing = std::vector<std::string>{};
    if (run.surface == surface::specified)
        for (const auto required : arm.required.value_or(std::vector<tool>{}))
            if (!result.seen.calls.contains(spelled(required)))
                missing.push_back(spelled(required));
    return {{"task", spec.id},
            {"arm", spelled(run.arm)},
            {"surface", spelled(run.surface)},
            {"model", run.model},
            {"calls", result.counts.calls},
            {"failed_calls", result.counts.failed_calls},
            {"input_tokens", result.counts.input_tokens},
            {"cached_input_tokens", result.counts.cached_input_tokens},
            {"output_tokens", result.counts.output_tokens},
            {"passed", failures.empty() && missing.empty() && result.outside.empty()},
            {"failures", json::to_value(failures)},
            {"missing_tools", json::to_value(missing)},
            {"outside_tools", json::to_value(result.outside)}};
}

// Validates every task definition and measures each stored trajectory. Every
// arm of every task gets a row; an arm without a trajectory reports why.
void summarize_tasks(const std::filesystem::path& root) {
    array table;
    std::vector<std::string> failed;
    std::set<std::string, std::less<>> ids;
    std::vector<std::pair<task, std::filesystem::path>> specs;
    for (const auto& directory : task_directories(root))
        specs.emplace_back(read_file<task>(directory / "task.json"), directory);
    auto number = [](const auto& entry) {
        const auto& id = entry.first.id;
        int parsed = 0;
        const bool valid = id.starts_with('R') && std::from_chars(id.data() + 1, id.data() + id.size(), parsed).ec == std::errc{};
        return valid ? parsed : 0;
    };
    std::ranges::sort(specs, {}, number);
    for (const auto& [spec, directory] : specs) {
        check_task(spec, directory);
        test::require(ids.insert(spec.id).second, "repeated task id " + spec.id);
        const auto& runs = spec.trajectories.value_or(std::vector<trajectory>{});
        for (const auto arm : {side::fughetta, side::control}) {
            if (arm == side::control && !spec.arms.control)
                continue;
            bool measured = false;
            for (const auto& run : runs)
                if (run.arm == arm) {
                    auto row = trajectory_row(spec, directory, run);
                    if (row.get("passed").value_or(value{}) != value{run.passed})
                        failed.push_back(std::format("{} {} {}", spec.id, spelled(arm), spelled(run.surface)));
                    table.emplace_back(std::move(row));
                    measured = true;
                }
            if (measured)
                continue;
            table.emplace_back(
                object{{"task", spec.id}, {"arm", spelled(arm)}, {"status", spec.status == readiness::replayed ? "not_run" : spelled(spec.status)}});
        }
    }
    std::set<std::string, std::less<>> expected;
    for (int i = 1; i <= 10; ++i)
        expected.insert(std::format("R{}", i));
    test::require(ids == expected, "replay tasks must be exactly R1..R10");
    const auto file = std::filesystem::path{REPLAY_BUILD_ROOT} / "replay-summary.json";
    const auto text = json::write(value{std::move(table)});
    test::spit(file, text + '\n');
    std::cout << text << '\n';
    test::require(failed.empty(), "trajectories judged differently from their record: " + json::write(json::to_value(failed)));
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

void record(workspace& service, const value& scenario, std::istream& input) {
    std::cout << json::write(scenario) << '\n' << std::flush;
    bool answered = false;
    for (std::string line; std::getline(input, line);) {
        if (line.empty())
            continue;
        auto sent = test::decode<value>(line);
        test::require(!answered, "the answer row must be the last record");
        std::cout << json::write(sent) << '\n' << std::flush;
        if (property(sent, "direction") == value{"answer"}) {
            field(sent, "body");
            answered = true;
            continue;
        }
        auto response = service.call(field(sent, "body"), string(sent, "path"), property(sent, "stream") == value{true}, [&](const value& body) {
            std::cout << json::write(object{
                             {"direction", "notification"}, {"client", field(sent, "client")}, {"correlation", field(sent, "correlation")}, {"body", body}})
                      << '\n'
                      << std::flush;
        });
        auto body = response.body.empty() ? value{} : test::decode<value>(response.body);
        std::cout << json::write(object{{"direction", "receive"},
                                        {"client", field(sent, "client")},
                                        {"correlation", field(sent, "correlation")},
                                        {"status", response.status},
                                        {"body", std::move(body)}})
                  << '\n'
                  << std::flush;
    }
}
} // namespace

int main(int argc, char** argv) try {
    test::require(argc >= 2, "usage: mcp-replay-test <scenario> [record|candidate|tokens|summary|prompt|judge|serve|soak-close|soak-idle]");
    const std::filesystem::path directory{argv[1]};
    auto mode = argc >= 3 ? std::string_view{argv[2]} : std::string_view{};
    const auto tokenizer_root = std::filesystem::path{REPLAY_ROOT} / "tokenizers";
    if (mode == "summary") {
        summarize_tasks(directory);
        return 0;
    }
    if (mode == "prompt") {
        test::require(argc == 4 || argc == 5, "usage: mcp-replay-test <task> prompt <output> [fughetta|control]");
        const auto which = json::from_value<side>(value{std::string{argc == 5 ? argv[4] : "fughetta"}});
        test::require(bool(which), "unknown arm");
        write_prompt(directory, argv[3], *which);
        return 0;
    }
    if (mode == "judge") {
        test::require(argc == 5, "usage: mcp-replay-test <task> judge <omp-events.jsonl> fughetta|control");
        const auto which = json::from_value<side>(value{std::string{argv[4]}});
        test::require(bool(which), "unknown arm");
        judge_live(directory, argv[3], *which);
        return 0;
    }
    if (mode == "tokens") {
        replay_tokenizer tokenizer{tokenizer_root / "o200k_base.tiktoken"};
        for (const auto& row : rows(tokenizer_root / "o200k_base-samples.jsonl"))
            equal(field(row, "count"), static_cast<std::int64_t>(tokenizer.count(string(row, "text"))), "/count");
        return 0;
    }
    if (mode == "serve") {
        // A model client runs the task against this workspace over HTTP; the workspace stops when standard input closes.
        const auto spec = read_file<task>(directory / "task.json");
        object scenario{{"fixture", spec.project}, {"worker", true}};
        if (spec.config)
            scenario.emplace_back("config", value{*spec.config});
        workspace service{value{std::move(scenario)}, directory};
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
    if (mode == "record") {
        auto scenario = test::decode<value>(test::slurp(directory / "scenario.json"));
        workspace service{scenario, directory};
        record(service, scenario, std::cin);
        service.stop();
        return 0;
    }
    auto trace = rows(directory / "trace.jsonl");
    test::require(!trace.empty(), "empty MCP trace");
    replay_tokenizer tokenizer{tokenizer_root / "o200k_base.tiktoken"};
    if (mode == "soak-close" || mode == "soak-idle") {
        soak(trace, tokenizer, directory, mode == "soak-idle", argc >= 4 ? std::filesystem::path{argv[3]} : std::filesystem::path{});
        return 0;
    }
    workspace service{trace.front(), directory};
    std::ofstream candidate;
    if (mode == "candidate") {
        test::require(argc == 4, "candidate replay requires an output file");
        candidate.open(argv[3]);
        test::require(bool(candidate), "cannot create candidate transcript");
    }
    auto write_difference = [&] {
        if (candidate.is_open()) {
            candidate.close();
            auto original = test::slurp(directory / "trace.jsonl");
            auto actual = test::slurp(argv[3]);
            test::spit(std::string{argv[3]} + ".diff", difference::unified(original, actual, "trace.jsonl", "candidate.jsonl"));
        }
    };
    try {
        replay_task(service, trace, tokenizer, directory, candidate.is_open() ? &candidate : nullptr);
        write_difference();
    } catch (...) {
        write_difference();
        std::cerr << service.logs();
        throw;
    }
    service.stop();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
