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
    if (session.empty())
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
    // An ended handle owns no scope, including those of its reverted writes that a redo would otherwise restore.
    auto locks = read_records<lock_record>(*db, "scope_locks");
    // Its writes still owe a notice to the handles that read what they changed; with no handle left open, nobody is owed one.
    auto closed = read_records<lock_record>(*db, "closed_writes");
    auto remaining = sessions();
    // A direction counts as used when its last handle was.
    for (const auto& member : remaining)
        if (ended.contains(member.id))
            if (auto where = session_direction(member.id); !where.empty() && direction_head(where))
                use_direction(where, member.touched);
    std::erase_if(remaining, [&](const auto& member) { return ended.contains(member.id); });
    if (remaining.empty())
        closed.clear();
    else
        for (const auto& lock : locks)
            if (ended.contains(lock.session) && !lock.pending.empty())
                closed.push_back(lock);
    metadata("closed_writes", json::write(closed));
    if (std::erase_if(locks, [&](const auto& lock) { return ended.contains(lock.session); }) != 0)
        metadata("scope_locks", json::write(locks));
    auto notices = read_records<notice_record>(*db, "session_notices");
    if (std::erase_if(notices, [&](const auto& notice) { return ended.contains(notice.session); }) != 0)
        metadata("session_notices", json::write(notices));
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

void local_node::impl::use_direction(const std::string& name, std::uint64_t at, std::optional<std::uint64_t> idle) {
    const auto key = "direction-used:" + name;
    const auto saved = coordination(key);
    if (saved && !idle && saved->at("at").number() >= at)
        return;
    const auto kept = idle ? *idle : saved ? saved->at("idle").number() : constants::session_idle_seconds;
    metadata(key, codec::encode(value::map{{"at", std::max(at, saved && !idle ? saved->at("at").number() : 0)}, {"idle", kept}}));
}

// When each direction may be reclaimed: its idle limit after its last use or that of a handle bound to it, and never before
// such a handle expires.
auto local_node::impl::direction_deadlines() -> std::map<std::string, std::uint64_t, std::less<>> {
    std::map<std::string, std::uint64_t, std::less<>> out;
    const auto live = sessions();
    for (const auto& [name, _] : direction_heads()) {
        const auto saved = coordination("direction-used:" + name);
        auto at = saved ? saved->at("at").number() : clock_now();
        const auto idle = saved ? saved->at("idle").number() : constants::session_idle_seconds;
        auto deadline = at + idle;
        for (const auto& session : live)
            if (session_direction(session.id) == name)
                deadline = std::max({deadline, session.touched + idle, session.touched + session.idle});
        out.emplace(name, deadline);
    }
    return out;
}

// A direction nobody wrote to or worked on for its idle limit is dropped; contributions already adopted stay on the main line.
void local_node::impl::reclaim_directions() {
    const auto now = clock_now();
    auto due = [now](const auto& entry) { return entry.second <= now; };
    if (std::ranges::none_of(direction_deadlines(), due))
        return;
    transaction tx{*db};
    refresh_external();
    statement drop{*db, "DELETE FROM directions WHERE name=?1"};
    statement forget{*db, "DELETE FROM metadata WHERE name=?1"};
    for (const auto& [name, deadline] : direction_deadlines()) {
        if (deadline > now)
            continue;
        drop.text(1, name);
        drop.next();
        drop.reset();
        forget.text(1, "direction-used:" + name);
        forget.next();
        forget.reset();
    }
    tx.commit();
}

void local_node::impl::expire_sessions() {
    reclaim_directions();
    const auto now = clock_now();
    auto expired = [now](const session_record& session) { return now >= session.touched && now - session.touched >= session.idle; };
    if (std::ranges::none_of(sessions(), expired))
        return;
    // Commit expiration before serving the next request, even if that request itself is refused.
    transaction tx{*db};
    refresh_external();
    auto live = sessions();
    std::set<std::string, std::less<>> ended;
    for (const auto& session : live)
        if (expired(session))
            ended.insert(session.id);
    if (ended.empty())
        return;
    // Like close, expiry releases every scope the handle holds; its contributions stay in history.
    std::erase_if(live, [&](const auto& member) { return ended.contains(member.id); });
    forget_sessions(ended);
    save_sessions(live);
    tx.commit();
}

auto local_node::impl::open_session(std::vector<session_record>& live, std::vector<lock_record>& locks, const std::string& parent, const node_request& in,
                                    const std::string& asked) -> std::string {
    if (std::cmp_greater_equal(live.size(), constants::session_limit)) {
        // The stalest handle holding nothing makes room before any holder is refused.
        auto stalest = live.end();
        for (auto it = live.begin(); it != live.end(); ++it)
            if (it->id != parent && !holds_locks(locks, it->id) && (stalest == live.end() || it->touched < stalest->touched))
                stalest = it;
        if (stalest == live.end())
            fail(nodes::code::resource_limit, "too many open handles; end finished agents");
        close_members(live, locks, {stalest->id}, "evicted");
    }
    // A name is never issued twice: receipts are found again by session name and operation number.
    auto seed = in.operation.empty() ? hex(random_bytes(32)) : in.operation + ":" + in.agent;
    std::string id;
    for (std::uint64_t attempt = 0;; ++attempt) {
        id = mnemonic::phrase(content::hash_of(seed + ":session:" + std::to_string(attempt)).str());
        if (!coordination("session-name:" + id) && find_session(live, id) == live.end())
            break;
    }
    // A handle works where the call put it, else where its parent works.
    auto where = !asked.empty() ? asked : parent.empty() ? std::string{} : session_direction(parent);
    metadata("session-name:" + id, codec::encode(value::map{{"parent", parent}, {"direction", where}}));
    live.push_back(
        {.id = id, .note = in.note, .parent = parent, .touched = clock_now(), .idle = in.session_idle ? in.session_idle : constants::session_idle_seconds});
    return id;
}

auto local_node::impl::bound_session(const std::vector<session_record>& live, const std::string& agent) -> std::optional<std::string> {
    const auto saved = coordination("session-agent:" + agent);
    if (!saved)
        return std::nullopt;
    auto id = saved->at("id").text();
    if (find_session(live, id) == live.end())
        return std::nullopt;
    return id;
}

// Whether a child's handle is a child of its parent agent's current handle.
auto local_node::impl::follows_parent(const std::vector<session_record>& live, const std::string& id, const std::string& parent_agent) -> bool {
    auto parent = bound_session(live, parent_agent);
    return parent && find_session(live, id)->parent == *parent;
}

auto local_node::impl::bind_session(const node_request& in, scope_table& table) -> std::string {
    // The direction the call names belongs to the calling agent, not to a parent opened on its behalf.
    auto bind = [&](const std::string& agent, const std::string& parent, const std::string& asked) {
        auto id = open_session(table.live, table.locks, parent, in, asked);
        metadata("session-agent:" + agent, codec::encode(value::map{{"id", id}}));
        return id;
    };
    const bool child = !in.parent_agent.empty() && in.parent_agent != in.agent;
    auto bound = bound_session(table.live, in.agent);
    if (bound && (!child || follows_parent(table.live, *bound, in.parent_agent)))
        return *bound;
    // A sub-agent's handle is a child of its parent agent's handle, opened first when the parent has made no call yet.
    std::string parent;
    if (child)
        parent = bound_session(table.live, in.parent_agent).value_or("");
    if (child && parent.empty())
        parent = bind(in.parent_agent, {}, {});
    if (!bound)
        return bind(in.agent, parent, direction);
    // A grandchild's first call opened this handle as a root before its own parent was known, or the parent's handle went
    // idle and the parent now has another. Attach it to the parent's current handle unless that descends from it.
    for (auto ancestor = parent; !ancestor.empty();) {
        if (ancestor == *bound)
            return *bound;
        auto open = find_session(table.live, ancestor);
        ancestor = open != table.live.end() ? open->parent : session_parent(ancestor).value_or("");
    }
    find_session(table.live, *bound)->parent = parent;
    metadata("session-name:" + *bound, codec::encode(value::map{{"parent", parent}, {"direction", session_direction(*bound)}}));
    return *bound;
}

// A person's prompt belongs to the root of the agent tree; every handle below it refers to it until the next one.
void local_node::impl::record_prompt(const std::string& session, const std::string& text) {
    auto root = session;
    while (auto parent = session_parent(root))
        root = *parent;
    const auto digest = digest_of(text);
    metadata("prompt:" + digest, codec::encode(value::map{{"text", text}}));
    metadata("session-prompt:" + root, codec::encode(value::map{{"digest", digest}}));
}

auto local_node::impl::session_prompt(const std::string& session) -> std::string {
    for (std::optional<std::string> at = session; at; at = session_parent(*at))
        if (const auto saved = coordination("session-prompt:" + *at))
            return saved->at("digest").text();
    return {};
}

auto local_node::impl::writing_session(const node_request& in) -> std::string {
    auto live = sessions();
    if (in.session.empty())
        fail(nodes::code::invalid_record, "a write that holds scopes names its handle");
    auto found = find_session(live, in.session);
    if (found == live.end())
        fail("session_not_found", "no open handle " + in.session + "; it was closed or went idle");
    found->touched = found->written = clock_now();
    save_sessions(live);
    return in.session;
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
    if (file.kind != content::kind::text || !syntax::supports(file.path))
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
        return lock_extent{.scope = {file.path, 0, file.kind == content::kind::text ? file.size() : 0}};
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
    auto text = lock.scope + ", held by handle " + lock.session + (lock.note.empty() ? std::string{} : " for " + lock.note);
    if (lock.kind != lock_kind::entry)
        text += "; change something else, or wait_for " + lock.scope + " to return when it is released";
    return text;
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
            .kind = lock.kind == lock_kind::file    ? semantic::lock_extent::file
                    : lock.kind != lock_kind::entry ? semantic::lock_extent::scope
                    : lock.prefix.value_or(false)   ? semantic::lock_extent::prefix
                                                    : semantic::lock_extent::pending_path,
            .ranges = range && pieces ? std::optional{std::move(range->ranges)} : std::nullopt,
            .since = lock.version.empty() ? std::nullopt : std::optional{revision_label(lock.version)}};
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

// Where each scalar of UTF-8 text starts, and where each line ends and the next begins. Lines end at \n, \r\n or a lone \r, as
// syntax::next_line has them.
struct scalar_index {
    std::vector<std::size_t> bytes;
    // The scalar offset of each line break, and of the line after it.
    std::vector<std::uint64_t> ends, starts;

    explicit scalar_index(std::string_view text) {
        for (std::size_t byte = 0; byte < text.size(); ++byte) {
            if ((static_cast<unsigned char>(text[byte]) & 0xc0) == 0x80)
                continue;
            if (text[byte] == '\r' || (text[byte] == '\n' && (byte == 0 || text[byte - 1] != '\r')))
                ends.push_back(bytes.size());
            if (text[byte] == '\n' || (text[byte] == '\r' && (byte + 1 == text.size() || text[byte + 1] != '\n')))
                starts.push_back(bytes.size() + 1);
            bytes.push_back(byte);
        }
        bytes.push_back(text.size());
    }
    auto size() const -> std::uint64_t { return bytes.size() - 1; }
    // The byte where a scalar starts, or the text's size past its end.
    auto byte(std::uint64_t offset) const -> std::size_t { return bytes[std::min(offset, size())]; }
    // The 1-based line holding a scalar offset; a line break belongs to the line it ends.
    auto line_of(std::uint64_t offset) const -> std::uint64_t {
        return static_cast<std::uint64_t>(std::ranges::upper_bound(starts, offset) - starts.begin()) + 1;
    }
    // The scalar range of a 1-based line without its line break.
    auto line(std::uint64_t number) const -> std::optional<std::pair<std::uint64_t, std::uint64_t>> {
        if (number == 0 || number > starts.size() + 1)
            return {};
        return std::pair{number == 1 ? std::uint64_t{0} : starts[number - 2], number <= ends.size() ? ends[number - 1] : size()};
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
        if (file.kind != content::kind::text || range.begin >= range.end || range.end > file.size())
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
        if (file.kind != content::kind::text || range.begin >= range.end || range.end > file.size())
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
        if (after_stub->kind != content::kind::text) {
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
            before_it->second->kind != content::kind::text || after_it->second->kind != content::kind::text) {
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

// The interval of `to` from the first to the last character of `range` that `to` still has; an empty range keeps its place after
// the character before it.
static auto inner_interval(const source_file& from, const source_file& to, const semantic::place& range) -> std::optional<semantic::place> {
    for (auto begin = range.begin; begin < range.end; ++begin)
        if (const auto first = to.position(from.at(begin)))
            for (auto end = range.end; end-- > begin;)
                if (const auto last = to.position(from.at(end)))
                    return semantic::place{to.path, *first, *last + 1};
    for (auto at = range.begin; at-- > 0;)
        if (const auto found = to.position(from.at(at)))
            return semantic::place{to.path, *found + 1, *found + 1};
    return semantic::place{to.path, 0, 0};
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
                if (from.kind != content::kind::text || place.end > from.size())
                    continue;
                auto [older, load] = historical.try_emplace({file.id, observation.revision});
                if (load)
                    older->second = source.materialize(file.id, selected_heads(observation.revision));
                if (!older->second || older->second->kind != content::kind::text)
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
    if (file.kind != content::kind::text)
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
            if (file->kind == content::kind::text) {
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
    if (file.kind == content::kind::text) {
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
    // A read of the whole file supersedes every other read of it.
    if (entry.whole) {
        statement forget{*db, "DELETE FROM session_observations WHERE session=?1 AND file=?2"};
        forget.text(1, session);
        forget.text(2, file.id);
        forget.next();
    }
    statement add{*db, "INSERT OR REPLACE INTO session_observations(session,file,path,revision,first,last,whole) VALUES(?1,?2,?3,?4,?5,?6,?7)"};
    add.text(1, session);
    add.text(2, file.id);
    add.text(3, file.path);
    add.text(4, revision);
    add.number(5, range.begin);
    add.number(6, last);
    add.number(7, entry.whole);
    add.next();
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
    if (file.kind != content::kind::text || !syntax::supports(path))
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
        std::vector<std::reference_wrapper<const syntax::scope>> named;
        for (const auto& scope : outline.scopes) {
            if ((broad_scope(scope.kind) && scope.kind != "namespace") || scope.name.empty() || scope.name == "anonymous")
                continue;
            known.push_back(scope.name);
            if (scope.name != name)
                continue;
            if (std::ranges::none_of(named, [&](const syntax::scope& seen) { return seen.begin == scope.begin && seen.end == scope.end; }))
                named.push_back(std::cref(scope));
            chosen = std::cref(scope);
        }
        if (named.size() > 1) {
            const scalar_index index{file.content()};
            std::string candidates;
            const std::string_view text = file.content();
            // Each candidate shows its first line, the start of its signature, beside its location.
            for (const syntax::scope& scope : named) {
                const auto line = index.line_of(scope.begin);
                const auto [first, last] = index.line(line).value();
                const auto signature = text.substr(index.byte(first), index.byte(last) - index.byte(first));
                const auto start = signature.find_first_not_of(" \t");
                candidates += std::format("{}{}:{} {}", candidates.empty() ? "" : "; ", path, line,
                                          start == std::string_view::npos ? std::string_view{} : signature.substr(start));
            }
            fail("scope_ambiguous", path + " has several scopes named " + name + ": " + candidates + "; name one by path:line");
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

// Ending a handle clears its observations and releases its scopes; its contributions stay in history.
// The effects of each contribution determine its write scopes.
auto local_node::impl::session_notices(const node_request& in) -> node_reply {
    auto out = identity();
    out.coordination.get().session = in.session;
    const auto live = sessions();
    if (in.session.empty() || !head || find_session(live, in.session) == live.end())
        return out;
    auto locks = scope_locks();
    std::ranges::copy(read_records<lock_record>(*db, "closed_writes"), std::back_inserter(locks));
    std::erase_if(locks, [&](const auto& lock) { return lock.session == in.session || lock.pending.empty(); });
    if (locks.empty())
        return out;
    ensure_kernel();
    auto delivered = read_records<notice_record>(*db, "session_notices");
    const auto heads = head.value();
    const auto state = source.projection(heads);
    out.version = version(heads);
    out.labels.get().revision_name = revision_label(out.version);
    struct observed {
        std::uint64_t begin, end;
        bool whole;
        std::vector<std::string> heads;
        std::string revision;
    };
    statement query{*db, "SELECT first,last,whole,revision FROM session_observations WHERE session=?1 AND file=?2"};
    syntax_outlines outlines;
    std::vector<notice_record> fresh;
    for (const auto& lock : locks) {
        // A handle that created or moved a file holds its path, and its later writes to the file join that path entry.
        // A removed file is still owed its notice, so its identity is looked up among the removed ones too.
        std::vector<std::string> covered;
        if (lock.kind == lock_kind::entry) {
            for (const auto& files : {std::cref(state->files), std::cref(state->hidden)})
                for (const auto& [id, file] : files.get())
                    if (file->path == lock.path || file->path.starts_with(lock.path + "/"))
                        covered.push_back(id);
        } else if (state->files.contains(lock.file) || state->hidden.contains(lock.file))
            covered.push_back(lock.file);
        std::vector<observed> observations;
        std::string seen_file;
        for (const auto& id : covered) {
            query.text(1, in.session);
            query.text(2, id);
            while (query.next())
                observations.push_back({query.number(0), query.number(1), query.number(2) != 0, selected_heads(query.data(3)), query.data(3)});
            query.reset();
            if (seen_file.empty() && !observations.empty())
                seen_file = id;
        }
        if (observations.empty())
            continue;
        auto reply = lock_reply(lock, *state, out.version, outlines);
        const auto file = state->files.find(seen_file);
        const auto current = file != state->files.end() ? materialize(*state, *file->second) : nullptr;
        // A write this handle has not seen yet that lands in a range it read.
        const auto changed = [&](const observed& observation) {
            if (observation.whole || lock.kind == lock_kind::file || lock.kind == lock_kind::entry)
                return true;
            if (!reply.valid || !current || current->kind != content::kind::text)
                return false;
            const auto older = source.materialize(lock.file, observation.heads);
            if (!older || older->kind != content::kind::text)
                return false;
            const auto range = project_interval(*current, *older, reply.begin, reply.end);
            return range && observation.begin <= range->end && range->begin < observation.end;
        };
        const auto unseen = [&](const std::string& event) {
            return !std::ranges::contains(delivered, notice_record{in.session, event}) && applied(event, heads) &&
                   std::ranges::any_of(observations, [&](const auto& observation) { return !applied(event, observation.heads) && changed(observation); });
        };
        if (!std::ranges::any_of(lock.pending, unseen))
            continue;
        for (const auto& event : lock.pending)
            fresh.push_back({in.session, event});
        if (auto member = find_session(live, lock.session); member != live.end() && member->written)
            reply.idle_seconds = clock_now() >= member->written ? clock_now() - member->written : 0;
        out.coordination.get().locks.push_back(std::move(reply));
    }
    if (fresh.empty())
        return out;
    transaction tx{*db};
    std::erase_if(delivered, [&](const auto& notice) { return find_session(live, notice.session) == live.end(); });
    delivered.insert(delivered.end(), fresh.begin(), fresh.end());
    metadata("session_notices", json::write(delivered));
    tx.commit();
    return out;
}

auto local_node::impl::scope_call(const node_request& in) -> node_reply {
    if (in.action == "session_notices")
        return session_notices(in);
    auto out = identity();
    if (in.action == "session_bind" && in.prompt.empty()) {
        if (in.agent.empty())
            fail(nodes::code::invalid_record, "bind names the agent");
        // A bound handle is only read; its use counts toward its idle limit without a write. A handle that does not follow its
        // parent agent's current handle is attached below.
        const auto live = sessions();
        const bool child = !in.parent_agent.empty() && in.parent_agent != in.agent;
        if (auto id = bound_session(live, in.agent); id && (!child || follows_parent(live, *id, in.parent_agent))) {
            seen[*id] = clock_now();
            out.coordination.get().session = *id;
            return out;
        }
    }
    const bool reads = in.action == "scope_list" || in.action == "scope_observe" || in.action == "session_observations";
    std::optional<transaction> tx;
    if (!reads) {
        tx.emplace(*db);
        refresh_external();
    }
    ensure_kernel();
    scope_table table{.live = sessions(), .locks = scope_locks(), .now = clock_now()};
    if (in.action == "session_bind") {
        if (in.agent.empty())
            fail(nodes::code::invalid_record, "bind names the agent");
        out.coordination.get().session = bind_session(in, table);
        if (!in.prompt.empty())
            record_prompt(out.coordination.get().session, in.prompt);
    } else if (in.action == "session_observations") {
        list_observations(in, table, out);
        return out;
    } else if (in.action == "session_observe")
        observe_session(in, table, out);
    else if (in.action == "session_close")
        close_sessions(in, table, out);
    else if (in.action == "scope_list" || in.action == "scope_observe") {
        auto heads = in.revision.empty() ? head.value() : selected_heads(in.revision);
        auto state = source.projection(heads);
        out.worldline = in.worldline;
        out.version = version(heads);
        out.labels.get().revision_name = revision_label(out.version);
        out.coordination.get().session = in.session;
        if (in.action == "scope_list")
            list_scopes(in, table, *state, out);
        else
            collect_locks(in, table, *state, {}, out);
        return out;
    } else
        fail(nodes::code::invalid_record, "unknown scope action");
    save_sessions(table.live);
    save_locks(table.locks);
    tx->commit();
    return out;
}

void local_node::impl::observe_session(const node_request& in, scope_table& table, node_reply& out) {
    auto& coordination = out.coordination.get();
    if (in.session.empty())
        fail(nodes::code::invalid_record, "observing names the handle");
    coordination.session = in.session;
    auto& member = named_session(table.live, coordination.session);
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
        fail("observation_required", "read the source before writing it");
    (void)named_session(table.live, in.session);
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
        while (q.next()) {
            const bool whole = q.number(5) != 0;
            const bool current = whole && std::ranges::all_of(source.file_writers(file.id, selected_heads(q.data(4)), head.value()),
                                                              [&](const auto& event) { return written_by(event, in.session); });
            out.coordination.get().observations.push_back({{q.data(0), q.number(1), q.number(2)}, q.data(3), q.data(4), whole, current});
        }
        q.reset();
    }
}

auto local_node::impl::close_members(std::vector<session_record>& live, std::vector<lock_record>& locks, const std::vector<std::string>& ids,
                                     std::string_view reason) -> std::vector<session_close> {
    if (ids.empty() || std::ranges::any_of(ids, &std::string::empty))
        fail("invalid_argument", "close names the handles to end");
    std::vector<session_close> results;
    std::set<std::string, std::less<>> handled, closed;
    for (const auto& id : ids) {
        if (!handled.insert(id).second)
            continue;
        const auto key = "session-close:" + id;
        auto found = find_session(live, id);
        if (found == live.end()) {
            if (const auto saved = coordination(key)) {
                auto result = json::read<session_close>(saved->at("result").text());
                if (!result)
                    fail(nodes::code::storage_failure, "session close record is unreadable");
                result->released_locks = 0;
                results.push_back(std::move(*result));
            } else
                results.push_back({id, "not_found"});
            continue;
        }
        auto label = revision_label(version(head.value()));
        if (label.empty())
            fail(nodes::code::storage_failure, "the session's final revision has no public name");
        live.erase(found);
        const auto released = std::erase_if(locks, [&](const auto& lock) { return lock.session == id; });
        session_close result{.session = id,
                             .status = "closed",
                             .reason = std::string{reason},
                             .version = std::move(label),
                             .released_locks = static_cast<std::uint64_t>(released)};
        metadata(key, codec::encode(value::map{{"result", json::write(result)}}));
        results.push_back(std::move(result));
        closed.insert(id);
    }
    forget_sessions(closed);
    return results;
}

void local_node::impl::close_sessions(const node_request& in, scope_table& table, node_reply& out) {
    const auto reason = in.end_reason.value_or("completed");
    if (reason != "completed" && reason != "cancelled")
        fail("invalid_argument", "close reason must be completed or cancelled");
    auto ids = in.sessions;
    if (!in.session.empty())
        ids.push_back(in.session);
    // An agent the plugin ends closes the handle bound to it; one that never made a call has none.
    if (!in.agent.empty()) {
        if (auto id = bound_session(table.live, in.agent))
            ids.push_back(*id);
        else if (ids.empty()) {
            out.coordination.get().closures.emplace();
            return;
        }
    }
    out.coordination.get().closures = close_members(table.live, table.locks, ids, reason);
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
        if (auto member = find_session(table.live, record.session); member != table.live.end() && member->written)
            lock.idle_seconds = table.now >= member->written ? table.now - member->written : 0;
        coordination.locks.push_back(std::move(lock));
    }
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
        if (stub.kind != content::kind::text)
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
            if (file.kind != content::kind::text)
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
    const auto records = read_records<contract_change>(*db, "contracts");
    if (records.empty())
        return;
    const auto observed = source.projection(in.expected), latest = source.projection(prior);
    for (const auto& record : records) {
        if (record.session == in.session || !source.includes(prior, record.event))
            continue;
        for (const auto& caller : record.callers) {
            const auto file = observed->files.find(caller.file);
            if (file == observed->files.end() || !file->second->present || file->second->kind != content::kind::text)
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
                // Only a read that showed the caller since the change answers for it; reading elsewhere in its file does not.
                return std::ranges::none_of(readings(in, caller.file), [&](const session_reading& read) {
                    if (!source.includes(read.heads, record.event))
                        return false;
                    if (read.whole)
                        return true;
                    const auto then = source.materialize(caller.file, read.heads);
                    const auto shown = then ? anchored(caller, *then) : std::nullopt;
                    return shown && read.first < shown->end && shown->begin < read.last;
                });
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
    // Scope locks keep agents out of each other's way. A sessionless publication, such as a directory sync, comes in as an
    // outside contribution and converges with them through the text history instead.
    if (in.action != "apply" || !in.hold)
        return;
    auto records = scope_locks();
    const auto live = sessions();
    // A session's own scopes never stand in its way, and text outside every held scope is free to edit.
    // Locks hold only within one projection: a handle on another direction never stands in the way.
    std::erase_if(records, [&](const auto& record) { return can_claim(record, live, in.session) || session_direction(record.session) != direction; });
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

auto local_node::impl::written_by(const std::string& event, const std::string& session) -> bool {
    if (session.empty())
        return false;
    const auto member = coordination("receipt-session:" + event);
    return member && member->at("id").text() == session;
}

auto local_node::impl::readings(const node_request& in, const std::string& file) -> std::vector<session_reading> {
    if (in.session.empty())
        return {{.heads = in.expected, .whole = true}};
    std::vector<session_reading> out;
    statement stored{*db, "SELECT revision,first,last,whole FROM session_observations WHERE session=?1 AND file=?2"};
    stored.text(1, in.session);
    stored.text(2, file);
    while (stored.next())
        out.push_back({.heads = selected_heads(stored.data(0)), .first = stored.number(1), .last = stored.number(2), .whole = stored.number(3) != 0});
    if (out.empty())
        out.push_back({.heads = in.expected, .whole = true});
    return out;
}

// An apply edits text its handle read. Inside the smallest scope enclosing each edit, every difference between what the handle read
// and the head must come from the handle's own writes; a whole-file write needs the same of the whole file. Otherwise the handle reads
// again instead of writing over text it never saw. Text a handle never read, and every edit of a sessionless apply, counts as read at
// the frontier the edit was made against; a sessionless whole-file write is checked as the edits it becomes. Whole files are checked before writes become
// edits, text after scope locks, so a held scope reports its holder first.
void local_node::impl::check_read_set(const node_request& in, const std::vector<std::string>& prior, read_check part) {
    if (in.action != "apply")
        return;
    const auto base = source.projection(in.expected);
    const auto current = source.projection(prior);
    std::map<std::string, bool, std::less<>> own;
    const auto accepted = [&](const std::string& event) {
        auto [found, fresh] = own.try_emplace(event);
        if (fresh)
            found->second = written_by(event, in.session);
        return found->second;
    };
    // The file as a reading saw it, or nothing when it did not exist then.
    const auto seen = [&](const session_reading& read, const std::string& file) -> std::shared_ptr<const source_file> {
        const auto state = source.projection(read.heads);
        if (!state->files.contains(file) && !state->hidden.contains(file))
            return nullptr;
        return source.materialize(file, read.heads);
    };
    const auto head_file = [&](const source_file& chosen) -> std::shared_ptr<const source_file> {
        const auto now = current->files.find(chosen.id);
        if (now == current->files.end() || !now->second->present)
            return nullptr;
        auto held = materialize(*current, *now->second);
        return held ? held : now->second;
    };
    // The characters of `file` in `ranges` that `other` lacks.
    const auto absent = [](const source_file& file, const source_file& other, std::span<const semantic::place> ranges) {
        std::vector<fragment> out;
        for (const auto [first, last] : missing_intervals(file, other))
            for (const auto& range : ranges)
                if (const auto begin = std::max(first, range.begin), end = std::min(last, range.end); begin < end)
                    std::ranges::move(file.span(begin, end - begin), std::back_inserter(out));
        return out;
    };
    const auto references = scope_references();
    syntax_outlines outlines;
    const auto head = revision_label(version(prior));
    for (const auto& edit : in.edits) {
        const bool whole_write = edit.kind == edit_kind::write || edit.kind == edit_kind::binary;
        if (whole_write ? part != read_check::files || in.session.empty() : (part != read_check::text || edit.kind != edit_kind::edit))
            continue;
        const auto& chosen = selected_file(*base, edit);
        const auto now = head_file(chosen);
        if (!now)
            refuse_edit("stale_scope", edit.path + " is gone; read the current revision " + head, in, prior, {{.range = {edit.path}}});
        const auto& target = *now;
        const auto candidates = readings(in, chosen.id);
        if (whole_write) {
            // A whole read supersedes the reads before it, so every remaining read must still hold.
            if (!std::ranges::all_of(candidates,
                                     [&](const auto& read) { return std::ranges::all_of(source.file_writers(chosen.id, read.heads, prior), accepted); }))
                refuse_edit("stale_scope", edit.path + " changed after this handle read it; read it at " + head + " and retry", in, prior,
                            {target.kind == content::kind::text ? excerpt(target, {target.path, 0, target.size()}) : source_excerpt{.range = {target.path}}});
            continue;
        }
        auto held = materialize(*base, chosen);
        const auto& file = held ? *held : chosen;
        if (edit.offset > file.size() || edit.count > file.size() - edit.offset)
            fail(nodes::code::invalid_record, "edit exceeds its source");
        // Where the edit lands at the head: the characters it replaces, all still in place, or the point after the character before it.
        const auto projected = [&]() -> std::optional<semantic::place> {
            if (edit.count) {
                const auto first = target.position(file.at(edit.offset));
                if (!first || edit.count > target.size() - *first || target.span(*first, edit.count) != file.span(edit.offset, edit.count))
                    return std::nullopt;
                return semantic::place{target.path, *first, *first + edit.count};
            }
            if (!edit.offset)
                return semantic::place{target.path, 0, 0};
            if (const auto before = target.position(file.at(edit.offset - 1)))
                return semantic::place{target.path, *before + 1, *before + 1};
            return project_interval(file, target, edit.offset, edit.offset);
        }();
        if (!projected) {
            // A replaced character is gone: name the scope around where it was.
            const auto near = project_interval(file, target, edit.offset, edit.offset + edit.count);
            const auto around =
                near ? scope_for_edit(target, {.kind = edit_kind::edit, .path = target.path, .offset = near->begin, .count = near->end - near->begin},
                                      references, outlines)
                     : std::nullopt;
            const auto extent = around ? lock_range(*around, *current, outlines) : std::nullopt;
            std::vector<source_excerpt> shown;
            for (const auto& range : extent ? extent->ranges : std::vector<semantic::place>{})
                shown.push_back(excerpt(target, range, around->scope));
            if (shown.empty())
                shown.push_back({.range = {target.path}});
            refuse_edit("stale_scope", (around ? around->scope : edit.path) + " changed where this edit applies; read it at " + head + " and retry", in, prior,
                        std::move(shown));
        }
        const nodes::edit moved{.kind = edit_kind::edit, .path = target.path, .offset = projected->begin, .count = projected->end - projected->begin};
        const auto outline = parsed_outline(target, outlines);
        const auto scope = syntax::is_manifest(target.path) || (outline && text_in_import_prefix(target, outline->get(), moved))
                               ? std::nullopt
                               : scope_for_edit(target, moved, references, outlines);
        // Without an enclosing scope only the replaced characters matter, and an insertion converges with any other.
        std::vector<semantic::place> ranges;
        if (edit.count)
            ranges.push_back(*projected);
        if (scope)
            if (auto extent = lock_range(*scope, *current, outlines))
                ranges = std::move(extent->ranges);
        if (ranges.empty())
            continue;
        // A read that showed any of the checked text holds the handle to all of it, as the smallest enclosing scope is the unit the handle
        // answers for. Which text it showed is told by character, not by mapping offsets: a character it had, or the gap a character
        // inserted since fills. Every change another handle made to the checked text after such a read must be shown, character by
        // character, by a later read of the handle. The frontier the edit was matched at holds all of it, so text no read showed must not
        // have changed since the match; it never stands as a later read, since the handle never saw what the gateway matched.
        struct shown_read {
            const session_reading& read;
            std::shared_ptr<const source_file> file;
            bool witness = true;
            auto shows(std::uint64_t at) const -> bool { return read.whole || (read.first <= at && at < read.last); }
            // The gap before the character at `at` shows with that character, or at the end of the file with a read reaching it.
            auto shows_gap(std::uint64_t at) const -> bool { return shows(at) || (at == file->size() && read.last == at && read.first <= at); }
        };
        std::vector<shown_read> reads;
        for (const auto& read : candidates)
            if (auto before = seen(read, chosen.id); before && before->kind == content::kind::text)
                reads.push_back({read, std::move(before)});
        const session_reading matched{.heads = in.expected, .whole = true};
        reads.push_back({matched, held ? held : std::make_shared<const source_file>(chosen), false});
        const auto single = [](std::vector<fragment> pieces) {
            std::vector<fragment> out;
            for (const auto& piece : pieces)
                for (std::uint64_t i = 0; i < piece.count; ++i)
                    out.push_back({piece.run, piece.first + i, 1});
            return out;
        };
        const auto explained = std::ranges::all_of(reads, [&](const shown_read& reading) {
            const auto& before = *reading.file;
            // Where a character of the head that `file` lacks would stand in `file`: after the nearest character before it that `file`
            // has. Characters come in head order, so the gap of the one before is reused.
            std::map<std::uint64_t, std::uint64_t> gaps;
            const auto gap = [&](std::uint64_t at) {
                std::uint64_t place = 0;
                for (auto q = at; q-- > 0;) {
                    if (const auto known = gaps.find(q); known != gaps.end()) {
                        place = known->second;
                        break;
                    }
                    if (const auto found = before.position(target.at(q))) {
                        place = *found + 1;
                        break;
                    }
                }
                return place;
            };
            // Characters the head has that the read lacked, and characters the read had inside the checked text that the head lost.
            std::vector<semantic::place> earlier;
            for (const auto& range : ranges)
                if (auto mapped = inner_interval(target, before, range))
                    earlier.push_back(std::move(*mapped));
            const auto added = single(absent(target, before, ranges)), removed = single(absent(before, target, earlier));
            bool held_text = std::ranges::any_of(ranges, [&](const semantic::place& range) {
                for (auto at = range.begin; at < range.end; ++at)
                    if (const auto was = before.position(target.at(at)); was && reading.shows(*was))
                        return true;
                return false;
            });
            for (const auto& piece : added)
                if (const auto now = target.position({piece.run, piece.first})) {
                    gaps[*now] = gap(*now);
                    held_text = held_text || reading.shows_gap(gaps[*now]);
                }
            for (const auto& piece : removed)
                if (const auto was = before.position({piece.run, piece.first}))
                    held_text = held_text || reading.shows(*was);
            if (!held_text)
                return true;
            const auto added_changes = source.foreign_changes(chosen.id, reading.read.heads, prior, added, accepted);
            for (std::size_t i = 0; i < added.size(); ++i) {
                const element at{added[i].run, added[i].first};
                if (added_changes[i].empty())
                    continue;
                if (!std::ranges::any_of(reads, [&](const shown_read& later) {
                        const auto there = later.file->position(at);
                        return later.witness && source.includes(later.read.heads, added_changes[i]) && there && later.shows(*there);
                    }))
                    return false;
            }
            const auto removed_changes = source.foreign_changes(chosen.id, reading.read.heads, prior, removed, accepted);
            for (std::size_t i = 0; i < removed.size(); ++i) {
                const element at{removed[i].run, removed[i].first};
                const auto was = before.position(at);
                if (removed_changes[i].empty() || !was)
                    continue;
                if (!std::ranges::any_of(reads, [&](const shown_read& later) {
                        if (!later.witness || !source.includes(later.read.heads, removed_changes[i]))
                            return false;
                        const auto place = inner_interval(before, *later.file, {before.path, *was, *was + 1});
                        return place && place->begin == place->end && later.shows_gap(place->begin);
                    }))
                    return false;
            }
            return true;
        });
        if (!explained) {
            const auto name = scope ? std::optional{scope->scope} : std::nullopt;
            std::vector<source_excerpt> shown;
            for (const auto& range : ranges)
                shown.push_back(excerpt(target, range, name));
            refuse_edit("stale_scope", name.value_or(target.path) + " changed after this handle read it; read it at " + head + " and retry", in, prior,
                        std::move(shown));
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
    std::erase_if(records, [&](const auto& record) { return can_claim(record, live, in.session) || session_direction(record.session) != direction; });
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
