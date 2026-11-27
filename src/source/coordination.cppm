module;
#include <sqlite3.h>
module engine;
import :state;
import std;
import constants;
import mnemonic;
import content;
import codec;
import kernel;
import durability;
import archive;
import json;
import nodestore;
import syntax;
import utility;

namespace nodes {
using namespace persistence;

auto source_edit_error::retain() const noexcept -> std::exception_ptr { return util::copy_current_exception(*this); }

auto local_node::impl::coordination(std::string_view name) -> std::optional<value> {
    statement q{*db, "SELECT data FROM metadata WHERE name=?1"};
    q.text(1, name);
    if (!q.next())
        return {};
    return codec::decode(q.data(0));
}

auto local_node::impl::clock_now() -> std::uint64_t {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
// Coordination tables keep their typed records as JSON.
template <class T> static auto read_records(database& db, std::string_view name) -> std::vector<T> {
    statement q{db, "SELECT data FROM metadata WHERE name=?1"};
    q.text(1, name);
    if (!q.next())
        return {};
    auto records = json::read<std::vector<T>>(q.data(0));
    if (!records)
        fail(nodes::code::storage_failure, std::string{name} + " is unreadable");
    return std::move(*records);
}

auto local_node::impl::applied(const std::string& event, const std::vector<std::string>& heads) -> bool {
    if (!source.includes(heads, event))
        return false;
    const auto effects = source.effect_ids(event);
    return std::ranges::any_of(effects, [&](const auto& effect) {
        try {
            return source.active(heads, effect);
        } catch (const error& e) {
            if (e.code != nodes::code::source_conflict)
                throw;
            return true;
        }
    });
}

auto local_node::impl::lock_active(const lock_record& record, const std::vector<std::string>& heads) -> bool {
    return record.pending.empty() || std::ranges::any_of(record.pending, [&](const auto& event) { return applied(event, heads); });
}

auto local_node::impl::scope_locks(std::optional<std::reference_wrapper<const std::vector<std::string>>> before) -> std::vector<lock_record> {
    auto locks = read_records<lock_record>(*db, "scope_locks");
    if (std::ranges::any_of(locks, [](const auto& record) { return !record.pending.empty(); }))
        ensure_kernel();
    std::erase_if(locks, [&](const auto& record) {
        if (!before && !head)
            return !record.pending.empty();
        const auto& frontier = before ? before->get() : *head;
        return !lock_active(record, frontier);
    });
    return locks;
}

void local_node::impl::save_locks(const std::vector<lock_record>& locks) {
    // Retain the anchors of reverted contributions so redo restores their write set.
    auto dormant = read_records<lock_record>(*db, "scope_locks");
    if (std::ranges::any_of(dormant, [](const auto& record) { return !record.pending.empty(); }))
        ensure_kernel();
    std::erase_if(dormant, [&](const auto& record) { return !head || lock_active(record, *head); });
    dormant.insert(dormant.end(), locks.begin(), locks.end());
    metadata("scope_locks", json::write(dormant));
}

auto local_node::impl::sessions() -> std::vector<session_record> {
    auto records = read_records<session_record>(*db, "sessions");
    // A session used by reads since its last write is as recent as that use.
    for (auto& r : records)
        if (auto found = seen.find(r.id); found != seen.end())
            r.touched = std::max(r.touched, found->second);
    return records;
}

void local_node::impl::save_sessions(const std::vector<session_record>& live) { metadata("sessions", json::write(live)); }

template <class Live> static auto find_session(Live& live, std::string_view id) { return std::ranges::find(live, id, &session_record::id); }

// A session a call names, or a refusal naming the open session closest to it.
template <class Live> static auto named_session(Live& live, const std::string& id) -> decltype(*live.begin()) {
    auto found = find_session(live, id);
    if (found != live.end())
        return *found;
    auto near = mnemonic::nearest(id, live | std::views::transform(&session_record::id));
    fail("session_not_found", "no open session " + id + (near ? "; did you mean " + *near + "?" : "; it was closed or went idle. Open another handle."));
}

static void check_parent(const session_record& session, std::string_view parent) {
    if (!parent.empty() && parent != session.parent)
        fail("context_mismatch", "the supplied parent does not match the registered parent of session " + session.id);
}

static auto parent_name(const session_record& session) -> std::optional<std::string> {
    return session.parent.empty() ? std::nullopt : std::optional{session.parent};
}

auto local_node::impl::session_parent(std::string_view session) -> std::optional<std::string> {
    if (session.empty())
        return std::nullopt;
    const auto saved = coordination("session-name:" + std::string{session});
    if (!saved)
        return std::nullopt;
    const auto& fields = saved->object();
    const auto parent = fields.find("parent");
    if (parent == fields.end() || parent->second.text().empty())
        return std::nullopt;
    return parent->second.text();
}

auto local_node::impl::can_claim(const lock_record& lock, const std::vector<session_record>& live, std::string_view session) -> bool {
    if (lock.session == session)
        return true;
    if (!lock.pending.empty() || session.empty())
        return false;
    auto member = find_session(live, session);
    if (member == live.end())
        return false;
    for (auto ancestor = member->parent; !ancestor.empty();) {
        if (ancestor == lock.session)
            return true;
        if (auto open = find_session(live, ancestor); open != live.end())
            ancestor = open->parent;
        else
            ancestor = session_parent(ancestor).value_or("");
    }
    return false;
}

void local_node::impl::forget_sessions(const std::set<std::string, std::less<>>& ended) {
    statement forget{*db, "DELETE FROM session_observations WHERE session=?1"};
    for (const auto& id : ended) {
        forget.text(1, id);
        forget.next();
        forget.reset();
        seen.erase(id);
    }
}

static auto holds_locks(const std::vector<lock_record>& locks, std::string_view session) -> bool {
    return std::ranges::contains(locks, session, &lock_record::session);
}

void local_node::impl::expire_sessions() {
    const auto now = clock_now();
    auto expired = [now](const session_record& session) { return session.touched && now >= session.touched && now - session.touched >= session.idle; };
    if (std::ranges::none_of(sessions(), expired))
        return;
    // Commit expiration before serving the next request, even if that request itself is refused.
    transaction tx{*db};
    refresh_external();
    auto live = sessions();
    std::set<std::string, std::less<>> expired_sessions;
    for (auto& session : live)
        if (expired(session)) {
            expired_sessions.insert(session.id);
            session.touched = 0;
        }
    if (expired_sessions.empty())
        return;
    // Like close, expiry releases explicit reservations; scopes held by contributions stay with their writes.
    auto locks = read_records<lock_record>(*db, "scope_locks");
    if (std::erase_if(locks, [&](const auto& lock) { return lock.pending.empty() && expired_sessions.contains(lock.session); }) != 0)
        metadata("scope_locks", json::write(locks));
    std::erase_if(live, [&](const auto& member) { return !member.touched && !holds_locks(locks, member.id); });
    forget_sessions(expired_sessions);
    save_sessions(live);
    tx.commit();
}

auto local_node::impl::open_session(std::vector<session_record>& live, const std::vector<lock_record>& locks, const node_request& in) -> std::string {
    if (!in.parent.empty())
        (void)named_session(live, in.parent);
    // A session opened for an operation is the same session when that operation is retried.
    auto operation_key = "session-operation:" + in.operation;
    if (!in.operation.empty())
        if (auto previous = coordination(operation_key)) {
            auto id = previous->at("id").text();
            if (auto found = find_session(live, id); found != live.end()) {
                check_parent(*found, in.parent);
                return id;
            }
        }
    if (std::cmp_greater_equal(std::ranges::count_if(live, &session_record::touched), constants::session_limit)) {
        // A caller that never carries its session back opens one per write; the stalest session holding nothing
        // makes room before any holder is refused.
        auto stalest = live.end();
        for (auto it = live.begin(); it != live.end(); ++it)
            if (it->touched && it->id != in.parent && !holds_locks(locks, it->id) && (stalest == live.end() || it->touched < stalest->touched))
                stalest = it;
        if (stalest == live.end())
            fail(nodes::code::resource_limit, "too many open sessions; close finished ones with scope(action=close)");
        close_members(live, locks, {stalest->id}, "evicted");
    }
    // A name is never issued twice: receipts are found again by session name and operation number.
    auto seed = in.operation.empty() ? hex(random_bytes(32)) : in.operation;
    std::string id;
    for (std::uint64_t attempt = 0;; ++attempt) {
        id = mnemonic::phrase(content::hash_of(seed + ":session:" + std::to_string(attempt)).str());
        if (!coordination("session-name:" + id) && find_session(live, id) == live.end())
            break;
    }
    metadata("session-name:" + id, codec::encode(value::map{{"parent", in.parent}}));
    live.push_back(
        {.id = id, .note = in.note, .parent = in.parent, .touched = clock_now(), .idle = in.session_idle ? in.session_idle : constants::session_idle_seconds});
    if (!in.operation.empty())
        metadata(operation_key, codec::encode(value::map{{"id", id}}));
    return id;
}

auto local_node::impl::writing_session(const node_request& in) -> std::string {
    auto live = sessions();
    if (!in.session.empty()) {
        auto found = find_session(live, in.session);
        if (found == live.end())
            fail("session_not_found", "no open session " + in.session + "; it was closed or went idle. Open another handle.");
        check_parent(*found, in.parent);
        found->touched = clock_now();
        save_sessions(live);
        return in.session;
    }
    auto id = open_session(live, scope_locks(), in);
    save_sessions(live);
    return id;
}

// Project two anchor characters into the file. With `inclusive`, the anchors are the range's own first and last
// characters, so text inserted outside never joins it; otherwise they surround it.
static auto anchored(const anchor_pair& anchors, const source_file& file, bool inclusive) -> std::optional<semantic::place> {
    const auto& [left, right] = anchors;
    if (inclusive) {
        auto first = file.position(left), last = file.position(right);
        if (!first || !last || *first > *last)
            return {};
        return semantic::place{file.path, *first, *last + 1};
    }
    auto begin = left.run.empty() ? std::optional<std::uint64_t>{0} : file.position(left);
    auto end = right.run.empty() ? std::optional<std::uint64_t>{file.size()} : file.position(right);
    if (!begin || !end)
        return {};
    if (!left.run.empty())
        ++*begin;
    if (*begin > *end)
        return {};
    return semantic::place{file.path, *begin, *end};
}
static auto anchored(const lock_record& lock, const source_file& file) -> std::optional<semantic::place> {
    return anchored(lock.anchors, file, lock.kind == lock_kind::body || lock.kind == lock_kind::container_skeleton);
}
static auto anchored(const scope_reference& reference, const source_file& file) -> std::optional<semantic::place> {
    return anchored(reference.anchors, file, reference.kind == reference_kind::body);
}
static auto range_anchors(const source_file& file, std::uint64_t begin, std::uint64_t end) -> anchor_pair {
    return {begin ? file.at(begin - 1) : element{}, end < file.size() ? file.at(end) : element{}};
}
static auto inner_anchors(const source_file& file, std::uint64_t begin, std::uint64_t end) -> anchor_pair { return {file.at(begin), file.at(end - 1)}; }

static auto text_lock_extent(const lock_record& lock, const source_file& file) -> lock_extent {
    std::vector<semantic::place> ranges;
    std::uint64_t offset = 0;
    for (const auto& visible : file.fragments) {
        for (const auto& span : lock.spans) {
            if (span.run != visible.run)
                continue;
            const auto begin = std::max(visible.first, span.first);
            const auto end = std::min(visible.first + visible.count, span.first + span.count);
            if (begin < end)
                ranges.push_back({file.path, offset + begin - visible.first, offset + end - visible.first});
        }
        offset += visible.count;
    }
    if (ranges.empty()) {
        auto gap = anchored(lock, file);
        if (!gap)
            return {{file.path}, {}};
        gap->end = gap->begin;
        return {*gap, {*gap}};
    }
    std::ranges::sort(ranges, {}, &semantic::place::begin);
    std::vector<semantic::place> joined;
    for (const auto& range : ranges)
        if (!joined.empty() && range.begin <= joined.back().end)
            joined.back().end = std::max(joined.back().end, range.end);
        else
            joined.push_back(range);
    auto extent = semantic::place{file.path, joined.front().begin, joined.back().end};
    return {std::move(extent), std::move(joined)};
}

static auto skeleton_ranges(const semantic::place& scope, std::vector<std::pair<std::uint64_t, std::uint64_t>> holes) -> std::vector<semantic::place> {
    std::ranges::sort(holes);
    std::vector<semantic::place> ranges;
    auto begin = scope.begin;
    for (const auto& [body_begin, body_end] : holes) {
        if (body_begin < scope.begin || body_end > scope.end)
            continue;
        if (begin < body_begin)
            ranges.push_back({scope.path, begin, body_begin});
        begin = std::max(begin, body_end);
    }
    if (begin < scope.end)
        ranges.push_back({scope.path, begin, scope.end});
    return ranges;
}

template <class T> using optional_ref = std::optional<std::reference_wrapper<const T>>;

static auto outline_key(const source_file& file) -> std::string { return file.path + '\n' + file.digest; }

// The outline of a text file in a language the syntax module parses, parsed once per call for each content.
static auto parsed_outline(const source_file& file, syntax_outlines& outlines) -> optional_ref<syntax::outline> {
    if (file.kind != "text" || !syntax::supports(file.path))
        return {};
    // The same bytes parse differently per language, and the path selects the grammar.
    auto [entry, inserted] = outlines.try_emplace(outline_key(file));
    if (inserted)
        entry->second = syntax::parsed_file{file.path, file.content()}.analyze(true);
    return std::cref(entry->second);
}

// Body edits keep the file's declarations: braces or comment delimiters inside a change can split, merge or hide them.
// Each declaration is compared by its text outside its body, so a changed signature counts even when names stay.
static auto same_declarations(const syntax::outline& before, std::string_view before_text, const syntax::outline& after, std::string_view after_text) -> bool {
    // A container such as a class holds its members' bodies; those bodies are left out of its text too.
    auto sorted = [](const syntax::outline& analysis) {
        auto bodies = analysis.bodies;
        std::ranges::sort(bodies);
        return bodies;
    };
    const auto before_bodies = sorted(before), after_bodies = sorted(after);
    // Outline offsets count Unicode scalars; starts maps each scalar offset to its UTF-8 byte offset.
    auto scalar_starts = [](std::string_view text) {
        std::vector<std::size_t> starts;
        for (std::size_t i = 0; i < text.size(); ++i)
            if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80)
                starts.push_back(i);
        starts.push_back(text.size());
        return starts;
    };
    const auto before_starts = scalar_starts(before_text), after_starts = scalar_starts(after_text);
    auto heading = [](const auto& bodies, const std::vector<std::size_t>& starts, const syntax::scope& scope, std::string_view text) {
        const auto byte = [&](std::uint64_t scalar) { return starts[std::min<std::uint64_t>(scalar, starts.size() - 1)]; };
        std::string kept;
        auto at = scope.begin;
        for (const auto& [first, last] : bodies) {
            if (first < at || last > scope.end)
                continue;
            kept.append(text.substr(byte(at), byte(first) - byte(at)));
            at = last;
        }
        if (at < scope.end)
            kept.append(text.substr(byte(at), byte(scope.end) - byte(at)));
        return kept;
    };
    return before.has_errors == after.has_errors && std::ranges::equal(before.scopes, after.scopes, [&](const auto& x, const auto& y) {
               return x.kind == y.kind && x.name == y.name &&
                      heading(before_bodies, before_starts, x, before_text) == heading(after_bodies, after_starts, y, after_text);
           });
}

auto local_node::impl::lock_range(const lock_record& lock, const source_state& state, syntax_outlines& outlines) -> std::optional<lock_extent> {
    if (lock.kind == lock_kind::entry)
        return lock_extent{.scope = {lock.path, 0, 0}};
    auto found = state.files.find(lock.file);
    if (found == state.files.end() || !found->second->present)
        return {};
    auto held = materialize(state, *found->second);
    const auto& file = held ? *held : *found->second;
    if (lock.kind == lock_kind::file)
        return lock_extent{.scope = {file.path, 0, file.kind == "text" ? file.size() : 0}};
    if (lock.kind == lock_kind::text)
        return text_lock_extent(lock, file);
    auto range = anchored(lock, file);
    if (range && lock.kind != lock_kind::container_skeleton)
        return lock_extent{*range, {*range}};
    const auto outline = parsed_outline(file, outlines);
    // When an anchor disappears, a unique syntax name can still locate the scope.
    if (!range && !lock.name.empty() && outline)
        for (const auto& scope : outline->get().scopes)
            if (scope.name == lock.name && scope.kind == lock.scope_kind) {
                if (range)
                    return {};
                if (lock.kind == lock_kind::body && !scope.body)
                    continue;
                const auto [begin, end] = lock.kind == lock_kind::body ? *scope.body : std::pair{scope.begin, scope.end};
                range = semantic::place{file.path, begin, end};
            }
    if (!range)
        return {};
    if (lock.kind != lock_kind::container_skeleton)
        return lock_extent{*range, {*range}};
    // Keep body holes visible through edits that leave the syntax tree temporarily incomplete.
    auto bodies = outline ? outline->get().bodies : std::vector<std::pair<std::uint64_t, std::uint64_t>>{};
    for (const auto& hole : lock.holes)
        if (auto place = anchored(hole, file, true))
            bodies.emplace_back(place->begin, place->end);
    return lock_extent{*range, skeleton_ranges(*range, std::move(bodies))};
}

// How a refused write names a lock: by its scope, the session holding it and what that session said it is for.
static auto locked_for(const lock_record& lock) -> std::string {
    const auto owner = lock.pending.empty() ? ", which is reserved by session " : ", which is occupied by active writes from session ";
    return lock.scope + owner + lock.session + (lock.note.empty() ? std::string{} : " (" + lock.note + ")");
}

auto local_node::impl::lock_reply(const lock_record& lock, const source_state& state, const std::string& current, syntax_outlines& outlines) -> scope_lock {
    auto range = lock_range(lock, state, outlines);
    const bool pieces = lock.kind == lock_kind::container_skeleton || lock.kind == lock_kind::text;
    return {.scope = lock.scope,
            .session = lock.session,
            .note = lock.note,
            .path = range ? range->scope.path : lock.path,
            .version = current,
            .begin = range ? range->scope.begin : 0,
            .end = range ? range->scope.end : 0,
            .valid = range.has_value(),
            .kind = lock.kind == lock_kind::file    ? "file"
                    : lock.kind != lock_kind::entry ? "scope"
                    : lock.prefix.value_or(false)   ? "prefix"
                                                    : "pending_path",
            .ranges = range && pieces ? std::optional{std::move(range->ranges)} : std::nullopt};
}

auto local_node::impl::scope_references() -> std::vector<scope_reference> {
    std::vector<scope_reference> records;
    const auto now = clock_now();
    try {
        const auto saved = coordination("scope_references");
        if (!saved)
            return records;
        for (const auto& record : saved->at("references").list()) {
            const auto kind = record.at("kind").text();
            reference_kind parsed_kind;
            if (kind == "scope")
                parsed_kind = reference_kind::scope;
            else if (kind == "body")
                parsed_kind = reference_kind::body;
            else if (kind == "ffi_boundary")
                parsed_kind = reference_kind::ffi_boundary;
            else
                fail(nodes::code::storage_failure, "unknown scope reference kind");
            scope_reference reference{.kind = parsed_kind,
                                      .version = record.at("version").text(),
                                      .configuration = record.at("configuration").text(),
                                      .environment = record.at("environment").text(),
                                      .scope = record.at("scope").text(),
                                      .scope_kind = record.at("scope_kind").text(),
                                      .path = record.at("path").text(),
                                      .file = record.at("file").text(),
                                      .begin = record.at("begin").number(),
                                      .end = record.at("end").number(),
                                      .anchors = {element::decode(record.at("left")), element::decode(record.at("right"))},
                                      .sealed = record.at("sealed").boolean(),
                                      .expires = record.at("expires").number()};
            if (reference.expires > now)
                records.push_back(std::move(reference));
        }
    } catch (const nodes::error& error) {
        fail(nodes::code::storage_failure, "scope_references is unreadable: " + std::string{error.what()});
    }
    return records;
}

// Where each scalar of UTF-8 text starts, and the scalar offset of each newline.
struct scalar_index {
    std::vector<std::size_t> bytes;
    std::vector<std::uint64_t> newlines;

    explicit scalar_index(std::string_view text) {
        for (std::size_t byte = 0; byte < text.size(); ++byte) {
            if ((static_cast<unsigned char>(text[byte]) & 0xc0) == 0x80)
                continue;
            if (text[byte] == '\n')
                newlines.push_back(bytes.size());
            bytes.push_back(byte);
        }
        bytes.push_back(text.size());
    }
    auto size() const -> std::uint64_t { return bytes.size() - 1; }
    // The byte where a scalar starts, or the text's size past its end.
    auto byte(std::uint64_t offset) const -> std::size_t { return bytes[std::min(offset, size())]; }
    // The 1-based line holding a scalar offset.
    auto line_of(std::uint64_t offset) const -> std::uint64_t {
        return static_cast<std::uint64_t>(std::ranges::lower_bound(newlines, offset) - newlines.begin()) + 1;
    }
    // The scalar range of a 1-based line without its newline.
    auto line(std::uint64_t number) const -> std::optional<std::pair<std::uint64_t, std::uint64_t>> {
        if (number == 0 || number > newlines.size() + 1)
            return {};
        return std::pair{number == 1 ? std::uint64_t{0} : newlines[number - 2] + 1, number <= newlines.size() ? newlines[number - 1] : size()};
    }
};

static auto line_of(std::string_view text, std::uint64_t offset) -> std::uint64_t { return scalar_index{text}.line_of(offset); }

// The scalar offsets of a 1-based line's first and last non-blank characters.
static auto line_span(std::string_view text, std::uint64_t number) -> std::optional<std::pair<std::uint64_t, std::uint64_t>> {
    const scalar_index index{text};
    auto range = index.line(number);
    if (!range)
        return {};
    auto blank = [&](std::uint64_t scalar) {
        const auto c = text[index.bytes[scalar]];
        return c == ' ' || c == '\t' || c == '\r';
    };
    auto [first, last] = *range;
    while (first < last && blank(first))
        ++first;
    while (last > first && blank(last - 1))
        --last;
    if (first == last)
        return {};
    return std::pair{first, last};
}

auto local_node::impl::register_scopes(const node_request& in) -> node_reply {
    transaction tx{*db};
    refresh_external();
    ensure_kernel();
    auto selected = selected_heads(in.revision);
    auto state = source.projection(selected);
    auto records = scope_references();
    if (in.analyzed_scopes.size() + in.body_ranges.size() + in.scope_hints.ffi_boundaries.size() > constants::scope_reference_limit)
        fail(nodes::code::resource_limit, "too many scope references in one batch");
    auto out = identity();
    out.worldline = in.worldline;
    out.version = version(selected);
    out.scopes = in.analyzed_scopes;
    if (in.declaration_ranges.size() > constants::scope_reference_limit)
        fail(nodes::code::resource_limit, "too many declaration anchors in one batch");
    for (const auto& [id, range] : in.declaration_ranges) {
        const auto& stub = state->path(range.path);
        auto held = materialize(*state, stub);
        const auto& file = held ? *held : stub;
        if (file.kind != "text" || range.begin >= range.end || range.end > file.size())
            fail(nodes::code::invalid_record, "analysis returned an invalid declaration range");
        auto element = file.at(range.begin);
        out.declaration_anchors.emplace(id, semantic::source_anchor{.file = file.id, .declaration = element.run + ":" + std::to_string(element.offset)});
    }
    // A reference keeps the characters around its range, so later
    // versions resolve it without analysis. Analyzing the same version
    // again refreshes its reference instead of adding another.
    std::unordered_map<std::string, scalar_index> indexes;
    auto refer = [&](reference_kind kind, const std::string& scope, std::string scope_kind, const semantic::place& range,
                     bool sealed = false) -> std::optional<std::string> {
        const auto& stub = state->path(range.path);
        auto held = materialize(*state, stub);
        const auto& file = held ? *held : stub;
        if (file.kind != "text" || range.begin >= range.end || range.end > file.size())
            fail(nodes::code::invalid_record, "analysis returned an invalid " + std::string{json::enum_spelling(kind)} + " range");
        auto anchors = kind == reference_kind::body ? inner_anchors(file, range.begin, range.end) : range_anchors(file, range.begin, range.end);
        auto same = std::ranges::find_if(records, [&](const scope_reference& r) {
            return r.kind == kind && r.version == out.version && r.file == file.id && r.scope == scope && r.anchors.left == anchors.left &&
                   r.anchors.right == anchors.right;
        });
        scope_reference record{.kind = kind,
                               .version = out.version,
                               .configuration = in.configuration,
                               .environment = in.environment,
                               .scope = scope,
                               .scope_kind = std::move(scope_kind),
                               .path = file.path,
                               .file = file.id,
                               .begin = range.begin,
                               .end = range.end,
                               .anchors = std::move(anchors),
                               .sealed = sealed || (same != records.end() && same->sealed),
                               .expires = clock_now() + constants::scope_reference_seconds};
        if (same == records.end())
            records.push_back(std::move(record));
        else
            *same = std::move(record);
        if (kind != reference_kind::scope)
            return std::nullopt;
        const auto& index = indexes.try_emplace(file.id, file.content()).first->second;
        return file.path + ":" + std::to_string(index.line_of(range.begin));
    };
    for (auto& scope : out.scopes)
        if (scope.location.source)
            scope.reference = refer(reference_kind::scope, scope.id, std::string{scope.kind.name()}, *scope.location.source);
    for (const auto& [symbol, range] : in.body_ranges)
        refer(reference_kind::body, symbol, "", range, in.scope_hints.sealed_bodies.contains(symbol));
    for (const auto& [symbol, range] : in.scope_hints.ffi_boundaries)
        refer(reference_kind::ffi_boundary, symbol, "", range);
    // Registration also happens silently on reads, so the table drops
    // the references that would expire first instead of refusing one.
    if (records.size() > constants::scope_reference_limit) {
        std::ranges::stable_sort(records, {}, &scope_reference::expires);
        records.erase(records.begin(), records.end() - static_cast<std::ptrdiff_t>(constants::scope_reference_limit));
    }
    value::array stored;
    stored.reserve(records.size());
    for (const auto& record : records)
        stored.emplace_back(value::map{{"kind", std::string{json::enum_spelling(record.kind)}},
                                       {"version", record.version},
                                       {"configuration", record.configuration},
                                       {"environment", record.environment},
                                       {"scope", record.scope},
                                       {"scope_kind", record.scope_kind},
                                       {"path", record.path},
                                       {"file", record.file},
                                       {"begin", record.begin},
                                       {"end", record.end},
                                       {"left", record.anchors.left.encoded()},
                                       {"right", record.anchors.right.encoded()},
                                       {"sealed", record.sealed},
                                       {"expires", record.expires}});
    metadata("scope_references", codec::encode(value::map{{"references", std::move(stored)}}));
    tx.commit();
    return out;
}

auto local_node::impl::locate_scopes(const node_request& in) -> node_reply {
    ensure_kernel();
    auto selected = selected_heads(in.revision);
    auto state = source.projection(selected);
    auto out = identity();
    out.worldline = in.worldline;
    out.version = version(selected);
    for (const auto& ref : in.scope_refs) {
        auto lock = symbol_lock(*state, ref);
        if (lock.kind == lock_kind::file || lock.kind == lock_kind::entry)
            fail("scope_not_found", "a replacement scope uses path#name or path:line");
        out.located.emplace(ref, semantic::place{std::move(lock.path), lock.begin, lock.end});
    }
    return out;
}

// Compute visible character intervals [begin, end) in `left` whose CRDT elements do not appear in `right`.
static auto missing_intervals(const source_file& left, const source_file& right) -> std::vector<std::pair<std::uint64_t, std::uint64_t>> {
    std::unordered_map<std::string, std::vector<std::pair<std::uint64_t, std::uint64_t>>> present;
    for (const auto& f : right.fragments)
        present[f.run].emplace_back(f.first, f.first + f.count);
    for (auto& [_, spans] : present)
        std::ranges::sort(spans);

    std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
    std::uint64_t pos = 0;
    for (const auto& f : left.fragments) {
        const auto f_begin = f.first, f_end = f.first + f.count;
        auto found = present.find(f.run);
        if (found == present.end()) {
            out.emplace_back(pos, pos + f.count);
            pos += f.count;
            continue;
        }
        std::uint64_t cursor = f_begin;
        for (const auto& [s_begin, s_end] : found->second) {
            if (s_end <= cursor)
                continue;
            if (s_begin >= f_end)
                break;
            if (s_begin > cursor)
                out.emplace_back(pos + (cursor - f_begin), pos + (s_begin - f_begin));
            cursor = std::max(cursor, std::min(s_end, f_end));
        }
        if (cursor < f_end)
            out.emplace_back(pos + (cursor - f_begin), pos + f.count);
        pos += f.count;
    }
    return out;
}

static auto directives_changed(const source_file& before, const syntax::outline& before_syntax, const source_file& after, const syntax::outline& after_syntax,
                               std::span<const std::pair<std::uint64_t, std::uint64_t>> deleted,
                               std::span<const std::pair<std::uint64_t, std::uint64_t>> inserted) -> bool {
    // A change outside the directive's text can expose it or turn it into a comment.
    if (!std::ranges::equal(before_syntax.directives, after_syntax.directives, [&](const auto& old_range, const auto& new_range) {
            return before.at(old_range.first) == after.at(new_range.first) && before.at(old_range.second - 1) == after.at(new_range.second - 1);
        }))
        return true;
    auto overlaps = [](const auto& parsed, auto spans) {
        return std::ranges::any_of(spans, [&](const auto& span) { return parsed.touches_directive(span.first, span.second); });
    };
    return overlaps(before_syntax, deleted) || overlaps(after_syntax, inserted);
}

auto local_node::impl::classify_scopes(const node_request& in) -> node_reply {
    if (in.target.empty())
        fail(nodes::code::invalid_record, "scope_classify requires a base revision in target");
    ensure_kernel();
    auto to_heads = selected_heads(in.revision);
    auto from_heads = selected_heads(in.target);

    auto out = identity();
    out.worldline = in.worldline;
    out.version = version(to_heads);
    scope_classification result{.body_only = true, .sealed_body_only = true, .comment_or_whitespace_only = true, .ffi_boundary_touched = false};

    if (from_heads == to_heads) {
        out.classification = std::move(result);
        out.reprojected.reserve(in.scope_hints.reproject_places.size());
        for (const auto& place : in.scope_hints.reproject_places)
            out.reprojected.push_back(place);
        return out;
    }

    auto from_state = source.projection(from_heads);
    auto to_state = source.projection(to_heads);
    const auto all_references = scope_references();
    std::unordered_map<std::string_view, std::vector<const scope_reference*>> references_by_file;
    for (const auto& r : all_references)
        references_by_file[r.file].push_back(&r);

    std::map<std::string, std::shared_ptr<const source_file>, std::less<>> before_materialized, after_materialized;
    auto get_before = [&](const source_file& stub) -> const source_file& {
        auto [it, inserted] = before_materialized.try_emplace(stub.id);
        if (inserted)
            it->second = materialize(*from_state, stub);
        // NOLINTNEXTLINE(bugprone-return-const-ref-from-parameter): falls back to the argument stub; the caller owns it
        return it->second ? *it->second : stub;
    };
    auto get_after = [&](const source_file& stub) -> const source_file& {
        auto [it, inserted] = after_materialized.try_emplace(stub.id);
        if (inserted)
            it->second = materialize(*to_state, stub);
        // NOLINTNEXTLINE(bugprone-return-const-ref-from-parameter): falls back to the argument stub; the caller owns it
        return it->second ? *it->second : stub;
    };

    std::set<std::string, std::less<>> touched_files, touched_symbols, touched_ffi_symbols;
    auto mark_declaration = [&] {
        result.body_only = false;
        result.sealed_body_only = false;
    };
    auto mark_non_comment = [&] { result.comment_or_whitespace_only = false; };

    for (const auto& [id, after_stub] : to_state->files) {
        if (!after_stub->present)
            continue;
        const auto before_it = from_state->files.find(id);
        if (before_it == from_state->files.end() || !before_it->second->present) {
            touched_files.insert(after_stub->path);
            mark_declaration();
            mark_non_comment();
            continue;
        }
        const auto& before_stub = *before_it->second;
        if (before_stub.path != after_stub->path || before_stub.kind != after_stub->kind || before_stub.executable != after_stub->executable) {
            touched_files.insert(before_stub.path);
            touched_files.insert(after_stub->path);
            mark_declaration();
            mark_non_comment();
            continue;
        }
        if (before_stub.digest == after_stub->digest)
            continue;
        touched_files.insert(after_stub->path);
        if (after_stub->kind != "text") {
            mark_declaration();
            mark_non_comment();
            continue;
        }
        const auto& before = get_before(before_stub);
        const auto& after = get_after(*after_stub);
        const auto deleted_spans = missing_intervals(before, after);
        const auto inserted_spans = missing_intervals(after, before);

        const auto& references = references_by_file[id];
        for (const auto* reference : references) {
            const auto& r = *reference;
            if (r.kind != reference_kind::ffi_boundary)
                continue;
            auto f_before = anchored(r, before);
            auto f_after = anchored(r, after);
            if (!f_before || !f_after) {
                result.ffi_boundary_touched = true;
                touched_ffi_symbols.insert(r.scope);
                continue;
            }
            auto overlaps_any = [](const std::vector<std::pair<std::uint64_t, std::uint64_t>>& spans, const semantic::place& range) {
                return std::ranges::any_of(spans, [&](const auto& seg) { return seg.first < range.end && range.begin < seg.second; });
            };
            if (overlaps_any(deleted_spans, *f_before) || overlaps_any(inserted_spans, *f_after)) {
                result.ffi_boundary_touched = true;
                touched_ffi_symbols.insert(r.scope);
            }
        }

        if (references.empty() || result.comment_or_whitespace_only || syntax::tracks_directives(after.path)) {
            const syntax::parsed_file before_syntax{before.path, before.content()}, after_syntax{after.path, after.content()};
            if (result.comment_or_whitespace_only && !before_syntax.comment_or_whitespace_only(after_syntax))
                mark_non_comment();
            const auto before_analysis = before_syntax.analyze(references.empty());
            const auto after_analysis = after_syntax.analyze(references.empty());
            if (directives_changed(before, before_analysis, after, after_analysis, deleted_spans, inserted_spans))
                mark_declaration();

            if (references.empty()) {
                auto inside_bodies = [](const syntax::outline& analysis, const auto& spans) {
                    return std::ranges::all_of(spans, [&](const auto& span) { return analysis.inside_body(span.first, span.second); });
                };
                result.sealed_body_only = false;
                if (!inside_bodies(before_analysis, deleted_spans) || !inside_bodies(after_analysis, inserted_spans))
                    mark_declaration();
                continue;
            }
        }

        struct live_body {
            std::string symbol;
            semantic::place before, after;
            bool sealed = false;
        };
        std::vector<live_body> bodies;
        for (const auto* reference : references) {
            const auto& r = *reference;
            if (r.kind != reference_kind::body)
                continue;
            auto b_before = anchored(r, before);
            auto b_after = anchored(r, after);
            if (!b_before || !b_after)
                continue;
            if (b_before->end <= b_before->begin + 1 || b_after->end <= b_after->begin + 1)
                continue;
            bodies.push_back({r.scope, *b_before, *b_after, r.sealed});
        }

        auto check_intervals = [&](const std::vector<std::pair<std::uint64_t, std::uint64_t>>& spans, bool is_after) {
            for (const auto& [seg_begin, seg_end] : spans) {
                bool covered = false;
                bool sealed_covered = false;
                for (const auto& b : bodies) {
                    const auto& range = is_after ? b.after : b.before;
                    if (seg_begin > range.begin && seg_end <= range.end - 1) {
                        covered = true;
                        touched_symbols.insert(b.symbol);
                        if (b.sealed)
                            sealed_covered = true;
                    }
                }
                if (!covered)
                    mark_declaration();
                else if (!sealed_covered)
                    result.sealed_body_only = false;
            }
        };

        check_intervals(deleted_spans, false);
        check_intervals(inserted_spans, true);
        if (result.sealed_body_only && syntax::supports(after.path)) {
            // The anchors still bracket the old body, but braces inside the change can split it into new declarations.
            const auto before_outline = syntax::parsed_file{before.path, before.content()}.analyze(true);
            const auto after_outline = syntax::parsed_file{after.path, after.content()}.analyze(true);
            auto inside = [](const syntax::outline& analysis, const auto& spans) {
                return std::ranges::all_of(spans, [&](const auto& span) { return analysis.inside_body(span.first, span.second); });
            };
            if (!same_declarations(before_outline, before.content(), after_outline, after.content()) || !inside(before_outline, deleted_spans) ||
                !inside(after_outline, inserted_spans))
                mark_declaration();
        }
    }
    for (const auto& [id, before_stub] : from_state->files) {
        if (!before_stub->present)
            continue;
        const auto after_it = to_state->files.find(id);
        if (after_it == to_state->files.end() || !after_it->second->present) {
            touched_files.insert(before_stub->path);
            mark_declaration();
            mark_non_comment();
        }
    }

    result.touched_files.assign(touched_files.begin(), touched_files.end());
    result.touched_symbols.assign(touched_symbols.begin(), touched_symbols.end());
    result.touched_ffi_symbols.assign(touched_ffi_symbols.begin(), touched_ffi_symbols.end());
    out.classification = std::move(result);

    out.reprojected.reserve(in.scope_hints.reproject_places.size());
    for (const auto& place : in.scope_hints.reproject_places) {
        if (!touched_files.contains(place.path)) {
            auto found = to_state->paths.find(place.path);
            if (found != to_state->paths.end() && found->second->size() == 1) {
                out.reprojected.push_back(place);
                continue;
            }
        }
        auto before_path = from_state->paths.find(place.path);
        if (before_path == from_state->paths.end() || before_path->second->size() != 1) {
            out.reprojected.push_back(std::nullopt);
            continue;
        }
        const auto& file_id = *before_path->second->begin();
        auto before_it = from_state->files.find(file_id);
        auto after_it = to_state->files.find(file_id);
        if (before_it == from_state->files.end() || !before_it->second->present || after_it == to_state->files.end() || !after_it->second->present ||
            before_it->second->kind != "text" || after_it->second->kind != "text") {
            out.reprojected.push_back(std::nullopt);
            continue;
        }
        const auto& before = get_before(*before_it->second);
        const auto& after = get_after(*after_it->second);
        if (place.begin > place.end || place.end > before.size()) {
            out.reprojected.push_back(std::nullopt);
            continue;
        }
        if (place.begin < place.end) {
            auto first = after.position(before.at(place.begin));
            auto last = after.position(before.at(place.end - 1));
            if (first && last && *first <= *last) {
                out.reprojected.push_back(semantic::place{after.path, *first, *last + 1});
                continue;
            }
        }
        auto left = place.begin ? after.position(before.at(place.begin - 1)) : std::optional<std::uint64_t>{0};
        auto right = place.end < before.size() ? after.position(before.at(place.end)) : std::optional<std::uint64_t>{after.size()};
        if (!left || !right) {
            out.reprojected.push_back(std::nullopt);
            continue;
        }
        auto begin = place.begin ? *left + 1 : std::uint64_t{0};
        if (begin > *right) {
            out.reprojected.push_back(std::nullopt);
            continue;
        }
        out.reprojected.push_back(semantic::place{after.path, begin, *right});
    }
    return out;
}

// Snapping to these scopes would cover whole files or modules.
static auto broad_scope(std::string_view kind) -> bool { return kind == "translation_unit" || kind == "module" || kind == "namespace"; }

static auto container_scope(std::string_view kind) -> bool {
    static constexpr std::string_view containers[]{"class", "struct", "impl", "trait", "interface", "object", "record", "enum", "type"};
    return std::ranges::contains(containers, kind);
}

// The file an edit selects in a projection: by identity when it names one, otherwise by path.
static auto selected_file(const source_state& state, const nodes::edit& edit) -> const source_file& {
    if (edit.document.empty())
        return state.path(edit.path);
    if (auto found = state.files.find(edit.document); found != state.files.end())
        return *found->second;
    if (auto hidden = state.hidden.find(edit.document); hidden != state.hidden.end())
        return *hidden->second;
    fail(nodes::code::invalid_record, "unknown selected file identity");
}

// The smallest scope holding [begin, end) that is not a whole file, module or namespace.
static auto enclosing_scope(const syntax::outline& outline, std::uint64_t begin, std::uint64_t end) -> optional_ref<syntax::scope> {
    optional_ref<syntax::scope> best;
    for (const auto& scope : outline.scopes)
        if (!broad_scope(scope.kind) && scope.begin <= begin && scope.end >= end && (!best || scope.end - scope.begin < best->get().end - best->get().begin))
            best = std::cref(scope);
    return best;
}

struct located_scope {
    semantic::place range;
    optional_ref<scope_reference> reference{};
    optional_ref<syntax::scope> parsed{};
};

static auto locate_edit_scope(const source_file& file, std::span<const scope_reference> references, optional_ref<syntax::outline> outline, std::uint64_t begin,
                              std::uint64_t end, bool body_only = false) -> std::optional<located_scope> {
    std::optional<located_scope> best;
    for (const auto& reference : references) {
        if (reference.file != file.id || reference.kind == reference_kind::ffi_boundary || (body_only && reference.kind != reference_kind::body) ||
            broad_scope(reference.scope_kind))
            continue;
        auto range = anchored(reference, file);
        if (!range || range->begin > begin || range->end < end || (body_only && (range->begin == begin || range->end == end)))
            continue;
        if (!best || range->end - range->begin < best->range.end - best->range.begin)
            best = located_scope{.range = std::move(*range), .reference = std::cref(reference)};
    }
    if (best || !outline)
        return best;
    if (body_only) {
        for (const auto& [first, last] : outline->get().bodies)
            if (first < begin && end < last && (!best || last - first < best->range.end - best->range.begin))
                best = located_scope{.range = {file.path, first, last}};
    } else if (const auto scope = enclosing_scope(outline->get(), begin, end))
        best = located_scope{.range = {file.path, scope->get().begin, scope->get().end}, .parsed = scope};
    return best;
}

// Surround the changed interval with the nearest characters still present in the other revision.
static auto project_interval(const source_file& from, const source_file& to, std::uint64_t begin, std::uint64_t end) -> std::optional<semantic::place> {
    auto project = [&] { return anchored(range_anchors(from, begin, end), to, false); };
    if (auto direct = project())
        return direct;
    const auto missing = missing_intervals(from, to);
    for (const auto& [first, last] : missing | std::views::reverse)
        if (first < begin && begin <= last)
            begin = first;
    for (const auto& [first, last] : missing)
        if (first <= end && end < last)
            end = last;
    return project();
}

auto local_node::impl::match_observations(const node_request& in) -> node_reply {
    if (in.scope_hints.reproject_places.size() > constants::scope_reference_limit)
        fail(nodes::code::resource_limit, "too many diagnostic ranges");
    const auto live = sessions();
    auto out = identity();
    if (find_session(live, in.session) == live.end())
        return out;
    ensure_kernel();
    const auto heads = selected_heads(in.revision);
    const auto revision = version(heads);
    const auto state = source.projection(heads);
    struct observed_range {
        std::uint64_t begin, end;
        bool whole;
        std::string revision;
    };
    std::map<std::string, std::vector<observed_range>, std::less<>> observations;
    std::map<std::pair<std::string, std::string>, std::shared_ptr<const source_file>> historical;
    std::map<std::string, std::shared_ptr<const source_file>, std::less<>> current;
    statement query{*db, "SELECT first,last,whole,revision FROM session_observations WHERE session=?1 AND file=?2"};
    for (const auto& [index, place] : in.scope_hints.reproject_places | std::views::enumerate) {
        const auto entry = state->paths.find(place.path);
        if (entry == state->paths.end() || entry->second->size() != 1 || place.begin > place.end)
            continue;
        const auto& file = state->path(place.path);
        auto [found, fresh] = observations.try_emplace(file.id);
        if (fresh) {
            query.text(1, in.session);
            query.text(2, file.id);
            while (query.next())
                found->second.push_back({query.number(0), query.number(1), query.number(2) != 0, query.data(3)});
            query.reset();
        }
        for (const auto& observation : found->second) {
            if (observation.whole) {
                out.coordination.get().observed_ranges.push_back(static_cast<std::size_t>(index));
                break;
            }
            auto range = std::optional{place};
            if (observation.revision != revision) {
                auto [now, unloaded] = current.try_emplace(file.id);
                if (unloaded)
                    now->second = materialize(*state, file);
                const auto& from = now->second ? *now->second : file;
                if (from.kind != "text" || place.end > from.size())
                    continue;
                auto [older, load] = historical.try_emplace({file.id, observation.revision});
                if (load)
                    older->second = source.materialize(file.id, selected_heads(observation.revision));
                if (!older->second || older->second->kind != "text")
                    continue;
                range = project_interval(from, *older->second, place.begin, place.end);
            }
            if (range && observation.begin <= range->end && range->begin < observation.end && (range->begin == range->end || observation.begin < range->end)) {
                out.coordination.get().observed_ranges.push_back(static_cast<std::size_t>(index));
                break;
            }
        }
    }
    return out;
}

static auto excerpt(const source_file& file, semantic::place range, std::optional<std::string> scope = {}, bool include_text = true) -> source_excerpt {
    source_excerpt out{.range = std::move(range), .scope = std::move(scope)};
    if (file.kind != "text")
        return out;
    const auto& text = file.content();
    const scalar_index index{text};
    if (include_text) {
        const auto begin = index.byte(out.range.begin);
        out.text = text.substr(begin, index.byte(out.range.end) - begin);
    }
    out.start_line = index.line_of(out.range.begin);
    out.end_line = index.line_of(out.range.end > out.range.begin ? out.range.end - 1 : out.range.end);
    return out;
}

static auto lock_conflict_location(const lock_record& lock, optional_ref<source_file> file = {}, semantic::place range = {}) -> source_excerpt {
    auto location = file ? excerpt(file->get(), std::move(range), lock.scope, false) : source_excerpt{.range = {lock.path}, .scope = lock.scope};
    location.session = lock.session;
    if (!lock.note.empty())
        location.intent = lock.note;
    return location;
}

void local_node::impl::refuse_edit(std::string_view code, std::string reason, const node_request& in, const std::vector<std::string>& heads,
                                   std::vector<source_excerpt> ranges, std::vector<std::string> conflicts) {
    auto revision = version(heads);
    auto name = revision_label(revision);
    const auto operation = in.caller_operation.empty() ? std::nullopt : std::optional{in.caller_operation};
    source_edit_error error{code, std::move(reason), std::move(revision), {std::move(name), std::move(ranges), operation}};
    error.conflicts = std::move(conflicts);
    throw error;
}

void local_node::impl::check_concurrent_edits(const node_request& in, const std::vector<std::string>& prior, const source_state& before,
                                              const source_state& candidate, const std::string& event) {
    const auto conflicts = source.new_edit_conflicts(before, candidate, event);
    if (conflicts.empty())
        return;
    auto heads = in.expected;
    auto label = revision_label(version(heads));
    if (label.empty()) {
        heads = prior;
        label = revision_label(version(heads));
    }
    const auto state = source.projection(heads);
    std::map<std::string, std::shared_ptr<const source_file>, std::less<>> files;
    std::vector<source_excerpt> ranges;
    std::set<std::tuple<std::string, std::string, std::string, std::uint64_t, std::uint64_t>> shown;
    for (const auto& conflict : conflicts) {
        auto [found, inserted] = files.try_emplace(conflict.file);
        if (inserted && (state->files.contains(conflict.file) || state->hidden.contains(conflict.file)))
            found->second = source.materialize(conflict.file, heads);
        const auto& file = found->second;
        const auto other = contribution_label(conflict.contribution);
        source_excerpt item{.range = {}, .version = label, .type = conflict.type, .contribution = other};
        if (file) {
            item.range.path = file->path;
            if (file->kind == "text") {
                semantic::place place{file->path, 0, file->size()};
                if (!conflict.erased.empty()) {
                    std::uint64_t first = file->size(), last = 0;
                    for (const auto& part : conflict.erased) {
                        const auto start = file->position({part.run, part.first});
                        const auto end = file->position({part.run, part.first + part.count - 1});
                        if (start && end) {
                            first = std::min(first, *start);
                            last = std::max(last, *end + 1);
                        }
                    }
                    if (first < last)
                        place = {file->path, first, last};
                } else if (!conflict.whole_file) {
                    if (auto at = anchored({conflict.left, conflict.right}, *file, false))
                        place = *at;
                }
                const auto located = excerpt(*file, std::move(place), {}, false);
                item.range = located.range;
                item.start_line = located.start_line;
                item.end_line = located.end_line;
            }
        } else if (const auto present = candidate.files.find(conflict.file); present != candidate.files.end())
            item.range.path = present->second->path;
        else if (const auto hidden = candidate.hidden.find(conflict.file); hidden != candidate.hidden.end())
            item.range.path = hidden->second->path;
        if (shown.emplace(conflict.type, other, item.range.path, item.range.begin, item.range.end).second)
            ranges.push_back(std::move(item));
    }
    refuse_edit(nodes::code::source_conflict, "Concurrent changes overlap this edit. Read the reported ranges and retry with a new operation_id.", in, prior,
                std::move(ranges));
}

void local_node::impl::record_observation(const std::string& session, const std::string& revision, const source_state& state, const observation& entry) {
    const auto& range = entry.range;
    const auto& file = state.path(range.path);
    std::uint64_t size = 0;
    if (file.kind == "text") {
        if (file.fragments_ready)
            size = file.size();
        else {
            statement length{*db, "SELECT scalar_count FROM blobs WHERE digest=?1"};
            length.text(1, file.digest);
            size = length.next() ? length.number(0) : scalar_count(file.content());
        }
    }
    const auto last = entry.whole ? size : range.end;
    if (range.begin > last || last > size || (entry.whole && range.begin != 0))
        fail(nodes::code::invalid_record, "observation exceeds " + range.path);
    statement add{*db, "INSERT OR REPLACE INTO session_observations(session,file,path,revision,first,last,whole) VALUES(?1,?2,?3,?4,?5,?6,?7)"};
    auto store = [&](std::string_view path, std::string_view at, std::uint64_t first, std::uint64_t end, bool whole) {
        add.text(1, session);
        add.text(2, file.id);
        add.text(3, path);
        add.text(4, at);
        add.number(5, first);
        add.number(6, end);
        add.number(7, whole);
        add.next();
        add.reset();
    };

    if (entry.whole) {
        statement forget{*db, "DELETE FROM session_observations WHERE session=?1 AND file=?2"};
        forget.text(1, session);
        forget.text(2, file.id);
        forget.next();
    } else {
        struct prior_observation {
            std::uint64_t row, begin, end;
            std::string path, version;
        };
        std::vector<prior_observation> previous;
        statement find{*db, "SELECT rowid,first,last,path,revision FROM session_observations WHERE session=?1 AND file=?2 AND revision<>?3"};
        find.text(1, session);
        find.text(2, file.id);
        find.text(3, revision);
        while (find.next())
            previous.push_back({find.number(0), find.number(1), find.number(2), find.data(3), find.data(4)});
        statement forget{*db, "DELETE FROM session_observations WHERE rowid=?1"};
        const auto materialized = previous.empty() || file.kind != "text" ? nullptr : materialize(state, file);
        std::map<std::string, std::optional<semantic::place>, std::less<>> projected;
        for (const auto& old : previous) {
            auto [found, inserted] = projected.try_emplace(old.version);
            if (inserted && file.kind == "text") {
                const auto heads = selected_heads(old.version);
                auto older = source.materialize(file.id, heads);
                if (older && older->kind == "text")
                    found->second = project_interval(materialized ? *materialized : file, *older, range.begin, last);
            }
            if (!found->second)
                continue;
            const auto& cut = *found->second;
            const bool covered_point = old.begin == old.end && cut.begin <= old.begin && old.end <= cut.end;
            if (!covered_point && (old.end <= cut.begin || cut.end <= old.begin))
                continue;
            forget.number(1, old.row);
            forget.next();
            forget.reset();
            if (old.begin < cut.begin)
                store(old.path, old.version, old.begin, cut.begin, false);
            if (cut.end < old.end)
                store(old.path, old.version, cut.end, old.end, false);
        }
    }
    store(file.path, revision, range.begin, last, entry.whole);
}

// A lock on one syntax scope, named path#name, or path:line when the scope has no name. A scope lock keeps the
// characters around it; body and skeleton locks keep their own first and last characters.
static auto scope_record(const source_file& file, const syntax::scope& scope, lock_kind kind = lock_kind::scope) -> lock_record {
    return {.kind = kind,
            .scope = file.path + (scope.name.empty() ? ":" + std::to_string(line_of(file.content(), scope.begin)) : "#" + scope.name),
            .name = scope.name,
            .scope_kind = scope.kind,
            .path = file.path,
            .file = file.id,
            .begin = scope.begin,
            .end = scope.end,
            .anchors = kind == lock_kind::scope ? range_anchors(file, scope.begin, scope.end) : inner_anchors(file, scope.begin, scope.end)};
}

static auto file_lock(const source_file& file) -> lock_record { return {.kind = lock_kind::file, .scope = file.path, .path = file.path, .file = file.id}; }

static auto entry_lock(const std::string& path, bool prefix = false) -> lock_record {
    return {.kind = lock_kind::entry, .scope = path, .path = path, .prefix = prefix ? std::optional{true} : std::nullopt};
}

static auto text_lock(const source_file& file, std::uint64_t begin, std::vector<fragment> visible, anchor_pair anchors, bool merge) -> lock_record {
    return {.kind = lock_kind::text,
            .scope = file.path + ":" + std::to_string(line_of(file.content(), begin)),
            .path = file.path,
            .file = file.id,
            .anchors = std::move(anchors),
            .spans = std::move(visible),
            .merge = merge};
}

static auto text_in_import_prefix(const source_file& file, const syntax::outline& outline, const edit& change) -> bool {
    if (change.count)
        return outline.import_prefix_end && change.offset < *outline.import_prefix_end && change.count <= *outline.import_prefix_end - change.offset;
    return outline.import_insertion_end && change.offset <= *outline.import_insertion_end && syntax::parsed_file{file.path, change.text}.imports_only();
}

auto merges_at_anchor(const source_file& file, const edit& change) -> bool {
    if (change.kind != edit_kind::edit || change.count || change.text.empty())
        return false;
    if (syntax::is_manifest(file.path))
        return true;
    if (!syntax::parsed_file{file.path, change.text}.imports_only())
        return false;
    const auto outline = syntax::parsed_file{file.path, file.content()}.analyze(true);
    return outline.import_insertion_end && change.offset <= *outline.import_insertion_end;
}

static auto scope_for_edit(const source_file& file, const edit& change, std::span<const scope_reference> references, syntax_outlines& outlines)
    -> std::optional<lock_record> {
    const auto begin = change.offset, end = begin + change.count;
    const auto outline = parsed_outline(file, outlines);
    auto located = locate_edit_scope(file, references, outline, begin, end);
    if (!located)
        return {};
    static const syntax::outline unparsed{};
    const auto& parsed = outline ? outline->get() : unparsed;
    optional_ref<syntax::scope> container;
    optional_ref<syntax::scope> function;
    for (const auto& scope : parsed.scopes) {
        if (scope.begin > begin || end > scope.end)
            continue;
        if (container_scope(scope.kind) && (!container || scope.end - scope.begin < container->get().end - container->get().begin))
            container = std::cref(scope);
        if (scope.body && scope.body->first <= begin && end <= scope.body->second &&
            (begin != end || (scope.body->first < begin && begin < scope.body->second)) &&
            (!function || scope.body->second - scope.body->first < function->get().body->second - function->get().body->first))
            function = std::cref(scope);
    }

    const auto& range = located->range;
    const auto& reference = located->reference;
    const std::string_view kind = reference ? reference->get().scope_kind : located->parsed->get().kind;
    if (reference && reference->get().kind == reference_kind::body) {
        const bool named = function && *function->get().body == std::pair{range.begin, range.end};
        return scope_record(file,
                            {.id = {},
                             .kind = named ? function->get().kind : std::string{},
                             .name = named ? function->get().name : std::string{},
                             .begin = range.begin,
                             .end = range.end},
                            lock_kind::body);
    }

    if (function && (!container || function->get().begin >= container->get().begin) &&
        (!reference || container_scope(kind) || (range.begin <= function->get().body->first && function->get().body->second <= range.end))) {
        auto body = function->get();
        std::tie(body.begin, body.end) = *function->get().body;
        return scope_record(file, body, lock_kind::body);
    }

    // The member's declaration belongs to the containing skeleton. A registered lexical scope within a body can
    // still be the most precise range when the parser has no corresponding block scope.
    const bool member_body = function && container && function->get().begin >= container->get().begin;
    if (container_scope(kind) || (container && !member_body)) {
        auto skeleton = container ? container->get() : syntax::scope{.id = {}, .kind = std::string{kind}, .name = {}, .begin = range.begin, .end = range.end};
        if (skeleton.begin >= skeleton.end)
            return {};
        auto record = scope_record(file, skeleton, lock_kind::container_skeleton);
        auto add_hole = [&](std::uint64_t first, std::uint64_t last) {
            if (skeleton.begin <= first && first < last && last <= skeleton.end)
                record.holes.push_back(inner_anchors(file, first, last));
        };
        for (const auto& [first, last] : parsed.bodies)
            add_hole(first, last);
        for (const auto& candidate : references)
            if (candidate.file == file.id && candidate.kind == reference_kind::body)
                if (auto body = anchored(candidate, file))
                    add_hole(body->begin, body->end);
        return record;
    }

    if (located->parsed)
        return scope_record(file, located->parsed->get());
    const auto syntax_scope = enclosing_scope(parsed, range.begin, range.end);
    const bool named = syntax_scope && syntax_scope->get().begin == range.begin && syntax_scope->get().end == range.end;
    return scope_record(
        file, {.id = {}, .kind = std::string{kind}, .name = named ? syntax_scope->get().name : std::string{}, .begin = range.begin, .end = range.end});
}

static auto related_path(const std::string& a, const std::string& b) -> bool { return a == b || a.starts_with(b + "/") || b.starts_with(a + "/"); }

static auto ranges_meet(const semantic::place& a, const semantic::place& b) -> bool {
    if (a.begin == a.end && b.begin == b.end)
        return a.begin == b.begin;
    return a.begin < b.end && b.begin < a.end;
}

// Whether two locks share a character or a path entry; a lock whose range is lost covers its file.
static auto locks_meet(const lock_record& a, const std::optional<lock_extent>& a_range, const lock_record& b, const std::optional<lock_extent>& b_range)
    -> bool {
    if (a.kind == lock_kind::entry || b.kind == lock_kind::entry)
        return related_path(a_range ? a_range->scope.path : a.path, b_range ? b_range->scope.path : b.path);
    if (a.file != b.file)
        return false;
    if (a.kind == lock_kind::file || b.kind == lock_kind::file || !a_range || !b_range)
        return true;
    return std::ranges::any_of(
        a_range->ranges, [&](const auto& left) { return std::ranges::any_of(b_range->ranges, [&](const auto& right) { return ranges_meet(left, right); }); });
}

// Whether a lock already covers all of another one.
static auto lock_covers(const lock_record& outer, const std::optional<lock_extent>& outer_range, const lock_record& inner,
                        const std::optional<lock_extent>& inner_range) -> bool {
    if (outer.kind == lock_kind::entry)
        return inner_range && (inner_range->scope.path == outer.path || inner_range->scope.path.starts_with(outer.path + "/"));
    if (outer.file != inner.file)
        return false;
    if (outer.kind == lock_kind::file)
        return true;
    if (inner.kind == lock_kind::file || !outer_range || !inner_range || inner_range->ranges.empty())
        return false;
    return std::ranges::all_of(inner_range->ranges, [&](const auto& inner) {
        return std::ranges::any_of(outer_range->ranges, [&](const auto& outer) { return outer.begin <= inner.begin && inner.end <= outer.end; });
    });
}

// What a symbol names: path#name a scope of that name, path:line the smallest scope holding that line, and a bare
// path the whole file, or the path entry when no file is there.
auto local_node::impl::symbol_lock(const source_state& state, const std::string& symbol) -> lock_record {
    const auto hash = symbol.find('#');
    auto path = symbol.substr(0, hash);
    std::optional<std::uint64_t> line;
    if (hash == std::string::npos) {
        auto colon = symbol.rfind(':');
        if (colon != std::string::npos && colon + 1 < symbol.size() && colon + 10 > symbol.size() &&
            std::ranges::all_of(symbol.substr(colon + 1), [](char c) { return c >= '0' && c <= '9'; })) {
            path = symbol.substr(0, colon);
            line = std::stoull(symbol.substr(colon + 1));
        }
    }
    checked_path(path);
    auto found = state.paths.find(path);
    const bool present = found != state.paths.end() && !found->second->empty();
    if (hash == std::string::npos && !line) {
        if (!present) {
            const auto prefix = path + "/";
            const auto child = state.paths.lower_bound(prefix);
            return entry_lock(path, child != state.paths.end() && child->first.starts_with(prefix));
        }
        return file_lock(state.path(path));
    }
    if (!present)
        fail("symbol_not_found", "no file " + path);
    const auto& stub = state.path(path);
    auto held = materialize(state, stub);
    const auto& file = held ? *held : stub;
    if (file.kind != "text" || !syntax::supports(path))
        fail("no_syntax_scopes", path + " has no syntax scopes; lock the whole file by its path");
    const auto outline = syntax::parsed_file{file.path, file.content()}.analyze(true);
    optional_ref<syntax::scope> chosen;
    if (line) {
        auto span = line_span(file.content(), *line);
        if (!span)
            fail("symbol_not_found", "line " + std::to_string(*line) + " of " + path + " is blank or past the end");
        chosen = enclosing_scope(outline, span->first, span->second);
        if (!chosen)
            return text_lock(file, span->first, file.span(span->first, span->second - span->first), range_anchors(file, span->first, span->second), false);
    } else {
        auto name = symbol.substr(hash + 1);
        std::vector<std::string> known;
        for (const auto& scope : outline.scopes) {
            if ((broad_scope(scope.kind) && scope.kind != "namespace") || scope.name.empty() || scope.name == "anonymous")
                continue;
            known.push_back(scope.name);
            if (scope.name != name)
                continue;
            if (chosen && (chosen->get().begin != scope.begin || chosen->get().end != scope.end))
                fail("scope_ambiguous", path + " has several scopes named " + name + "; name one by path:line");
            chosen = std::cref(scope);
        }
        if (!chosen) {
            if (known.empty())
                fail("no_syntax_scopes", path + " has no named syntax scopes; lock the whole file by its path");
            auto near = mnemonic::nearest(name, known);
            fail("symbol_not_found", "no scope " + name + " in " + path + (near ? "; did you mean " + *near + "?" : std::string{}));
        }
    }
    return scope_record(file, chosen->get());
}

// Ending activity clears observations. An explicit close also relinquishes reservations.
// The effects of each contribution determine its write scopes.
auto local_node::impl::scope_call(const node_request& in) -> node_reply {
    const bool reads = in.action == "scope_list" || in.action == "scope_observe" || in.action == "session_observations" ||
                       (in.action == "session_resolve" && (!in.hold || !in.session.empty()));
    std::optional<transaction> tx;
    if (!reads) {
        tx.emplace(*db);
        refresh_external();
    }
    if (in.action == "scope_acquire" && !in.operation_input.empty()) {
        if (!content::is_hash(in.operation) || !content::is_hash(in.operation_input))
            fail(nodes::code::invalid_record, "acquire requires the operation and its input digest");
        if (auto previous = retry(in, in.operation_input))
            return std::move(*previous);
    }
    ensure_kernel();
    scope_table table{.live = sessions(), .locks = scope_locks(), .now = clock_now()};
    auto out = identity();
    if (in.action == "session_resolve") {
        if (!resolve_session(in, table, out))
            return out;
    } else if (in.action == "session_observations") {
        list_observations(in, table, out);
        return out;
    } else if (in.action == "session_observe")
        observe_session(in, table, out);
    else if (in.action == "session_close")
        close_sessions(in, table, out);
    else if (in.action == "session_forget") {
        // After the agent's context was compacted it no longer holds what it read; its locks, batches and operation numbers stay.
        const auto& member = named_session(table.live, in.session);
        check_parent(member, in.parent);
        forget_sessions({member.id});
        out.coordination.get().session = member.id;
        out.coordination.get().parent = parent_name(member);
    } else {
        auto heads = (in.action == "scope_list" || in.action == "scope_observe") && !in.revision.empty() ? selected_heads(in.revision) : head.value();
        auto state = source.projection(heads);
        out.worldline = in.worldline;
        out.version = version(heads);
        out.labels.get().revision_name = revision_label(out.version);
        out.coordination.get().session = in.session;
        if (in.action == "scope_list") {
            list_scopes(in, table, *state, out);
            return out;
        }
        if (in.action == "scope_observe") {
            collect_locks(in, table, *state, {}, out);
            return out;
        }
        if (!in.session.empty())
            out.coordination.get().parent = parent_name(named_session(table.live, in.session));
        if (in.action == "scope_release")
            release_scopes(in, table, *state, out);
        else if (in.action == "scope_acquire")
            acquire_scopes(in, table, *state, out);
        else
            fail(nodes::code::invalid_record, "unknown scope action");
    }
    save_sessions(table.live);
    save_locks(table.locks);
    tx->commit();
    return out;
}

// Resolving a session only reads; its use counts toward its idle limit without a write. Returns whether a session opened.
auto local_node::impl::resolve_session(const node_request& in, scope_table& table, node_reply& out) -> bool {
    auto& coordination = out.coordination.get();
    if (!in.session.empty()) {
        const auto& member = named_session(table.live, in.session);
        check_parent(member, in.parent);
        coordination.session = in.session;
        coordination.parent = parent_name(member);
        seen[in.session] = table.now;
        return false;
    }
    if (!in.parent.empty() && !in.hold)
        (void)named_session(table.live, in.parent);
    if (!in.hold)
        return false;
    coordination.session = open_session(table.live, table.locks, in);
    coordination.parent = parent_name(named_session(table.live, coordination.session));
    return true;
}

void local_node::impl::observe_session(const node_request& in, scope_table& table, node_reply& out) {
    auto& coordination = out.coordination.get();
    coordination.session = in.session.empty() ? open_session(table.live, table.locks, in) : in.session;
    auto& member = named_session(table.live, coordination.session);
    check_parent(member, in.parent);
    coordination.parent = parent_name(member);
    member.touched = table.now;
    const auto heads = selected_heads(in.revision);
    out.version = version(heads);
    const auto state = source.projection(heads);
    for (const auto& entry : in.observations)
        record_observation(coordination.session, out.version, *state, entry);
    if (!in.observations.empty())
        collect_locks(in, table, *state, coordination.session, out);
}

void local_node::impl::list_observations(const node_request& in, scope_table& table, node_reply& out) {
    if (in.session.empty())
        fail("observation_required", "read the source and carry the returned handle");
    check_parent(named_session(table.live, in.session), in.parent);
    const auto state = source.projection(head.value());
    statement q{*db, "SELECT path,first,last,file,revision,whole FROM session_observations "
                     "WHERE session=?1 AND file=?2 ORDER BY rowid DESC"};
    for (const auto& path : in.symbols) {
        if (!state->paths.contains(path))
            continue;
        const auto& file = state->path(path);
        out.files.push_back({file.id, file.path, file.kind, file.digest, {}, file.bytes(), file.executable});
        q.text(1, in.session);
        q.text(2, file.id);
        while (q.next())
            out.coordination.get().observations.push_back({{q.data(0), q.number(1), q.number(2)}, q.data(3), q.data(4), q.number(5) != 0});
        q.reset();
    }
}

auto local_node::impl::close_members(std::vector<session_record>& live, const std::vector<lock_record>& locks, const std::vector<std::string>& ids,
                                     std::string_view reason) -> std::vector<session_close> {
    if (ids.empty() || std::ranges::any_of(ids, &std::string::empty))
        fail("invalid_argument", "close names the sessions to end");
    std::vector<session_close> results;
    std::set<std::string, std::less<>> handled, closed;
    const auto stored_locks = read_records<lock_record>(*db, "scope_locks");
    std::set<std::string_view> writers;
    for (const auto& lock : stored_locks)
        if (!lock.pending.empty())
            writers.insert(lock.session);
    for (const auto& id : ids) {
        if (!handled.insert(id).second)
            continue;
        const auto key = "session-close:" + id;
        auto found = find_session(live, id);
        const auto reservations = std::ranges::count_if(locks, [&](const auto& lock) { return lock.session == id && lock.pending.empty(); });
        if (found == live.end() || (!found->touched && !reservations)) {
            if (const auto saved = coordination(key)) {
                auto result = json::read<session_close>(saved->at("result").text());
                if (!result)
                    fail(nodes::code::storage_failure, "session close record is unreadable");
                result->released_locks = 0;
                results.push_back(std::move(*result));
                continue;
            }
            if (found == live.end()) {
                results.push_back({id, "not_found"});
                continue;
            }
        }

        const auto revision = version(head.value());
        auto label = revision_label(revision);
        if (label.empty())
            fail(nodes::code::storage_failure, "the session's final revision has no public name");
        if (writers.contains(id))
            found->touched = 0;
        else
            live.erase(found);
        session_close result{.session = id,
                             .status = "closed",
                             .reason = std::string{reason},
                             .version = std::move(label),
                             .released_locks = static_cast<std::uint64_t>(reservations)};
        metadata(key, codec::encode(value::map{{"result", json::write(result)}}));
        results.push_back(std::move(result));
        closed.insert(id);
    }
    forget_sessions(closed);
    return results;
}

void local_node::impl::close_sessions(const node_request& in, scope_table& table, node_reply& out) {
    const auto reason = in.end_reason.value_or("cancelled");
    if (reason != "completed" && reason != "cancelled")
        fail("invalid_argument", "close reason must be completed or cancelled");
    auto ids = in.sessions.empty() ? std::vector<std::string>{in.session} : in.sessions;
    out.coordination.get().closures = close_members(table.live, table.locks, ids, reason);
    std::erase_if(table.locks, [&](const auto& lock) { return lock.pending.empty() && std::ranges::contains(ids, lock.session); });
}

void local_node::impl::list_scopes(const node_request& in, scope_table& table, const source_state& state, node_reply& out) {
    collect_locks(in, table, state, {}, out);
    auto& coordination = out.coordination.get();
    std::set<std::string_view> holders;
    for (const auto& lock : table.locks)
        holders.insert(lock.session);
    for (const auto& member : table.live) {
        if (!member.touched)
            continue;
        auto& group = holders.contains(member.id) ? coordination.holding_sessions : coordination.sessions;
        group.push_back({.id = member.id,
                         .note = member.note,
                         .idle_seconds = table.now >= member.touched ? table.now - member.touched : 0,
                         .parent = parent_name(member)});
    }
}

void local_node::impl::collect_locks(const node_request& in, const scope_table& table, const source_state& state, std::string_view other_than,
                                     node_reply& out) {
    auto& coordination = out.coordination.get();
    coordination.lock_observed_at = table.now;
    syntax_outlines outlines;
    for (const auto& record : table.locks) {
        if (record.session == other_than)
            continue;
        if (!in.symbols.empty()) {
            const auto file = state.files.find(record.file);
            const auto& path = file != state.files.end() && file->second->present ? file->second->path : record.path;
            if (!std::ranges::any_of(in.symbols,
                                     [&](const auto& symbol) { return record.kind == lock_kind::entry ? related_path(symbol, path) : symbol == path; }))
                continue;
        }
        auto lock = lock_reply(record, state, out.version, outlines);
        if ((in.action == "session_observe" || in.action == "scope_observe") && !std::ranges::any_of(in.observations, [&](const auto& observation) {
                if (record.kind == lock_kind::entry)
                    return related_path(observation.range.path, lock.path);
                if (observation.range.path != lock.path)
                    return false;
                if (observation.whole || record.kind == lock_kind::file)
                    return true;
                const auto overlaps = [&](const auto& held) { return held.begin < observation.range.end && observation.range.begin < held.end; };
                return lock.valid && (lock.ranges ? std::ranges::any_of(*lock.ranges, overlaps) : overlaps(lock));
            }))
            continue;
        if (auto member = find_session(table.live, record.session); member != table.live.end() && member->touched)
            lock.idle_seconds = table.now >= member->touched ? table.now - member->touched : 0;
        coordination.locks.push_back(std::move(lock));
    }
}

// A session can release its explicit reservations. A call without a session names the reservations directly.
void local_node::impl::release_scopes(const node_request& in, scope_table& table, const source_state& state, node_reply& out) {
    if (in.session.empty() && in.symbols.empty())
        fail(nodes::code::invalid_record, "release without a session names the scopes to release");
    auto& results = out.coordination.get().releases.emplace();
    syntax_outlines outlines;
    auto release = [&](const std::string& symbol, auto match) {
        bool matched = false;
        std::erase_if(table.locks, [&](const lock_record& lock) {
            if (!match(lock))
                return false;
            matched = true;
            const bool mine = in.session.empty() || lock.session == in.session;
            auto held = lock_reply(lock, state, out.version, outlines);
            const bool remove = mine && lock.pending.empty();
            const auto status = !mine ? "held_by_other" : remove ? "released" : "active_write";
            results.push_back({symbol.empty() ? lock.scope : symbol, status, std::move(held)});
            return remove;
        });
        return matched;
    };
    if (in.symbols.empty() && !release({}, [&](const auto& lock) { return lock.session == in.session; }))
        results.push_back({{}, "not_held"});
    for (const auto& symbol : in.symbols) {
        std::string label = symbol;
        if (symbol.find('#') == std::string::npos && symbol.find(':') != std::string::npos) {
            if (release(symbol, [&](const auto& lock) { return lock.scope == symbol; }))
                continue;
            try {
                label = symbol_lock(state, symbol).scope;
            } catch (const error& e) {
                if (e.code == nodes::code::storage_failure)
                    throw;
            }
        }
        if (!release(symbol, [&](const auto& lock) { return lock.scope == label || lock.path == label; }))
            results.push_back({symbol, "not_held"});
    }
    if (!in.session.empty())
        named_session(table.live, in.session).touched = table.now;
}

void local_node::impl::acquire_scopes(const node_request& in, scope_table& table, const source_state& state, node_reply& out) {
    if (in.symbols.empty())
        fail(nodes::code::invalid_record, "acquire requires the scopes to hold");
    const bool recorded = !in.operation_input.empty();
    auto& coordination = out.coordination.get();
    if (coordination.session.empty()) {
        if (!recorded)
            fail(nodes::code::invalid_record, "opening a session to acquire scopes requires an operation");
        coordination.session = open_session(table.live, table.locks, in);
    }
    auto& member = named_session(table.live, coordination.session);
    check_parent(member, in.parent);
    coordination.parent = parent_name(member);
    const auto note = in.note.empty() ? member.note : in.note;
    syntax_outlines outlines;
    for (const auto& symbol : in.symbols) {
        auto wanted = symbol_lock(state, symbol);
        const auto wanted_range = lock_range(wanted, state, outlines);
        optional_ref<lock_record> covered;
        for (const auto& lock : table.locks) {
            const auto range = lock_range(lock, state, outlines);
            if (lock.session == coordination.session) {
                if (lock_covers(lock, range, wanted, wanted_range))
                    covered = std::cref(lock);
                continue;
            }
            if (!can_claim(lock, table.live, member.id) && locks_meet(lock, range, wanted, wanted_range)) {
                const auto file = state.files.find(lock.file);
                auto location =
                    range && file != state.files.end() ? lock_conflict_location(lock, std::cref(*file->second), range->scope) : lock_conflict_location(lock);
                refuse_edit("scope_conflict", wanted.scope + " overlaps " + locked_for(lock), in, head.value(), {std::move(location)});
            }
        }
        if (covered) {
            coordination.locks.push_back(lock_reply(covered->get(), state, out.version, outlines));
            coordination.locks.back().status = "covered_by";
            continue;
        }
        const auto reservations = std::ranges::count_if(table.locks, [](const auto& lock) { return lock.pending.empty(); });
        if (std::cmp_greater_equal(reservations, constants::scope_lock_limit))
            fail(nodes::code::resource_limit, "too many explicit reservations");
        wanted.session = coordination.session;
        wanted.note = note;
        wanted.version = out.version;
        table.locks.push_back(std::move(wanted));
        coordination.locks.push_back(lock_reply(table.locks.back(), state, out.version, outlines));
        coordination.locks.back().status = "added";
    }
    member.touched = table.now;
    if (recorded)
        record_outcome(in, out, in.operation_input);
}

static auto same_text(const source_file& before, const semantic::place& was, const source_file& after, const semantic::place& now) -> bool {
    return before.span(was.begin, was.end - was.begin) == after.span(now.begin, now.end - now.begin);
}

static auto same_extent(const source_file& before, const lock_extent& was, const source_file& after, const lock_extent& now) -> bool {
    return std::ranges::equal(was.ranges, now.ranges, [&](const auto& left, const auto& right) { return same_text(before, left, after, right); });
}

static auto meets_edit(const lock_extent& held, lock_kind kind, const edit& change) -> bool {
    if (kind == lock_kind::file || change.kind != edit_kind::edit)
        return true;
    const auto begin = change.offset, end = begin + change.count;
    if (kind == lock_kind::scope) {
        const auto guard_begin = held.scope.begin ? held.scope.begin - 1 : 0;
        return begin <= held.scope.end && end >= guard_begin;
    }
    if (kind == lock_kind::text)
        return std::ranges::any_of(held.ranges, [&](const auto& range) { return ranges_meet(range, {range.path, begin, end}); });
    return std::ranges::any_of(held.ranges, [&](const auto& range) {
        if (change.count)
            return begin < range.end && range.begin < end;
        return held.scope.begin < begin && begin < held.scope.end && range.begin <= begin && begin <= range.end;
    });
}

static auto contract_anchor(const source_file& file, const semantic::place& range) -> file_anchor {
    return {.file = file.id, .anchors = range_anchors(file, range.begin, range.end)};
}

static auto anchored(const file_anchor& anchor, const source_file& file) -> std::optional<semantic::place> { return anchored(anchor.anchors, file, false); }

static auto contract_text(const source_file& file, const semantic::place& range) -> std::string {
    auto text = excerpt(file, range).text.value_or("");
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

void local_node::impl::remember_contracts(const node_request& in, const std::vector<std::string>& heads, const std::string& event) {
    if (in.session.empty() || in.scope_hints.contracts.empty() || in.scope_hints.contract_revision != version(in.expected))
        return;
    const auto before = source.projection(in.expected), after = source.projection(heads);
    const auto key = "contracts";
    auto records = read_records<contract_change>(*db, key);
    auto anchor = [&](const semantic::place& range) -> std::optional<std::pair<file_anchor, std::string>> {
        const auto path = before->paths.find(range.path);
        if (path == before->paths.end() || path->second->size() != 1)
            return std::nullopt;
        const auto& stub = *before->files.at(*path->second->begin());
        if (stub.kind != "text")
            return std::nullopt;
        const auto loaded = materialize(*before, stub);
        const auto& file = loaded ? *loaded : stub;
        if (range.begin >= range.end || range.end > file.size())
            return std::nullopt;
        return std::pair{contract_anchor(file, range), contract_text(file, range)};
    };
    for (const auto& contract : in.scope_hints.contracts) {
        auto declaration = anchor(contract.declaration);
        if (!declaration || declaration->second.empty())
            continue;
        auto [location, original] = std::move(*declaration);
        std::string signature;
        const auto current = after->files.find(location.file);
        if (current != after->files.end() && current->second->present) {
            const auto loaded = materialize(*after, *current->second);
            const auto& file = loaded ? *loaded : *current->second;
            if (file.kind != "text")
                continue;
            const auto range = anchored(location, file);
            if (!range)
                continue;
            signature = contract_text(file, *range);
        }
        if (signature == original)
            continue;
        std::vector<file_anchor> callers;
        for (const auto& caller : contract.callers)
            if (auto selected = anchor(caller))
                callers.push_back(std::move(selected->first));
        if (callers.empty())
            continue;
        std::erase_if(records, [&](const auto& record) { return record.symbol == contract.symbol && record.path == contract.declaration.path; });
        records.push_back({.symbol = contract.symbol,
                           .path = contract.declaration.path,
                           .event = event,
                           .session = in.session,
                           .declaration = std::move(location),
                           .signature = std::move(signature),
                           .callers = std::move(callers)});
    }
    if (records.size() > constants::scope_reference_limit)
        records.erase(records.begin(), records.end() - static_cast<std::ptrdiff_t>(constants::scope_reference_limit));
    metadata(key, json::write(records));
}

void local_node::impl::check_contracts(const node_request& in, const std::vector<std::string>& prior) {
    if (in.action != "apply" || in.session.empty())
        return;
    if (prior == in.expected) {
        const auto current = version(prior);
        if (std::ranges::none_of(in.edits, [&](const auto& edit) { return !edit.observed_revision.empty() && edit.observed_revision != current; }))
            return;
    }
    const auto records = read_records<contract_change>(*db, "contracts");
    if (records.empty())
        return;
    const auto observed = source.projection(in.expected), latest = source.projection(prior);
    for (const auto& record : records) {
        if (record.session == in.session || !source.includes(prior, record.event))
            continue;
        for (const auto& caller : record.callers) {
            const auto file = observed->files.find(caller.file);
            if (file == observed->files.end() || !file->second->present || file->second->kind != "text")
                continue;
            const auto same_file = [&](const auto& edit) { return edit.path == file->second->path; };
            if (std::ranges::none_of(in.edits, same_file))
                continue;
            const auto loaded = materialize(*observed, *file->second);
            const auto range = anchored(caller, loaded ? *loaded : *file->second);
            if (!range)
                continue;
            const auto depends = [&](const auto& edit) {
                if (!same_file(edit) || !meets_edit({*range, {*range}}, lock_kind::scope, edit))
                    return false;
                const auto base = edit.observed_revision.empty() ? in.expected : selected_heads(edit.observed_revision);
                return !source.includes(base, record.event);
            };
            if (!std::ranges::any_of(in.edits, depends))
                continue;
            const auto& declaration = record.declaration;
            const auto& signature = record.signature;
            std::vector<source_excerpt> excerpts;
            const auto revised = latest->files.find(declaration.file);
            if (revised != latest->files.end() && revised->second->present) {
                const auto loaded_callee = materialize(*latest, *revised->second);
                const auto& callee = loaded_callee ? *loaded_callee : *revised->second;
                const auto changed = anchored(declaration, callee);
                if (!changed || contract_text(callee, *changed) != signature)
                    continue;
                excerpts.push_back(excerpt(callee, *changed));
            } else if (!signature.empty())
                continue;
            const auto revised_caller = latest->files.find(caller.file);
            if (revised_caller != latest->files.end() && revised_caller->second->present) {
                const auto loaded_caller = materialize(*latest, *revised_caller->second);
                const auto& current = loaded_caller ? *loaded_caller : *revised_caller->second;
                if (auto shown = anchored(caller, current))
                    excerpts.push_back(excerpt(current, std::move(*shown)));
            }
            refuse_edit("callee_contract_changed",
                        "A callee declaration changed in " + record.path + "\n" + (signature.empty() ? "The declaration was removed." : signature), in, prior,
                        std::move(excerpts));
        }
    }
}

void local_node::impl::check_scope_locks(const node_request& in, const std::vector<std::string>& prior, std::span<const std::string> unlocated) {
    if (in.action != "apply")
        return;
    auto records = scope_locks();
    const auto live = sessions();
    // A session's own scopes never stand in its way, and text outside every held scope is free to edit.
    std::erase_if(records, [&](const auto& record) { return can_claim(record, live, in.session); });
    if (records.empty())
        return;
    auto current = source.projection(prior);
    auto observed = source.projection(in.expected);
    std::map<std::string, std::vector<std::size_t>, std::less<>> edits;
    for (std::size_t i = 0; i < in.edits.size(); ++i) {
        const auto& edit = in.edits[i];
        if (edit.kind == edit_kind::edit && !edit.count && edit.text.empty())
            continue;
        if (!edit.path.empty())
            edits[edit.path].push_back(i);
        if ((edit.kind == nodes::edit_kind::move || edit.kind == nodes::edit_kind::directory_move) && !edit.target.empty())
            edits[edit.target].push_back(i);
    }
    for (const auto& path : unlocated)
        edits.try_emplace(path);
    syntax_outlines outlines;
    for (const auto& record : records) {
        const auto kind = record.kind;
        std::vector<std::string> paths;
        if (kind == lock_kind::entry)
            paths = overlapping_paths(edits, record.path);
        else {
            // A scope follows its file identity. Entries separately reserve either side of a pending move.
            for (const auto& picture : {std::cref(*observed), std::cref(*current)}) {
                const auto& files = picture.get().files;
                auto file = files.find(record.file);
                if (file != files.end() && file->second->present)
                    std::ranges::copy(overlapping_paths(edits, file->second->path), std::back_inserter(paths));
            }
            paths = vector_set(std::move(paths));
        }
        if (paths.empty())
            continue;
        if (kind == lock_kind::entry)
            refuse_edit("scope_conflict", "edit touches path entry " + locked_for(record), in, prior, {lock_conflict_location(record)});
        bool file_is_held = false;
        if (!unlocated.empty()) {
            file_is_held = kind == lock_kind::file && std::ranges::any_of(paths, [&](const auto& path) { return std::ranges::contains(unlocated, path); });
            if (!file_is_held && std::ranges::all_of(paths, [&](const auto& path) { return edits.at(path).empty(); }))
                continue;
        }
        auto now = lock_range(record, *current, outlines);
        auto base = current == observed ? now : lock_range(record, *observed, outlines);
        auto feedback = [&](optional_ref<edit> change = std::nullopt) {
            auto active = current->files.find(record.file);
            if (!now || active == current->files.end())
                return std::vector<source_excerpt>{lock_conflict_location(record)};
            auto held = materialize(*current, *active->second);
            const auto& file = held ? *held : *active->second;
            if (kind != lock_kind::container_skeleton)
                return std::vector<source_excerpt>{lock_conflict_location(record, std::cref(file), now->scope)};
            std::vector<source_excerpt> ranges;
            for (std::size_t i = 0; i < now->ranges.size(); ++i) {
                if (!change || !base || base->ranges.size() != now->ranges.size() || meets_edit({base->scope, {base->ranges[i]}}, kind, change->get()))
                    ranges.push_back(lock_conflict_location(record, std::cref(file), now->ranges[i]));
            }
            return ranges;
        };
        if (file_is_held)
            refuse_edit("scope_conflict", "edit touches " + locked_for(record), in, prior, feedback());
        if (!now || !base)
            refuse_edit("stale_scope", "edit base predates a held scope; read the returned revision and retry", in, prior, feedback());
        auto touches = [&](const edit& change) {
            if (kind == lock_kind::text && change.kind == edit_kind::edit && !change.count) {
                auto file = source.materialize(record.file, in.expected);
                if (file && change.offset <= file->size()) {
                    const auto [left, right] = range_anchors(*file, change.offset, change.offset);
                    if (left == record.anchors.left && right == record.anchors.right)
                        return !record.merge || !merges_at_anchor(*file, change);
                }
            }
            return meets_edit(*base, kind, change);
        };
        for (const auto& path : paths)
            for (auto index : edits.at(path)) {
                // Every move touching this file changes its path or destination; only a disjoint range edit can pass.
                if (touches(in.edits[index]))
                    refuse_edit("scope_conflict", "edit overlaps " + locked_for(record), in, prior, feedback(std::cref(in.edits[index])));
            }
    }
}

// An apply observed an older version than the head when another write landed in between. Such an edit still lands
// unless the smallest scope enclosing it changed in between; then the caller reads again instead of writing over
// text it never saw.
void local_node::impl::check_observed(const node_request& in, const std::vector<std::string>& prior) {
    if (in.action == "apply")
        check_observed_edits(in, in.edits, in.expected, prior);
}

void local_node::impl::check_observed_edits(const node_request& in, std::span<const edit> edits, const std::vector<std::string>& observed_heads,
                                            const std::vector<std::string>& prior) {
    // Whole-file changes join as recorded conflicts instead; only text edits have a scope to go stale.
    if (prior == observed_heads || std::ranges::none_of(edits, [](const auto& edit) { return edit.kind == nodes::edit_kind::edit; }))
        return;
    auto current = source.projection(prior);
    auto observed = source.projection(observed_heads);
    const auto references = scope_references();
    syntax_outlines outlines;
    const auto head = revision_label(version(prior)), seen = revision_label(version(observed_heads));
    for (const auto& edit : edits) {
        if (edit.kind != nodes::edit_kind::edit)
            continue;
        const auto& chosen = selected_file(*observed, edit);
        auto held = materialize(*observed, chosen);
        const auto& file = held ? *held : chosen;
        const auto begin = edit.offset, end = edit.offset + edit.count;
        const auto outline = parsed_outline(file, outlines);
        const auto scope = syntax::is_manifest(file.path) || (outline && text_in_import_prefix(file, outline->get(), edit))
                               ? std::nullopt
                               : scope_for_edit(file, edit, references, outlines);
        const auto name = scope ? std::optional{scope->scope} : std::nullopt;
        const auto what = name.value_or(file.path);
        auto stale = [&](std::vector<source_excerpt> ranges) {
            const auto observed_name = seen.empty() ? "the observed revision" : seen;
            refuse_edit("stale_scope", what + " changed after " + observed_name + "; read it at " + head + " and retry", in, prior, std::move(ranges));
        };
        auto now = current->files.find(file.id);
        if (now == current->files.end() || !now->second->present)
            stale({{.range = {file.path}, .scope = name}});
        auto updated = materialize(*current, *now->second);
        const auto& target = updated ? *updated : *now->second;
        auto fallback = [&](std::uint64_t first, std::uint64_t last) {
            auto projected = project_interval(file, target, first, last);
            return projected ? excerpt(target, std::move(*projected), name) : source_excerpt{.range = {target.path}, .scope = name};
        };
        // Without an enclosing scope only the replaced characters matter: the edit is stale when one of them is gone.
        if (!scope) {
            for (auto [from, to] : missing_intervals(file, target))
                if (from < end && to > begin)
                    stale({fallback(begin, end)});
            continue;
        }
        auto was = lock_range(*scope, *observed, outlines), now_range = lock_range(*scope, *current, outlines);
        if (!was || !now_range || !same_extent(file, *was, target, *now_range)) {
            std::vector<source_excerpt> ranges;
            if (now_range)
                for (const auto& range : now_range->ranges)
                    ranges.push_back(excerpt(target, range, name));
            if (ranges.empty())
                ranges.push_back(was ? fallback(was->scope.begin, was->scope.end) : fallback(begin, end));
            stale(std::move(ranges));
        }
    }
}

void local_node::impl::resolve_observed_edits(node_request& in, const std::vector<std::string>& prior) {
    std::map<std::string, std::vector<std::string>, std::less<>> frontiers;
    std::vector<std::string> parents;
    for (const auto& edit : in.edits) {
        if (edit.observed_revision.empty()) {
            if (edit.kind != edit_kind::create && edit.kind != edit_kind::binary_create)
                fail("observation_required", "read " + edit.path + " before editing it");
            parents.insert(parents.end(), in.expected.begin(), in.expected.end());
            continue;
        }
        auto [found, inserted] = frontiers.try_emplace(edit.observed_revision);
        if (inserted) {
            found->second = selected_heads(edit.observed_revision);
            parents.insert(parents.end(), found->second.begin(), found->second.end());
        }
    }
    in.expected = source.frontier(std::move(parents));
    const auto joined = source.projection(in.expected);
    const auto current = source.projection(prior);
    statement observed{*db, "SELECT 1 FROM session_observations WHERE session=?1 AND file=?2 AND revision=?3 AND path=?4 "
                            "AND ((?5=1 AND first<=?6 AND last>=?7) OR whole=1) LIMIT 1"};
    for (auto [index, edit] : in.edits | std::views::enumerate) {
        if (edit.observed_revision.empty())
            continue;
        const bool range_edit = edit.kind == edit_kind::edit;
        const auto& observed_path = edit.observed_path.empty() ? edit.path : edit.observed_path;
        observed.reset();
        observed.text(1, in.session);
        observed.text(2, edit.document);
        observed.text(3, edit.observed_revision);
        observed.text(4, observed_path);
        observed.number(5, range_edit);
        observed.number(6, edit.offset);
        observed.number(7, edit.offset + edit.count);
        if (!observed.next())
            fail("observation_required", "read the target range of " + edit.path);
        const auto& base = frontiers.at(edit.observed_revision);
        const auto before = source.projection(base);
        const auto& was = before->path(observed_path);
        const auto latest = current->files.find(edit.document);
        const auto mapped = joined->files.find(edit.document);
        const auto visible = current->paths.find(edit.path);
        auto stale = [&] {
            source_excerpt current_source{.range = {edit.path}};
            if (latest != current->files.end() && latest->second->present) {
                auto updated = materialize(*current, *latest->second);
                const auto& target = updated ? *updated : *latest->second;
                current_source.range.path = target.path;
                if (target.kind == "text") {
                    if (!range_edit)
                        current_source = excerpt(target, {target.path, 0, target.size()});
                    else if (auto observed_file = source.materialize(was.id, base)) {
                        const auto start = std::min(edit.offset, observed_file->size());
                        const auto end = start + std::min(edit.count, observed_file->size() - start);
                        if (auto range = project_interval(*observed_file, target, start, end))
                            current_source = excerpt(target, std::move(*range));
                    }
                }
            }
            refuse_edit("stale_scope", "the observed source changed in " + edit.path + "; review the returned revision", in, prior,
                        {std::move(current_source)});
        };
        if (was.id != edit.document || latest == current->files.end() || !latest->second->present || mapped == joined->files.end() ||
            !mapped->second->present || visible == current->paths.end() || visible->second->size() != 1 || !visible->second->contains(edit.document))
            stale();
        if (!range_edit) {
            if (was.digest != latest->second->digest || was.path != latest->second->path || was.executable != latest->second->executable)
                stale();
            edit.document.clear();
            continue;
        }
        check_observed_edits(in, std::span{in.edits}.subspan(static_cast<std::size_t>(index), 1), base, prior);
        if (base != in.expected) {
            auto file = source.materialize(was.id, base);
            auto target = source.materialize(was.id, in.expected);
            if (edit.offset > file->size() || edit.count > file->size() - edit.offset)
                fail(nodes::code::invalid_record, "edit exceeds its observed source");
            const auto first = edit.count     ? target->position(file->at(edit.offset))
                               : !edit.offset ? std::optional<std::uint64_t>{0}
                                              : target->position(file->at(edit.offset - 1));
            if (!first)
                stale();
            const auto offset = *first + (!edit.count && edit.offset ? 1 : 0);
            if (offset > target->size() || edit.count > target->size() - offset || file->span(edit.offset, edit.count) != target->span(offset, edit.count))
                stale();
            edit.offset = offset;
        }
    }
}

// History actions move text without edits naming it, so their locks are checked on the result: a lock not presented
// must cover the same characters after the action as before it.
void local_node::impl::check_history_locks(const node_request& in, const std::vector<std::string>& prior, const std::vector<std::string>& heads) {
    if (in.action == "apply" || prior == heads)
        return;
    auto records = scope_locks(std::cref(prior));
    const auto live = sessions();
    std::erase_if(records, [&](const auto& record) { return can_claim(record, live, in.session); });
    if (records.empty())
        return;
    auto before = source.projection(prior);
    auto after = source.projection(heads);
    syntax_outlines outlines;
    auto refuse = [&](const lock_record& record) {
        const auto file = before->files.find(record.file);
        const auto range = lock_range(record, *before, outlines);
        auto location =
            range && file != before->files.end() ? lock_conflict_location(record, std::cref(*file->second), range->scope) : lock_conflict_location(record);
        refuse_edit("scope_conflict", "This operation changes " + locked_for(record), in, prior, {std::move(location)});
    };
    auto properties = [](const source_file& file) { return std::tie(file.path, file.kind, file.digest, file.executable); };
    for (const auto& record : records) {
        if (record.kind == lock_kind::entry) {
            const auto& path = record.path;
            auto contents = [&](const source_state& state) {
                std::map<std::string_view, decltype(properties(std::declval<const source_file&>()))> files;
                for (const auto& place : overlapping_paths(state.paths, path))
                    for (const auto& id : *state.paths.at(place))
                        files.emplace(id, properties(*state.files.at(id)));
                return files;
            };
            if (contents(*before) != contents(*after))
                refuse(record);
            continue;
        }
        auto old_file = before->files.find(record.file), new_file = after->files.find(record.file);
        const bool had = old_file != before->files.end() && old_file->second->present;
        const bool has = new_file != after->files.end() && new_file->second->present;
        if (had != has)
            refuse(record);
        if (!had)
            continue;
        if (record.kind == lock_kind::file) {
            if (properties(*old_file->second) != properties(*new_file->second))
                refuse(record);
            continue;
        }
        if (old_file->second->path != new_file->second->path || old_file->second->kind != new_file->second->kind ||
            old_file->second->executable != new_file->second->executable)
            refuse(record);
        auto was = lock_range(record, *before, outlines), now = lock_range(record, *after, outlines);
        if (!was || !now)
            refuse(record);
        auto old_held = materialize(*before, *old_file->second), new_held = materialize(*after, *new_file->second);
        if (!same_extent(old_held ? *old_held : *old_file->second, *was, new_held ? *new_held : *new_file->second, *now))
            refuse(record);
    }
}

void local_node::impl::hold_scopes(const node_request& in, const std::vector<std::string>& prior, const std::vector<std::string>& heads,
                                   const std::string& event) {
    if (!in.hold || event.empty() || in.action != "apply")
        return;
    auto records = scope_locks();
    const auto live = sessions();
    const auto observed = source.projection(in.expected);
    const auto after = source.projection(heads);
    const auto current = version(heads);
    syntax_outlines outlines;
    auto conflicts = [&](const lock_record& wanted) -> optional_ref<lock_record> {
        const auto was = lock_range(wanted, *observed, outlines), now = lock_range(wanted, *after, outlines);
        for (const auto& other : records) {
            if (can_claim(other, live, in.session))
                continue;
            if (wanted.kind != lock_kind::entry && other.kind != lock_kind::entry && wanted.file != other.file)
                continue;
            const bool merging = wanted.kind == lock_kind::text && other.kind == lock_kind::text && wanted.merge && other.merge &&
                                 wanted.anchors.left == other.anchors.left && wanted.anchors.right == other.anchors.right;
            if (!merging &&
                (locks_meet(other, lock_range(other, *observed, outlines), wanted, was) || locks_meet(other, lock_range(other, *after, outlines), wanted, now)))
                return std::cref(other);
        }
        return {};
    };
    auto reserve = [&](lock_record wanted) {
        if (const auto other = conflicts(wanted))
            refuse_edit("scope_conflict", "edit overlaps " + locked_for(other->get()), in, prior, {lock_conflict_location(other->get())});
        const auto was = lock_range(wanted, *observed, outlines), now = lock_range(wanted, *after, outlines);
        for (auto& existing : records) {
            if (existing.session != in.session)
                continue;
            if (existing.pending.empty() || !lock_covers(existing, lock_range(existing, *observed, outlines), wanted, was) ||
                !lock_covers(existing, lock_range(existing, *after, outlines), wanted, now))
                continue;
            existing.pending.push_back(event);
            return;
        }
        wanted.session = in.session;
        wanted.note = in.intent.substr(0, 200);
        wanted.version = current;
        wanted.pending = {event};
        records.push_back(std::move(wanted));
    };

    const auto& batch = get(event, "batch");
    std::map<std::tuple<std::string, element, element>, std::vector<fragment>> inserted;
    std::size_t ordinal = 0;
    for (const auto& effect : batch.at("effects").list()) {
        if (effect.at("type").text() == "insert") {
            auto key = std::tuple{effect.at("file").text(), element::decode(effect.at("left")), element::decode(effect.at("right"))};
            inserted[std::move(key)].push_back(
                {source.operation_effect(batch.at("author").text(), in.operation, ordinal), 0, scalar_count(effect.at("text").text())});
        }
        ++ordinal;
    }
    const auto references = scope_references();
    for (const auto& change : in.edits) {
        using enum edit_kind;
        if (change.kind == create || change.kind == binary_create || change.kind == remove || change.kind == move || change.kind == directory_move)
            reserve(entry_lock(change.path, change.kind == directory_move));
        if (change.kind == move || change.kind == directory_move)
            reserve(entry_lock(change.target, change.kind == directory_move));
        if (change.kind == create || change.kind == binary_create || change.kind == directory_move)
            continue;
        const auto& selected = selected_file(*observed, change);
        if (change.kind != edit) {
            reserve(file_lock(selected));
            continue;
        }
        if (!change.count && change.text.empty())
            continue;
        auto material = materialize(*observed, selected);
        const auto& file = material ? *material : selected;
        const bool manifest = syntax::is_manifest(file.path);
        const auto outline = parsed_outline(file, outlines);
        auto scope =
            manifest || (outline && text_in_import_prefix(file, outline->get(), change)) ? std::nullopt : scope_for_edit(file, change, references, outlines);
        if (scope && lock_range(*scope, *after, outlines) && !conflicts(*scope)) {
            reserve(std::move(*scope));
            continue;
        }
        const auto last = change.offset + change.count;
        auto spans = file.span(change.offset, change.count);
        auto anchors = range_anchors(file, change.offset, last);
        const auto add = inserted.find({file.id, anchors.left, anchors.right});
        if (add != inserted.end())
            spans.insert(spans.end(), add->second.begin(), add->second.end());
        reserve(text_lock(file, change.offset, std::move(spans), std::move(anchors), merges_at_anchor(file, change)));
    }
    save_locks(records);
}

auto local_node::impl::edit_reach(const node_request& in, const std::vector<std::string>& heads, const std::string& event) -> std::string {
    if (in.edits.empty())
        return {};
    bool body_only = std::ranges::all_of(in.edits, [](const auto& edit) { return edit.kind == nodes::edit_kind::edit; });
    if (!body_only)
        return "declaration_touched";
    auto observed = source.projection(in.expected);
    auto after = source.projection(heads);
    // Classify only this contribution, even if the committed frontier contains other edits.
    auto written = heads.size() == 1 ? after : source.projection({event});
    const auto references = scope_references();
    syntax_outlines outlines;
    std::unordered_map<std::string, bool> directive_changes;
    bool syntax_body = false;
    for (const auto& edit : in.edits) {
        const auto& selected = selected_file(*observed, edit);
        auto held = materialize(*observed, selected);
        const auto& file = held ? *held : selected;
        const auto begin = edit.offset, end = edit.offset + edit.count;
        if (std::ranges::any_of(references, [&](const auto& reference) {
                if (reference.file != file.id || reference.kind != reference_kind::ffi_boundary)
                    return false;
                const auto range = anchored(reference, file);
                return range && begin <= range->end && range->begin <= end;
            }))
            return "ffi_boundary_touched";
        if (!body_only)
            continue;
        const auto scope = locate_edit_scope(file, references, parsed_outline(file, outlines), begin, end, true);
        if (!scope) {
            body_only = false;
            continue;
        }
        syntax_body = syntax_body || !scope->reference;
        if (syntax::tracks_directives(file.path)) {
            auto [entry, inserted] = directive_changes.try_emplace(file.id, false);
            if (inserted) {
                optional_ref<source_file> stub;
                if (auto found = written->files.find(file.id); found != written->files.end())
                    stub = std::cref(*found->second);
                else if (auto hidden = written->hidden.find(file.id); hidden != written->hidden.end())
                    stub = std::cref(*hidden->second);
                if (stub && stub->get().digest != file.digest) {
                    const auto updated = materialize(*written, stub->get());
                    const auto& next = updated ? *updated : stub->get();
                    const auto cached = outlines.find(outline_key(file));
                    const auto directives = cached == outlines.end() ? syntax::parsed_file{file.path, file.content()}.analyze(false) : syntax::outline{};
                    const auto& before_analysis = cached == outlines.end() ? directives : cached->second;
                    const auto next_analysis = syntax::parsed_file{next.path, next.content()}.analyze(false);
                    if (!before_analysis.directives.empty() || !next_analysis.directives.empty())
                        entry->second =
                            directives_changed(file, before_analysis, next, next_analysis, missing_intervals(file, next), missing_intervals(next, file));
                }
            }
            body_only = !entry->second;
        }
    }
    if (body_only)
        for (const auto& edit : in.edits) {
            const auto& selected = selected_file(*observed, edit);
            auto found = written->files.find(selected.id);
            if (found == written->files.end() || found->second->digest == selected.digest)
                continue;
            auto held = materialize(*observed, selected);
            auto next_held = materialize(*written, *found->second);
            const auto& before_file = held ? *held : selected;
            const auto& after_file = next_held ? *next_held : *found->second;
            const auto before_outline = parsed_outline(before_file, outlines);
            const auto after_outline = parsed_outline(after_file, outlines);
            if (before_outline && after_outline && !same_declarations(*before_outline, before_file.content(), *after_outline, after_file.content())) {
                body_only = false;
                break;
            }
        }
    if (body_only)
        return syntax_body ? "syntax_body_only" : "body_only";
    return "declaration_touched";
}
} // namespace nodes
