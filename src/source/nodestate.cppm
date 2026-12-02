module;
#include <sqlite3.h>
export module engine:state;
import :api;
import std;
import content;
import codec;
import kernel;
import nodestore;
import syntax;

export namespace nodes {
using namespace persistence;

// The paths a rename into `path` reaches: the path itself, its ancestors, and its descendants.
auto overlapping_paths(const auto& paths, const std::string& path) -> std::vector<std::string> {
    std::vector<std::string> out;
    for (auto prefix = path; !prefix.empty();) {
        if (paths.contains(prefix))
            out.push_back(prefix);
        auto slash = prefix.rfind('/');
        if (slash == std::string::npos)
            break;
        prefix.resize(slash);
    }
    const auto prefix = path + "/";
    for (auto it = paths.lower_bound(prefix); it != paths.end(); ++it) {
        const auto& key = [&]() -> const std::string& {
            if constexpr (requires { it->first; })
                return it->first;
            else
                return *it;
        }();
        if (!key.starts_with(prefix))
            break;
        out.push_back(key);
    }
    return out;
}

auto vector_set(std::vector<std::string> ids) -> std::vector<std::string>;
auto base_body(std::string kind, std::string project) -> value::map;
auto chunked_payload(std::string_view data) -> bool;
auto effects_digest(const value::array& effects) -> std::string;
auto request_body(const node_request& in, const std::string& project) -> value;
auto tool_name(std::string_view declared, std::string_view action) -> std::string;
auto frontier_version(const std::string& project, const std::vector<std::string>& frontier) -> std::string;
// `events.ancestors_blob`: the half-open event ranges of a causal closure, compact and ordered.
auto encode_causal(const causal_set& ancestors) -> std::string;
auto merges_at_anchor(const source_file& file, const edit& change) -> bool;

// Which edits a read-set check covers: whole-file writes, or text edits.
enum class read_check { files, text };

struct session_reading {
    std::vector<std::string> heads;
    std::uint64_t first = 0, last = 0;
    bool whole = false;
};

struct lock_extent {
    semantic::place scope;
    std::vector<semantic::place> ranges{};
};

// Outlines parsed during one call, by content digest.
using syntax_outlines = std::unordered_map<std::string, syntax::outline>;

// What a lock holds: a syntax scope with the characters around it, a function body or a container without its member
// bodies (both by their own first and last characters), edited text, a whole file, or a path entry.
enum class lock_kind : std::uint8_t { scope, body, container_skeleton, text, file, entry };
// A pair of anchor characters. An empty run stands for the start or the end of the file.
struct anchor_pair {
    element left{}, right{};
};
struct lock_record {
    lock_kind kind = lock_kind::scope;
    std::string scope{}, name{}, scope_kind{}, path{}, file{};
    std::uint64_t begin = 0, end = 0;
    anchor_pair anchors{};
    // The member bodies a container lock leaves to other sessions.
    std::vector<anchor_pair> holes{};
    // A text lock holds these characters; with `merge`, insertions at the same anchors join instead of conflicting.
    std::vector<fragment> spans{};
    bool merge = false;
    std::string session{}, note{}, version{};
    // Each write batch held by the lock, including ancestors that can be undone independently.
    // A lock without write batches was acquired explicitly.
    std::vector<std::string> pending{};
    std::optional<bool> prefix{};
};
// A lock write batch a handle has already been told changed a scope it read.
struct notice_record {
    std::string session, event;
    auto operator<=>(const notice_record&) const = default;
};
enum class reference_kind : std::uint8_t { scope, body, ffi_boundary };
// A range analysis registered on one version, found again in later versions through its anchors.
struct scope_reference {
    reference_kind kind = reference_kind::scope;
    std::string version, configuration, environment, scope, scope_kind, path, file;
    std::uint64_t begin = 0, end = 0;
    anchor_pair anchors{};
    bool sealed = false;
    std::uint64_t expires = 0;
};
struct session_record {
    std::string id, note, parent;
    // The last use that keeps the handle open, and its last write.
    std::uint64_t touched = 0, idle = 0, written = 0;
};
// A range of one file identity, by the characters around it.
struct file_anchor {
    std::string file;
    anchor_pair anchors{};
};
// A declaration a session changed, with the callers that still assumed its previous text.
struct contract_change {
    std::string symbol, path, event, session;
    file_anchor declaration;
    std::string signature;
    std::vector<file_anchor> callers;
};

struct source_edit_error : error {
    std::string revision;
    source_feedback feedback;
    source_edit_error(std::string_view code, std::string message, std::string revision, source_feedback feedback)
        : error(code, std::move(message)), revision(std::move(revision)), feedback(std::move(feedback)) {}
    auto retain() const noexcept -> std::exception_ptr override;
};

struct local_node::impl {
    std::filesystem::path root;
    // The workspace's own writer identity: a batch, a receipt and a snapshot all name one writer.
    std::string writer;
    std::unique_ptr<database> db;
    std::string project;
    bool read_only = false;
    std::string observed_snapshot;
    mutable std::map<std::string, value, std::less<>> objects;
    mutable std::deque<std::string> object_order;
    mutable std::unordered_map<std::string, std::size_t> object_sizes;
    mutable std::size_t cached_object_bytes = 0;
    kernel source;
    std::optional<std::vector<std::string>> head;
    // The direction this call works on, and the main frontier `head` stands in for while it does.
    std::string direction;
    std::optional<std::vector<std::string>> main_head;
    // While a redo adopts contributions from another projection, the head it adopts into.
    std::optional<std::vector<std::string>> adopt_base;
    bool dirty = false;
    // When reads last used each session; a session stays open while it is used.
    std::unordered_map<std::string, std::uint64_t> seen;
    std::uint64_t data_version = 0;
    std::uint64_t snapshot_watermark = 0, snapshot_events = 0, replayed_events = 0;
    mutable std::uint64_t loaded_records = 0;
    std::string state_snapshot;
    bool snapshot_ready = false, kernel_loaded = true;
    std::uint64_t causal_headers_read = 0, causal_effects_read = 0, file_histories_read = 0, file_payloads_read = 0, projected_before_eviction = 0,
                  manifest_rows_read = 0, manifest_rows_written = 0, blob_reads = 0, blob_writes = 0;
    std::uint64_t state_bytes_read = 0, state_bytes_written = 0, state_bytes_decoded = 0;
    std::set<std::string, std::less<>> cached_payload_files;
    std::uint64_t cached_payload_bytes = 0, cache_evictions = 0;
    std::uint64_t object_count = 0, object_watermark = 0;

    static auto checked_root(std::filesystem::path path) -> std::filesystem::path;
    impl(std::filesystem::path path, bool rebuild, bool reading);
    void metadata(std::string_view name, std::string_view data);
    void trim_kernel();
    void trim_objects();
    auto put(value body) -> std::string;
    auto retain(value object) -> std::string;
    void load_batch(const std::string& id, const value& body);
    void persist(value object, const std::string& id, std::string_view data);
    auto blob(std::string bytes_value) -> std::string;
    auto get(const std::string& id, std::string_view kind = {}) const -> const value&;
    auto has_object(const std::string& id) const -> bool;
    auto object_bytes(const std::string& id) const -> std::string;
    auto object_ids(std::string_view kind = {}) const -> std::vector<std::string>;
    void check_schema(const value& b, bool writing) const;
    void write_blob(const std::string& digest, content::kind kind, std::uint64_t raw_bytes, std::uint64_t scalars, std::string_view data);
    auto read_blob(const std::string& digest) -> std::string;
    auto read_chunked_blob(const std::string& digest) -> std::string;
    auto retain_chunked_blob(const std::string& digest, std::string_view data) -> std::uint64_t;
    // A version's manifest names content only: a caller that needs character runs replays this file's effects.
    auto materialize(const source_state& state, const source_file& file) -> std::shared_ptr<const source_file>;
    // The line a root name stands for: main is the project, every other name is bound by the line object that created it.
    // The selected frontier must be reachable from the project head.
    // An observation is a state of the line only when it contains the state the line was forked from.
    void load_objects(std::uint64_t after = 0);
    // The kernel's view of this node's causal storage.
    struct causal_storage final : causal_reader {
        impl& self;
        explicit causal_storage(impl& self) : self(self) {}
        auto header(std::size_t index) -> value override;
        auto locate(std::string_view id) -> std::optional<std::size_t> override;
        auto records(const std::string& kind, const std::string& key) -> std::vector<value> override;
        auto file_text(const source_file& file) -> std::string override;
        auto projection(const std::vector<std::string>& heads) -> std::shared_ptr<const source_state> override;
        auto base(const std::vector<std::string>& heads) -> std::pair<std::vector<std::string>, std::shared_ptr<const source_state>> override;
        auto file_writers(const std::string& file, const causal_set& missing) -> std::vector<std::string> override;
    } causal{*this};
    void ensure_kernel();
    void persist_event(std::size_t index);
    void save_snapshot();
    auto restore_snapshot() -> bool;
    void reload(bool rebuild = false);
    void refresh_external();
    void rebuild_head();
    // The revision data of a recorded version: frontier, state root, conflicts, control decisions and manifest chain link.
    auto revision(const std::string& version) const -> std::optional<value>;
    static auto revision_member(const value& data, std::string_view name) -> std::optional<std::reference_wrapper<const value>>;
    static auto revision_text(const value& data, std::string_view name) -> std::string;
    static auto revision_number(const value& data, std::string_view name) -> std::uint64_t;
    static auto revision_bool(const value& data, std::string_view name) -> bool;
    static auto conflict_array(const std::map<std::string, std::vector<std::string>, std::less<>>& index) -> value::array;
    static auto conflict_map(const value& data, std::string_view name) -> std::map<std::string, std::vector<std::string>, std::less<>>;
    // The manifest chain of a version: newest first, ending in a complete snapshot.
    auto manifest_chain(const std::string& version) const -> std::vector<std::pair<std::string, value>>;
    // Present files of a version, resolved from its snapshot and at most `manifest_chain_limit` deltas.
    auto manifest_files(const std::string& version) -> std::map<std::string, std::shared_ptr<const source_file>, std::less<>>;
    // The present files a version places at one path, resolved without loading the whole manifest.
    auto manifest_entry(const std::string& version, const std::string& path) -> std::vector<std::shared_ptr<const source_file>>;
    // Whether a version's manifest still holds `file_id`, and at which path.
    auto manifest_state(const std::string& version, const std::string& file_id) const -> std::optional<std::pair<bool, std::string>>;
    // A version's complete row for one file, taken from the newest level that changes it.
    auto manifest_record(const std::string& version, const std::string& file_id) -> std::optional<std::shared_ptr<source_file>>;
    // Persist a version's manifest delta (or snapshot) against `parent`, then the revision that names it.
    void record_revision(const std::string& version_id, const std::vector<std::string>& frontier, const source_state& state, const std::string& parent_version);
    void record_head(const std::vector<std::string>& frontier, bool snapshot = false);
    auto version(const std::vector<std::string>& frontier) -> std::string;
    void root_at(const std::vector<std::string>& frontier);
    void name_revision(const std::string& version);
    auto revision_label(const std::string& version) const -> std::string;
    auto previous_revision(const std::string& version) const -> std::string;
    auto identity() -> node_reply;
    auto view(const std::vector<std::string>& frontier, bool include_text = true, std::string_view path = {}) -> node_reply;
    auto compare(const node_request& in, const std::vector<std::string>& heads) -> node_reply;
    auto search(const node_request& in, const std::vector<std::string>& heads) -> node_reply;
    // The files that differ between two states, with their full contents on both sides.
    // A budget for shown contents: text up to `per_side` bytes a side within `total`, cut between characters; binary content not at all.
    struct shown {
        std::uint64_t per_side, total;
    };
    static auto difference_side(const source_file& file, std::optional<shown>& budget) -> file_view;
    auto differences(const std::vector<std::string>& before_heads, const std::vector<std::string>& after_heads, std::optional<shown> budget = std::nullopt)
        -> std::vector<source_difference>;
    auto history(const node_request& in, const std::vector<std::string>& heads) -> node_reply;
    auto record_run(const node_request& in) -> node_reply;
    // The history entry of batch `id`: one committed contribution.
    auto entry_of(const std::string& id) -> history_entry;
    auto contribution_label(const std::string& id) const -> std::string;
    auto resolve_contribution(const std::string& target) const -> std::string;
    // The contributions `select` names within `heads`, oldest first. A handle with a parent may select only its own and its
    // descendants' contributions.
    // The contributions a selection names in a projection, only those touching a path prefix when one is given.
    auto selection(const std::string& select, const std::vector<std::string>& heads, const std::string& caller, std::string_view path = {})
        -> std::vector<std::string>;
    // Whether a contribution changed a file whose path starts with a prefix, or moved one there.
    auto touches(const std::string& id, std::string_view prefix) -> bool;
    // The revision label of the state contribution `id` produced, or its #N label when it named none.
    auto selection_label(const std::string& id) const -> std::string;
    // One batch as a contribution: its history entry, what it changed against its parents.
    auto contribution(const node_request& in) -> node_reply;
    auto receipt(const std::string& id, bool replayed) -> node_reply;
    void binding(const std::string& operation, const std::string& digest, const std::string& result);
    void record_outcome(const node_request& in, node_reply& reply, const std::string& digest);
    // The receipt of `operation` as this node executed it, if it ran.
    auto executed(const std::string& operation) -> std::optional<std::string>;
    auto retry(const node_request& in, const std::string& digest) -> std::optional<node_reply>;
    // A refused publication keeps its input digest so the same operation ID cannot later run different input.
    void record_refusal(const node_request& in, node_reply& reply);
    // One committed contribution: its batch, the revision it produced, and the receipt that answers for it.
    auto commit(const node_request& in, const std::string& request_digest, const std::vector<std::string>& prior, const std::vector<std::string>& frontier,
                const std::string& event, const std::string& result_id) -> std::string;
    static void interrupt_at(std::string_view boundary);
    auto coordination(std::string_view name) -> std::optional<value>;
    static auto clock_now() -> std::uint64_t;
    // Scope locks are local coordination metadata, never source history or cache identity.
    auto scope_locks(std::optional<std::reference_wrapper<const std::vector<std::string>>> before = {}) -> std::vector<lock_record>;
    auto applied(const std::string& event, const std::vector<std::string>& heads) -> bool;
    auto lock_active(const lock_record& record, const std::vector<std::string>& heads) -> bool;
    void save_locks(const std::vector<lock_record>& locks);
    // Open sessions and their most recent successful read activity.
    auto sessions() -> std::vector<session_record>;
    void save_sessions(const std::vector<session_record>& live);
    void expire_sessions();
    // A direction's last use and how long it may then stay idle; a direction nobody uses for that long is reclaimed.
    void use_direction(const std::string& name, std::uint64_t at, std::optional<std::uint64_t> idle = std::nullopt);
    auto direction_deadlines() -> std::map<std::string, std::uint64_t, std::less<>>;
    void reclaim_directions();
    // Ended sessions no longer own observations or read activity.
    void forget_sessions(const std::set<std::string, std::less<>>& ended);
    // Opens a view handle under a parent handle, making room by dropping the stalest one that holds nothing.
    auto open_session(std::vector<session_record>& live, std::vector<lock_record>& locks, const std::string& parent, const node_request& in,
                      const std::string& asked) -> std::string;
    // The live handle bound to an agent key.
    auto bound_session(const std::vector<session_record>& live, const std::string& agent) -> std::optional<std::string>;
    auto follows_parent(const std::vector<session_record>& live, const std::string& id, const std::string& parent_agent) -> bool;
    // The session a write belongs to, touched.
    auto writing_session(const node_request& in) -> std::string;
    auto symbol_lock(const source_state& state, const std::string& symbol) -> lock_record;
    auto lock_range(const lock_record& lock, const source_state& state, syntax_outlines& outlines) -> std::optional<lock_extent>;
    auto lock_reply(const lock_record& lock, const source_state& state, const std::string& current, syntax_outlines& outlines) -> scope_lock;
    void record_observation(const std::string& session, const std::string& revision, const source_state& state, const observation& entry);
    [[noreturn]] void refuse_edit(std::string_view code, std::string reason, const node_request& in, const std::vector<std::string>& heads,
                                  std::vector<source_excerpt> ranges, std::vector<std::string> conflicts = {});
    // The live references registered for the project.
    auto scope_references() -> std::vector<scope_reference>;
    auto register_scopes(const node_request& in) -> node_reply;
    // Where registered scope references are in one project revision.
    auto locate_scopes(const node_request& in) -> node_reply;
    // Net CRDT change classification between two project revisions, with optional range reprojection.
    auto classify_scopes(const node_request& in) -> node_reply;
    auto match_observations(const node_request& in) -> node_reply;
    // The locks of other handles whose writes since this handle read changed what it read, each reported once.
    auto session_notices(const node_request& in) -> node_reply;
    // The sessions and locks one scope call reads and saves.
    struct scope_table {
        std::vector<session_record> live;
        std::vector<lock_record> locks;
        std::uint64_t now = 0;
    };
    auto scope_call(const node_request& in) -> node_reply;
    // The handle bound to an agent key, opened on its first call under its parent agent's handle.
    auto bind_session(const node_request& in, scope_table& table) -> std::string;
    void observe_session(const node_request& in, scope_table& table, node_reply& out);
    void list_observations(const node_request& in, scope_table& table, node_reply& out);
    auto close_members(std::vector<session_record>& live, std::vector<lock_record>& locks, const std::vector<std::string>& ids, std::string_view reason)
        -> std::vector<session_close>;
    void close_sessions(const node_request& in, scope_table& table, node_reply& out);
    void list_scopes(const node_request& in, scope_table& table, const source_state& state, node_reply& out);
    auto session_parent(std::string_view session) -> std::optional<std::string>;
    auto can_claim(const lock_record& lock, const std::vector<session_record>& live, std::string_view session) -> bool;
    void collect_locks(const node_request& in, const scope_table& table, const source_state& state, std::string_view other_than, node_reply& out);
    // An apply into a scope another session holds is refused.
    void check_scope_locks(const node_request& in, const std::vector<std::string>& prior, std::span<const std::string> unlocated = {});
    void check_concurrent_edits(const node_request& in, const std::vector<std::string>& prior, const source_state& before, const source_state& candidate,
                                const std::string& event);
    void check_contracts(const node_request& in, const std::vector<std::string>& prior);
    void remember_contracts(const node_request& in, const std::vector<std::string>& heads, const std::string& event);
    // An apply fails with stale_scope when another handle changed the scope enclosing an edit after its handle read it.
    void check_read_set(const node_request& in, const std::vector<std::string>& prior, read_check part);
    // Whether a handle wrote an event.
    auto written_by(const std::string& event, const std::string& session) -> bool;
    // What a handle read of a file: the frontier of each read and its range there. A sessionless request read its expected frontier.
    auto readings(const node_request& in, const std::string& file) -> std::vector<session_reading>;
    // A history action must leave every scope other sessions hold covering the same characters.
    void check_history_locks(const node_request& in, const std::vector<std::string>& prior, const std::vector<std::string>& heads);
    // Active contributions retain their write scopes.
    void hold_scopes(const node_request& in, const std::vector<std::string>& prior, const std::vector<std::string>& heads, const std::string& event);
    // How far a committed apply's text edits reach.
    auto edit_reach(const node_request& in, const std::vector<std::string>& heads, const std::string& event) -> std::string;

    void expand_writes(node_request& in);
    auto effects(const node_request& in, const std::vector<std::string>& heads) -> value::array;
    auto publish(const node_request& in) -> node_reply;
    auto resolve_revision(const std::string& selection) -> std::string;
    // The frontier a direction has added to main, if it exists.
    auto direction_head(std::string_view name) -> std::optional<std::vector<std::string>>;
    // Every direction's frontier, by name.
    auto direction_heads() -> std::map<std::string, std::vector<std::string>, std::less<>>;
    // The direction a request works on: the one it names, else its handle's.
    auto requested_direction(const node_request& in) -> std::string;
    // Work on main and a direction: `head` becomes their joined frontier until `leave_direction`.
    void enter_direction(std::string name);
    void join_direction();
    void number_directions();
    void leave_direction();
    auto session_direction(std::string_view session) -> std::string;
    void record_prompt(const std::string& session, const std::string& text);
    // The digest of the prompt the session's agent tree last received, or empty.
    auto session_prompt(const std::string& session) -> std::string;
    // The direction whose handle wrote contribution `id`; empty for main.
    auto contribution_direction(const std::string& id) -> std::string;
    auto fork(const node_request& in) -> node_reply;
    // Reads select a stored project revision.
    void require_project_history(const std::vector<std::string>& frontier);
    auto selected_heads(const std::string& revision) -> std::vector<std::string>;
    static constexpr std::size_t content_parts = 10000;
    // Byte ranges of files of one version, named by the SHA-256 of their bytes; builds sync workers from these.
    auto content(const node_request& in) -> node_reply;
    auto mail(const node_request& in) -> node_reply;
    // Limits hold for the state a batch publishes, concurrent changes joined: no file it grows or brings back exceeds the file limit,
    // and it may not grow a project beyond the project limit. Zero is no limit.
    template <class State> void check_limits(const node_request& in, const State& before, const State& after) {
        auto total = [](const State& state) {
            std::uint64_t n = 0;
            for (auto& [_, file] : state.files)
                n += file->bytes();
            return n;
        };
        if (in.file_limit)
            for (auto& [id, file] : after.files)
                if (auto size = file->bytes(); size > in.file_limit) {
                    auto was = before.files.find(id);
                    if (was == before.files.end() || was->second->bytes() < size)
                        fail(nodes::code::resource_limit, std::format("{} would exceed the {} byte file limit", file->path, in.file_limit));
                }
        if (in.project_limit)
            if (auto bytes = total(after); bytes > in.project_limit && bytes > total(before))
                fail(nodes::code::resource_limit, std::format("the project would exceed its {} byte limit", in.project_limit));
    }
};
} // namespace nodes
