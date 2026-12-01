export module usage;
import utility;
import std;
import number;
import json;
import configuration;
import durability;
import records;
import content;
import constants;

export namespace usage {
inline auto now() -> std::int64_t { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
inline auto day_of(std::int64_t t) -> std::int64_t {
    auto q = t / 86400;
    return q - (t % 86400 < 0); // floor division without t - 86399, which overflows near INT64_MIN
}
inline auto month_start(std::int64_t day) -> std::int64_t {
    std::chrono::year_month_day ymd{std::chrono::sys_days{std::chrono::days{day}}};
    return std::chrono::sys_days{ymd.year() / ymd.month() / 1}.time_since_epoch().count();
}
inline auto date_of(std::int64_t day) -> std::string { return std::format("{:%F}", std::chrono::sys_days{std::chrono::days{day}}); }

struct build_event {
    std::int64_t at = 0;
    std::string project;
    std::string target{}, worker{};
    std::optional<std::string> worker_id{};
    bool ok = false;
    std::int32_t exit_code = -1;
    bool timed_out = false;
    double seconds = 0;
    std::uint64_t files = 0;
    std::uint64_t blobs_sent = 0;
    std::uint64_t bytes_sent = 0;
    std::string error{};
    std::string workspace_id{}, worldline{}, version{}, snapshot{}, operation{}, actor{};
    std::string error_code{};
    std::vector<semantic::artifact_receipt> artifact_receipts{};
};

using covered_files = std::map<std::string, std::string, std::less<>>;
using test_coverage = std::map<std::string, covered_files, std::less<>>;

struct covered_case {
    std::uint64_t revision;
    covered_files files;
};

struct coverage_index {
    std::string recipe;
    std::uint64_t revision = 0;
    std::map<std::string, covered_case, std::less<>> cases{};
};

// The run configurations a build of one configuration found, kept while its builders and tasks stay as they were.
struct discovered_runs {
    std::string profile;
    std::map<std::string, builds::run, std::less<>> runs{};
};

struct tool_event {
    std::int64_t at = 0;
    std::string project;
    std::string tool;
    bool error = false;
    double seconds = 0;
};

// A caller's observation is separate from the one execution shared by equal inputs.
struct call_event {
    std::int64_t at = 0;
    std::string project, configuration, operation, actor, worldline, version, snapshot, calculation{};
    std::string reuse = "executed", state = "cancelled", parameters{};
    double seconds = 0;
    builds::timings timings{};
};

// One line of the ledger. `seq` grows by one per event, so a reader resumes after the last one it has.
struct event {
    std::uint64_t seq = 0;
    std::optional<build_event> build{};
    std::optional<tool_event> tool{};
    std::optional<call_event> call{};
};

// Events after a cursor. `oldest` is the first event still kept; a reader whose cursor is older has missed what lies between.
struct page {
    std::vector<event> events{};
    std::uint64_t next = 0;
    std::uint64_t oldest = 0;
};

struct quota_exceeded : std::runtime_error, util::retained_exception {
    using std::runtime_error::runtime_error;
    auto retain() const noexcept -> std::exception_ptr override;
};
auto quota_exceeded::retain() const noexcept -> std::exception_ptr { return util::copy_current_exception(*this); }

struct day {
    std::string date;
    std::string project;
    std::uint32_t builds = 0;
    std::uint32_t failed_builds = 0;
    double build_seconds = 0;
    std::uint64_t bytes_synced = 0;
    std::uint32_t tool_calls = 0;
    std::uint32_t tool_errors = 0;
};

struct project_totals {
    std::uint64_t builds_ok = 0;
    std::uint64_t builds_failed = 0;
    std::uint64_t builds_not_run = 0;
    std::uint64_t builds_unknown = 0, builds_cancelled = 0;
    double build_seconds = 0;
    std::uint64_t bytes_synced = 0;
};
struct tool_totals {
    std::uint64_t calls = 0;
    std::uint64_t errors = 0;
};
struct totals {
    std::map<std::string, project_totals, std::less<>> projects;
    std::map<std::string, tool_totals, std::less<>> tools;
};

class ledger {
public:
    explicit ledger(std::filesystem::path dir, std::uint32_t keep_days = 32) : dir_(std::move(dir)), keep_days_(keep_days) {
        std::filesystem::create_directories(dir_);
        replay();
        writer_ = std::make_unique<durability::append_file>(log_path());
    }

    std::function<void()> changed;

    // The caller owns serialization; one durable append covers the queued event callbacks.
    template <class F> void batch(F f) {
        batching_ = true;
        try {
            f();
            flush();
            batching_ = false;
            if (changed)
                changed();
        } catch (...) {
            batching_ = false;
            throw;
        }
    }

    // Admits a build within the rate and time quotas; how many run at once is the backlog's to keep.
    auto admit_build(const std::string& project, const config::effective_limits& limits) -> std::uint64_t {
        if (auto n = builds_last_hour(project); n >= limits.builds_per_hour)
            throw quota_exceeded(std::format("{} builds of '{}' in the last hour (limit {})", n, project, limits.builds_per_hour));
        if (auto s = build_seconds_today(); s >= limits.build_seconds_per_day)
            throw quota_exceeded(std::format("{:.0f} build seconds used today (limit {})", s, limits.build_seconds_per_day));
        if (auto s = build_seconds_this_month(); s >= limits.build_seconds_per_month)
            throw quota_exceeded(std::format("{:.0f} build seconds used this month (limit {})", s, limits.build_seconds_per_month));
        auto ticket = next_ticket_++;
        running_.emplace(ticket, project);
        if (changed && !batching_)
            changed();
        return ticket;
    }

    void release(std::uint64_t ticket) {
        if (running_.erase(ticket) && changed)
            changed();
    }

    void record(std::uint64_t ticket, build_event e) {
        running_.erase(ticket);
        if (!e.at)
            e.at = now();
        append(event{.seq = next_seq_++, .build = e}, e.at);
        apply(e);
        if (changed && !batching_)
            changed();
    }

    void record(tool_event e) {
        if (!e.at)
            e.at = now();
        append(event{.seq = next_seq_++, .tool = e}, e.at);
        apply(e);
        if (changed && !batching_)
            changed();
    }

    void record(call_event e) {
        if (!e.at)
            e.at = now();
        append(event{.seq = next_seq_++, .call = e}, e.at);
        apply(e);
        if (changed && !batching_)
            changed();
    }

    void remember_coverage(const std::string& project, const std::string& configuration, const std::string& recipe, std::uint64_t revision,
                           test_coverage observations) {
        auto index = read_coverage(project, configuration);
        if (index.recipe != recipe) {
            if (index.revision > revision)
                return;
            index = {.recipe = recipe};
        }
        index.revision = std::max(index.revision, revision);
        for (auto& [name, files] : observations) {
            const auto existing = index.cases.find(name);
            if (existing == index.cases.end() || existing->second.revision <= revision)
                index.cases.insert_or_assign(name, covered_case{revision, std::move(files)});
        }
        const auto encoded = json::write(index);
        if (encoded.size() <= constants::semantic_object_bytes)
            durability::durable_write(record_path("coverage", project, configuration), encoded);
    }

    void remember_runs(const std::string& project, const std::string& configuration, discovered_runs found) {
        const auto encoded = json::write(found);
        if (encoded.size() <= constants::semantic_object_bytes)
            durability::durable_write(record_path("runs", project, configuration), encoded);
    }

    // The run configurations found for `profile`; none when the configuration changed since.
    auto runs(const std::string& project, const std::string& configuration, std::string_view profile) const -> std::map<std::string, builds::run, std::less<>> {
        auto found = read_record<discovered_runs>("runs", project, configuration);
        if (!found || found->profile != profile)
            return {};
        return std::move(found->runs);
    }

    auto running() const -> std::uint32_t { return static_cast<std::uint32_t>(running_.size()); }

    auto builds_last_hour(std::string_view project) const -> std::uint32_t {
        auto since = now() - 3600;
        std::uint32_t n = 0;
        for (auto it = builds_.rbegin(); it != builds_.rend() && it->at >= since; ++it)
            if (it->project == project && (it->error.empty() || it->error_code == "outcome_unknown" || it->error_code == "cancelled"))
                ++n;
        return n;
    }

    auto build_seconds_today() const -> double {
        auto today = day_of(now());
        double s = 0;
        for (auto& [key, d] : days_)
            if (key.first == today)
                s += d.build_seconds;
        return s;
    }

    auto build_seconds_this_month() const -> double {
        auto first = month_start(day_of(now()));
        double s = 0;
        for (auto& [key, d] : days_)
            if (key.first >= first)
                s += d.build_seconds;
        return s;
    }

    auto counters() const -> const totals& { return totals_; }

    auto recovery() const -> const std::optional<std::string>& { return recovery_; }

    auto days(std::uint32_t n, std::optional<std::string_view> project = {}) const -> std::vector<day> {
        auto first = day_of(now()) - static_cast<std::int64_t>(n) + 1;
        std::vector<day> out;
        for (auto& [key, d] : days_)
            if (key.first >= first && (!project || key.second == *project))
                out.push_back(d);
        return out;
    }

    auto builds(std::optional<std::string_view> project, std::size_t n) const -> std::vector<build_event> {
        std::vector<build_event> out;
        for (auto it = builds_.rbegin(); it != builds_.rend() && out.size() < n; ++it)
            if (!project || it->project == *project)
                out.push_back(*it);
        return out;
    }

    auto calls(std::optional<std::string_view> project, std::size_t n) const -> std::vector<call_event> {
        std::vector<call_event> out;
        for (auto it = calls_.rbegin(); it != calls_.rend() && out.size() < n; ++it)
            if ((!project || it->project == *project) && it->at >= now() - static_cast<std::int64_t>(keep_days_) * 86400)
                out.push_back(*it);
        return out;
    }

    // Up to `limit` events after `after`, read from the log where the first of them starts.
    auto events(std::uint64_t after, std::size_t limit) -> page {
        prune();
        page out{.next = after, .oldest = index_.empty() ? next_seq_ : index_.front().seq};
        auto first = std::ranges::upper_bound(index_, after, {}, &mark::seq);
        if (first == index_.end() || !limit)
            return out;
        std::ifstream in;
        std::uint64_t opened = std::numeric_limits<std::uint64_t>::max();
        for (auto it = first; it != index_.end() && out.events.size() < limit; ++it) {
            if (it->at < cutoff())
                continue;
            if (opened != it->segment) {
                in.close();
                in.clear();
                in.open(log_path(it->segment), std::ios::binary);
                opened = it->segment;
            }
            in.seekg(static_cast<std::streamoff>(it->offset));
            std::string line;
            if (!std::getline(in, line))
                throw std::runtime_error("cannot read usage event");
            auto e = json::read<event, json::defaults>(line);
            if (!e)
                throw std::runtime_error("unreadable usage event");
            out.next = e->seq;
            out.events.push_back(std::move(*e));
        }
        return out;
    }

private:
    // One record of a project's configuration, in a file named by its kind and a hash of both names.
    auto record_path(std::string_view kind, const std::string& project, const std::string& configuration) const -> std::filesystem::path {
        const auto id = content::hash_of(json::write(std::tie(project, configuration)));
        return dir_ / std::format("{}-{}.json", kind, id.str());
    }

    template <class Record>
    auto read_record(std::string_view kind, const std::string& project, const std::string& configuration) const -> std::optional<Record> {
        const auto path = record_path(kind, project, configuration);
        if (!std::filesystem::exists(path))
            return std::nullopt;
        std::string text;
        for (const auto part : durability::read_plain(path, constants::semantic_object_bytes))
            text.append(reinterpret_cast<const char*>(part.data()), part.size());
        auto record = json::read<Record>(text);
        if (!record)
            throw std::runtime_error(std::format("invalid recorded {}", kind));
        return std::move(*record);
    }

    auto read_coverage(const std::string& project, const std::string& configuration) const -> coverage_index {
        return read_record<coverage_index>("coverage", project, configuration).value_or(coverage_index{});
    }

    // Where each kept event starts in the log, in the order they were written; seq grows along it.
    struct mark {
        std::uint64_t seq = 0, offset = 0;
        std::int64_t at = 0;
        std::uint64_t segment = 0;
    };

    auto log_path(std::uint64_t segment = 0) const -> std::filesystem::path {
        return dir_ / (segment ? std::format("events-{:020}.jsonl", segment) : "events.jsonl");
    }
    auto cutoff() const -> std::int64_t { return now() - static_cast<std::int64_t>(keep_days_) * 86400; }
    void flush() {
        if (pending_.empty())
            return;
        writer_->append(pending_);
        pending_.clear();
    }
    void append(const event& e, std::int64_t at) {
        // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
        if (size_ && (size_ >= 16 * 1024 * 1024 || day_of(now()) != active_day_)) {
            flush();
            writer_.reset();
            auto segment = e.seq - 1;
            durability::durable_rename(log_path(), log_path(segment));
            for (auto& m : index_)
                if (!m.segment)
                    m.segment = segment;
            segments_[segment] = active_latest_;
            // Keep the sequence even if every archived event expires.
            auto marker = json::write(event{.seq = segment}) + '\n';
            durability::durable_write(log_path(), marker);
            size_ = marker.size();
            active_latest_ = 0;
            active_day_ = day_of(now());
            writer_ = std::make_unique<durability::append_file>(log_path());
            compact();
        }
        auto line = json::write(e) + '\n';
        pending_ += line;
        if (!batching_)
            flush();
        index_.push_back({e.seq, size_, at, 0});
        size_ += line.size();
        active_latest_ = std::max(active_latest_, at);
    }

    void prune() {
        auto oldest = cutoff();
        while (!index_.empty() && index_.front().at < oldest)
            index_.pop_front();
    }

    void compact() {
        prune();
        std::erase_if(index_, [&](const mark& m) { return m.at < cutoff(); });
        for (auto it = segments_.begin(); it != segments_.end();) {
            if (it->second >= cutoff()) {
                ++it;
                continue;
            }
            durability::durable_remove(log_path(it->first));
            it = segments_.erase(it);
        }
    }

    void replay() {
        std::vector<std::uint64_t> segments;
        for (auto& entry : std::filesystem::directory_iterator(dir_)) {
            auto name = entry.path().filename().string();
            if (!name.starts_with("events-") || !name.ends_with(".jsonl"))
                continue;
            auto number = std::string_view{name}.substr(7, name.size() - 13);
            if (const auto sequence = util::parse_number<std::uint64_t>(number); sequence && *sequence)
                segments.push_back(*sequence);
        }
        std::ranges::sort(segments);
        segments.push_back(0);
        for (auto segment : segments) {
            auto path = log_path(segment);
            std::ifstream in{path, std::ios::binary};
            if (!in) {
                if (std::filesystem::exists(path))
                    throw std::runtime_error(std::format("cannot read {}", path.string()));
                continue;
            }
            std::string repaired, original, line;
            std::uint64_t offset = 0;
            std::int64_t latest = 0;
            std::size_t bad = 0, torn = 0;
            while (std::getline(in, line)) {
                bool complete = !in.eof();
                original += line;
                if (complete)
                    original += '\n';
                auto e = json::read<event, json::defaults>(line);
                if (!complete || !e) {
                    (complete ? bad : torn)++;
                    continue;
                }
                next_seq_ = std::max(next_seq_, e->seq + 1);
                auto at = e->build ? e->build->at : e->tool ? e->tool->at : e->call ? e->call->at : 0;
                latest = std::max(latest, at);
                if (at >= cutoff()) {
                    if (e->build)
                        apply(*e->build);
                    if (e->tool)
                        apply(*e->tool);
                    if (e->call)
                        apply(*e->call);
                    index_.push_back({e->seq, offset, at, segment});
                }
                repaired += line + '\n';
                offset = repaired.size();
            }
            if (in.bad())
                throw std::runtime_error(std::format("cannot read {}", path.string()));
            in.close();
            if (bad || torn) {
                if (bad) {
                    auto evidence = path;
                    evidence += std::format(".corrupt-{}", now());
                    durability::durable_write(evidence, original);
                    recovery_ = std::format("{} unreadable lines in {}; original saved to {}", bad, path.string(), evidence.string());
                } else
                    recovery_ = std::format("dropped a torn last line in {}", path.string());
                durability::durable_write(path, repaired);
            }
            if (segment)
                segments_[segment] = latest;
            else {
                size_ = offset;
                active_latest_ = latest;
            }
        }
        active_day_ = active_latest_ ? day_of(active_latest_) : day_of(now());
        // Write the sequence before removing expired archives after a restart.
        if (!size_ && next_seq_ > 1) {
            auto marker = json::write(event{.seq = next_seq_ - 1}) + '\n';
            durability::durable_write(log_path(), marker);
            size_ = marker.size();
        }
        compact();
    }

    auto day_for(std::int64_t at, const std::string& project) -> day& {
        auto key = std::pair{day_of(at), project};
        auto [it, fresh] = days_.try_emplace(key);
        if (fresh) {
            it->second.date = date_of(key.first);
            it->second.project = project;
        }
        return it->second;
    }

    void apply(const build_event& e) {
        builds_.push_back(e);
        if (builds_.size() > max_builds_kept)
            builds_.pop_front();
        auto& d = day_for(e.at, e.project);
        ++d.builds;
        if (!e.ok)
            ++d.failed_builds;
        d.build_seconds += e.seconds;
        d.bytes_synced += e.bytes_sent;
        auto& t = totals_.projects[e.project];
        if (e.error_code == "outcome_unknown")
            ++t.builds_unknown;
        else if (e.error_code == "cancelled")
            ++t.builds_cancelled;
        else
            (e.ok ? t.builds_ok : !e.error.empty() ? t.builds_not_run : t.builds_failed) += 1;
        t.build_seconds += e.seconds;
        t.bytes_synced += e.bytes_sent;
    }

    void apply(const tool_event& e) {
        auto& d = day_for(e.at, e.project);
        ++d.tool_calls;
        if (e.error)
            ++d.tool_errors;
        auto& t = totals_.tools[e.tool];
        ++t.calls;
        if (e.error)
            ++t.errors;
    }

    void apply(const call_event& e) {
        calls_.push_back(e);
        if (calls_.size() > max_builds_kept)
            calls_.pop_front();
    }

    static constexpr std::size_t max_builds_kept = 10000;

    std::filesystem::path dir_;
    std::uint32_t keep_days_;
    std::optional<std::string> recovery_;
    std::deque<build_event> builds_;
    std::deque<call_event> calls_;
    std::map<std::pair<std::int64_t, std::string>, day> days_;
    std::map<std::uint64_t, std::string> running_;
    totals totals_;
    std::uint64_t next_ticket_ = 1;
    std::uint64_t next_seq_ = 1;
    std::deque<mark> index_;
    std::uint64_t size_ = 0;
    std::int64_t active_day_ = 0, active_latest_ = 0;
    std::map<std::uint64_t, std::int64_t> segments_;
    std::unique_ptr<durability::append_file> writer_;
    std::string pending_;
    bool batching_ = false;
};
} // namespace usage
