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

namespace {
using json::array;
using json::object;
using json::value;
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
        const auto files = fixture->to_object().value();
        if (files.empty())
            return;
        auto initial = test::decode<value>(test::tool(port_, "source_read", R"({"project":"app"})"));
        array changes;
        for (const auto& [path, file] : files)
            changes.emplace_back(object{{"kind", "create"}, {"path", std::string{prefix} + path}, {"text", test::slurp(directory / string(file))}});
        auto seeded = test::decode<value>(test::tool(port_, "source_edit",
                                                     json::write(object{{"project", "app"},
                                                                        {"operation_id", std::string{prefix} + "fixture-seed"},
                                                                        {"observed", field(initial, "version")},
                                                                        {"changes", std::move(changes)}})));
        if (auto session = property(seeded, "handle"); session && !string(*session).empty())
            test::tool(port_, "scope", json::write(object{{"project", "app"}, {"action", "close"}, {"reason", "completed"}, {"handle", *session}}));
    }

    auto root() const -> std::string { return root_.dir.string(); }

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
    }

public:
    transcript(workspace& service, const std::vector<value>& trace, const replay_tokenizer& tokenizer, std::string prefix, std::ostream* candidate)
        : service_(service), trace_(trace), tokenizer_(tokenizer), budget_(field(trace.front(), "budget")), prefix_(std::move(prefix)), candidate_(candidate) {
        test::require(string(budget_, "tokenizer") == "o200k_base", "unknown tokenizer");
    }

    auto run(const std::filesystem::path& scenario, bool idle) -> std::size_t {
        try {
            if (candidate_)
                *candidate_ << json::write(trace_.front()) << '\n';
            while (cursor_ < trace_.size())
                send(idle);
            test::require(std::cmp_less_equal(total_, field(budget_, "total").to_int64().value()), std::format("task counted {} tokens", total_));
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

auto agent_context_total(const std::filesystem::path& run, const value& manifest) -> object {
    auto trace = rows(run);
    test::require(trace.size() >= 3, "Agent transcript needs a run header, usage and completion result");
    for (auto name : {"model", "task", "completion_condition"})
        equal(field(manifest, name), field(trace.front(), name), "/" + std::string{name});
    std::uint64_t total = 0;
    for (std::size_t i = 1; i < trace.size() - 1; ++i) {
        const auto tokens = json::from_value<std::uint64_t>(field(trace[i], "input_tokens"));
        test::require(tokens && *tokens <= std::numeric_limits<std::uint64_t>::max() - total, "invalid provider input token count");
        total += *tokens;
    }
    const auto complete = field(trace.back(), "completed").to_bool();
    test::require(bool(complete), "Agent transcript needs the completion outcome");
    return {{"completed", *complete}, {"context_input_tokens", total}};
}

void compare_agents(const std::filesystem::path& directory) {
    const auto manifest = test::decode<value>(test::slurp(directory / "experiment.json"));
    auto basic = agent_context_total(directory / "basic.jsonl", manifest);
    auto fughetta = agent_context_total(directory / "fughetta.jsonl", manifest);
    object report{{"experiment", manifest}, {"basic", basic}, {"fughetta", fughetta}};
    const auto basic_result = value{std::move(basic)}, fughetta_result = value{std::move(fughetta)};
    if (field(basic_result, "completed") == value{true} && field(fughetta_result, "completed") == value{true}) {
        const auto before = json::from_value<double>(field(basic_result, "context_input_tokens")).value();
        const auto after = json::from_value<double>(field(fughetta_result, "context_input_tokens")).value();
        if (before > 0)
            report["context_reduction"] = (before - after) / before;
    }
    std::cout << json::write(report) << '\n';
}

void record(workspace& service, const value& scenario, std::istream& input) {
    std::cout << json::write(scenario) << '\n' << std::flush;
    for (std::string line; std::getline(input, line);) {
        auto sent = test::decode<value>(line);
        std::cout << json::write(sent) << '\n' << std::flush;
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
    test::require(argc >= 2, "usage: mcp-replay-test <scenario> [record|candidate|experiment|tokens|soak-close|soak-idle]");
    const std::filesystem::path directory{argv[1]};
    auto mode = argc >= 3 ? std::string_view{argv[2]} : std::string_view{};
    const auto tokenizer_root = std::filesystem::path{REPLAY_ROOT} / "tokenizers";
    if (mode == "experiment") {
        compare_agents(directory);
        return 0;
    }
    if (mode == "tokens") {
        replay_tokenizer tokenizer{tokenizer_root / "o200k_base.tiktoken"};
        for (const auto& row : rows(tokenizer_root / "o200k_base-samples.jsonl"))
            equal(field(row, "count"), static_cast<std::int64_t>(tokenizer.count(string(row, "text"))), "/count");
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
        replay(service, trace, tokenizer, directory, false, {}, candidate.is_open() ? &candidate : nullptr);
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
