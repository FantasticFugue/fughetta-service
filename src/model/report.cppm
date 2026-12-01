export module report;
import std;
import json;
import xml;
export import provider;

// The report protocols a step can name. Each is a format its writers keep stable across their versions, so nothing here
// follows the text a tool prints for people.
export namespace builds {
// JUnit XML, as CTest (--output-junit), pytest (--junit-xml) and most test runners write it: test suites, nested or under
// a <testsuites> root, holding test cases; a case with a <failure> or an <error> failed, and a case with a <skipped> was
// not run. A case reported twice in one suite, as pytest does for a test that fails and then errors in teardown, is
// counted once.
template <> struct protocol<"junit"> {
    static auto read(std::string_view text) -> reading;
};
static_assert(parses<protocol<"junit">>);

// Bazel's Build Event Protocol as JSON lines (--build_event_json_file): the testSummary event of every test target.
template <> struct protocol<"bep"> {
    static auto read(std::string_view text) -> reading;
};
static_assert(parses<protocol<"bep">>);

template <> struct protocol<"libtest"> {
    static auto read(std::string_view text) -> reading;
};
static_assert(parses<protocol<"libtest">>);

template <> struct protocol<"lcov"> {
    static auto read(std::string_view text) -> reading;
};
static_assert(parses<protocol<"lcov">>);

// GitLab Code Quality JSON, as ruff and ty write it (--output-format gitlab): an array of issues, each with a description,
// a severity and a location. info stays info, minor is a warning and the rest are errors.
template <> struct protocol<"codequality"> {
    static auto read(std::string_view text) -> reading;
};
static_assert(parses<protocol<"codequality">>);

// SARIF 2.1.0, as GCC (-fdiagnostics-add-output=sarif), Clang and MSVC (/experimental:log) write it: the results of every
// run, each with a level, a message and a physical location whose URI is absolute or resolved against the run's base URIs.
// error stays error, warning stays warning and the rest are notes.
template <> struct protocol<"sarif"> {
    static auto read(std::string_view text) -> reading;
};
static_assert(parses<protocol<"sarif">>);

// CTest's test list as JSON (--show-only=json-v1): every test it would run is a test suite a run configuration can start.
template <> struct protocol<"ctest"> {
    static auto read(std::string_view text) -> reading;
};
static_assert(parses<protocol<"ctest">>);

// One file of a CMake File API reply (codemodel-v2): a target file of an executable names it and its artifact, relative to
// the build directory; the index, the codemodel and the other targets list nothing.
template <> struct protocol<"cmake_codemodel"> {
    static auto read(std::string_view text) -> reading;
};
static_assert(parses<protocol<"cmake_codemodel">>);
} // namespace builds

namespace {
struct junit_failure {
    xml::attribute<std::optional<std::string>, "message"> message;
    xml::text body;
};
struct junit_case {
    xml::attribute<std::optional<std::string>, "name"> name;
    xml::attribute<std::optional<std::string>, "classname"> classname;
    xml::elements<junit_failure, "failure"> failure;
    xml::elements<junit_failure, "error"> error;
    xml::elements<std::string, "skipped"> skipped;
};
struct junit_suite {
    xml::attribute<std::optional<std::string>, "name"> name;
    xml::elements<junit_suite, "testsuite"> suites;
    xml::elements<junit_case, "testcase"> cases;
};

struct summary_id {
    std::string label;
};
struct event_id {
    json::named<"testSummary", std::optional<summary_id>> summary;
};
struct summary {
    json::named<"overallStatus", std::string> status;
};
struct event {
    event_id id;
    json::named<"testSummary", std::optional<summary>> summary;
};

struct position {
    std::uint32_t line = 0;
    std::uint32_t column = 0;
};
struct span {
    position begin;
};
struct line_span {
    std::uint32_t begin = 0;
};
struct place {
    std::string path;
    std::optional<span> positions;
    std::optional<line_span> lines;
};
struct issue {
    std::string description;
    std::string check_name;
    std::string severity;
    place location;
};

// What the cases of one report came to. They are keyed by the path of suites around them, so same-named cases of
// different suites stay apart.
struct junit_outcome {
    std::set<std::string, std::less<>> seen;
    std::map<std::string, std::string, std::less<>> failed, skipped;
    std::map<std::string, std::string, std::less<>> details;
};

// What a failure says: its message and the last lines of its body, where runners put the assertion and its location.
auto failure_detail(const junit_failure& f) -> std::string {
    constexpr std::size_t lines = 6, max_bytes = 800;
    std::string out = f.message.value.value_or("");
    std::string_view body = f.body.value;
    while (!body.empty() && std::isspace(static_cast<unsigned char>(body.back())))
        body.remove_suffix(1);
    auto start = body.size();
    for (std::size_t n = 0; n < lines && start > 0; ++n) {
        const auto newline = body.rfind('\n', start - 1);
        start = newline == std::string_view::npos ? 0 : newline;
    }
    auto tail = body.substr(start);
    while (!tail.empty() && std::isspace(static_cast<unsigned char>(tail.front())))
        tail.remove_prefix(1);
    if (!tail.empty() && tail != out)
        out += (out.empty() ? "" : "\n") + std::string{tail};
    if (out.size() > max_bytes)
        out.resize(max_bytes);
    return out;
}

void walk(const junit_suite& suite, const std::string& path, junit_outcome& out) {
    auto here = path + suite.name.value.value_or("") + '\0';
    for (auto& inner : suite.suites.value)
        walk(inner, here, out);
    for (auto& c : suite.cases.value) {
        auto name = c.name.value.value_or("");
        if (c.classname.value && !c.classname.value->empty() && *c.classname.value != name)
            name = *c.classname.value + "." + name;
        auto key = here + name;
        out.seen.insert(key);
        // Reporters name one case in several testcase nodes; the failure stands over a skip whatever order they arrive in.
        if (!c.failure.value.empty() || !c.error.value.empty()) {
            out.skipped.erase(key);
            if (!out.details.contains(name)) {
                const auto& first = c.failure.value.empty() ? c.error.value.front() : c.failure.value.front();
                if (auto detail = failure_detail(first); !detail.empty())
                    out.details.emplace(name, std::move(detail));
            }
            out.failed.emplace(std::move(key), std::move(name));
        } else if (!c.skipped.value.empty()) {
            if (!out.failed.contains(key))
                out.skipped.emplace(std::move(key), std::move(name));
        }
    }
}
} // namespace

namespace builds {
auto protocol<"lcov">::read(std::string_view text) -> reading {
    reading out;
    std::string_view test, source;
    bool hit = false;
    for (const auto part : text | std::views::split('\n')) {
        std::string_view line{part.begin(), part.end()};
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        if (line.starts_with("TN:")) {
            if (!source.empty())
                throw std::invalid_argument("LCOV test name inside a source record");
            test = line.substr(3);
        } else if (line.starts_with("SF:")) {
            if (!source.empty() || line.size() == 3)
                throw std::invalid_argument("invalid LCOV source record");
            source = line.substr(3);
        } else if (line.starts_with("DA:")) {
            if (source.empty())
                throw std::invalid_argument("LCOV line count outside a source record");
            const auto row = line.substr(3);
            const auto comma = row.find(',');
            if (comma == row.npos)
                throw std::invalid_argument("invalid LCOV line count");
            auto count = row.substr(comma + 1);
            count = count.substr(0, count.find(','));
            std::uint64_t executions = 0;
            const auto end = count.data() + count.size();
            const auto numeric = std::from_chars(count.data(), end, executions);
            if (numeric.ec != std::errc{} || numeric.ptr != end) // NOLINT(bugprone-invalid-enum-default-initialization)
                throw std::invalid_argument("invalid LCOV execution count");
            hit |= executions > 0;
        } else if (line == "end_of_record") {
            if (source.empty())
                throw std::invalid_argument("LCOV source record terminator without a source");
            if (!test.empty()) {
                auto& paths = out.coverage[std::string{test}];
                if (hit)
                    paths.emplace(source);
            }
            test = {};
            source = {};
            hit = false;
        }
    }
    if (!source.empty())
        throw std::invalid_argument("unterminated LCOV source record");
    return out;
}

auto protocol<"junit">::read(std::string_view text) -> reading {
    const auto suite = xml::read<junit_suite, "testsuite", "testsuites">(text);
    junit_outcome outcome;
    walk(suite, {}, outcome);
    tally tests{.total = static_cast<std::uint32_t>(outcome.seen.size()),
                .failed = static_cast<std::uint32_t>(outcome.failed.size()),
                .skipped = static_cast<std::uint32_t>(outcome.skipped.size())};
    for (auto& [key, name] : outcome.failed)
        tests.failed_tests.push_back(name);
    for (auto& [key, name] : outcome.skipped)
        tests.skipped_tests.push_back(name);
    tests.failure_details = std::move(outcome.details);
    return {.tests = std::move(tests)};
}

auto protocol<"bep">::read(std::string_view text) -> reading {
    tally tests;
    for (auto part : text | std::views::split('\n')) {
        std::string_view line{part.begin(), part.end()};
        if (line.find_first_not_of(" \t\r") == std::string_view::npos)
            continue;
        auto e = json::read<event, json::defaults>(line);
        if (!e)
            throw std::runtime_error(e.error().what());
        if (!e->summary.get() || !e->id.summary.get())
            continue;
        ++tests.total;
        // An absent status is NO_STATUS, which proto3 leaves out of JSON.
        auto& status = e->summary.get()->status.get();
        if (status != "PASSED" && status != "FLAKY") {
            ++tests.failed;
            tests.failed_tests.push_back(e->id.summary.get()->label);
        }
    }
    return {.tests = std::move(tests)};
}

auto protocol<"libtest">::read(std::string_view text) -> reading {
    struct test_event {
        std::string type, event, name;
    };
    reading result;
    for (const auto part : text | std::views::split('\n')) {
        const std::string_view line{part.begin(), part.end()};
        if (!line.starts_with('{'))
            continue;
        auto row = json::read<test_event, json::defaults>(line);
        if (!row)
            continue;
        if (row->type == "suite" && row->event == "started" && !result.tests)
            result.tests.emplace();
        if (row->type != "test" || row->name.empty() || (row->event != "ok" && row->event != "failed" && row->event != "ignored"))
            continue;
        if (!result.tests)
            result.tests.emplace();
        auto& tests = *result.tests;
        ++tests.total;
        if (row->event == "failed") {
            ++tests.failed;
            tests.failed_tests.push_back(std::move(row->name));
        } else if (row->event == "ignored") {
            ++tests.skipped;
            tests.skipped_tests.push_back(std::move(row->name));
        }
    }
    return result;
}

namespace {
struct ctest_test {
    std::string name;
};
struct ctest_info {
    std::string kind;
    std::vector<ctest_test> tests{};
};
struct cmake_artifact {
    std::string path;
};
struct cmake_target {
    std::string name, type;
    std::vector<cmake_artifact> artifacts{};
};
} // namespace

auto protocol<"ctest">::read(std::string_view text) -> reading {
    auto info = json::read<ctest_info, json::defaults>(text);
    if (!info)
        throw std::runtime_error(info.error().what());
    if (info->kind != "ctestInfo")
        throw std::runtime_error("not a CTest test list");
    reading out{.runnables = std::vector<runnable>{}};
    for (auto& test : info->tests)
        out.runnables->push_back({.kind = runnable_kind::test_suite, .name = std::move(test.name)});
    return out;
}

auto protocol<"cmake_codemodel">::read(std::string_view text) -> reading {
    reading out{.runnables = std::vector<runnable>{}};
    auto target = json::read<cmake_target, json::defaults>(text);
    if (target && target->type == "EXECUTABLE" && !target->name.empty() && !target->artifacts.empty())
        out.runnables->push_back({.kind = runnable_kind::executable, .name = std::move(target->name), .path = std::move(target->artifacts.front().path)});
    return out;
}

namespace {
struct sarif_text {
    std::string text{};
};
struct sarif_artifact {
    std::string uri{};
    std::optional<std::string> uriBaseId{};
};
struct sarif_region {
    std::uint32_t startLine = 0;
    std::uint32_t startColumn = 0;
};
struct sarif_physical {
    std::optional<sarif_artifact> artifactLocation{};
    std::optional<sarif_region> region{};
};
struct sarif_location {
    std::optional<sarif_physical> physicalLocation{};
};
struct sarif_result {
    std::string level{};
    std::string ruleId{};
    sarif_text message{};
    std::vector<sarif_location> locations{};
};
struct sarif_base {
    std::string uri{};
};
struct sarif_run {
    std::map<std::string, sarif_base, std::less<>> originalUriBaseIds{};
    std::vector<sarif_result> results{};
};
struct sarif_log {
    std::vector<sarif_run> runs{};
};

// A file URI's path, with its percent escapes decoded; a relative reference is a path as it stands.
auto uri_path(std::string_view uri) -> std::string {
    if (uri.starts_with("file://")) {
        uri.remove_prefix(7);
        // file:///home/... and file://localhost/home/... name the same path; a Windows drive follows a slash.
        uri.remove_prefix(std::min(uri.find('/'), uri.size()));
        if (uri.size() > 2 && uri[2] == ':')
            uri.remove_prefix(1);
    }
    std::string out;
    for (std::size_t i = 0; i < uri.size(); ++i) {
        auto hex = [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; };
        if (uri[i] == '%' && i + 2 < uri.size() && hex(uri[i + 1]) && hex(uri[i + 2])) {
            out += static_cast<char>(std::stoi(std::string{uri.substr(i + 1, 2)}, nullptr, 16));
            i += 2;
        } else
            out += uri[i];
    }
    return out;
}
} // namespace

auto protocol<"sarif">::read(std::string_view text) -> reading {
    auto log = json::read<sarif_log, json::defaults>(text);
    if (!log)
        throw std::runtime_error(log.error().what());
    reading out;
    for (auto& run : log->runs)
        for (auto& r : run.results) {
            finding found{.severity = r.level == "error" || r.level == "warning" ? r.level : "note", .message = std::move(r.message.text)};
            if (found.message.empty())
                found.message = r.ruleId;
            if (!r.locations.empty() && r.locations.front().physicalLocation) {
                auto& at = *r.locations.front().physicalLocation;
                if (at.artifactLocation) {
                    std::filesystem::path file{uri_path(at.artifactLocation->uri)};
                    if (at.artifactLocation->uriBaseId && !file.is_absolute())
                        if (auto base = run.originalUriBaseIds.find(*at.artifactLocation->uriBaseId); base != run.originalUriBaseIds.end())
                            file = std::filesystem::path{uri_path(base->second.uri)} / file;
                    found.file = file.generic_string();
                }
                if (at.region) {
                    found.line = at.region->startLine;
                    found.column = at.region->startColumn;
                }
            }
            out.diagnostics.push_back(std::move(found));
        }
    return out;
}

auto protocol<"codequality">::read(std::string_view text) -> reading {
    auto issues = json::read<std::vector<issue>, json::defaults>(text);
    if (!issues)
        throw std::runtime_error(issues.error().what());
    reading out;
    for (auto& i : *issues) {
        auto& at = i.location;
        out.diagnostics.push_back({.file = at.path,
                                   .line = at.positions ? at.positions->begin.line
                                           : at.lines   ? at.lines->begin
                                                        : 0u,
                                   .column = at.positions ? at.positions->begin.column : 0u,
                                   .severity = i.severity == "info"    ? "info"
                                               : i.severity == "minor" ? "warning"
                                                                       : "error",
                                   .message = i.description.empty() ? i.check_name : i.description});
    }
    return out;
}
} // namespace builds
