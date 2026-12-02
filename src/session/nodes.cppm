export module nodes;
import std;
import constants;
import json;
import content;
export import semantic;

export namespace nodes {
struct coordination_usage {
    std::uint64_t sessions = 0, observations = 0, locks = 0, revisions = 0, receipts = 0;
};

enum class edit_kind : std::uint8_t { edit, write, binary, create, remove, move, mode, directory_move, binary_create };
struct edit {
    edit_kind kind;
    std::string path;
    std::string text{};
    std::string target{};
    std::uint64_t offset = 0;
    std::uint64_t count = 0;
    bool executable = false;
    std::string document{};
};
// A byte range of a file, named by the digest of the whole file: reads ask for one, replies carry it.
struct object_part {
    std::string id;
    std::uint64_t offset = 0;
    std::uint64_t total = 0;
    std::string data;
};
struct mail_input {
    std::string recipient, body, sender{};
};
struct mail_message {
    std::uint64_t id = 0, at = 0;
    std::string sender, recipient, body, operation;
};
// A scope a session's write holds, named by its symbol: writes into it from other sessions are refused until the write is
// undone or the session ends.
using semantic::scope_lock;
// A view handle and its parent.
struct session_view {
    std::string id, note;
    std::uint64_t idle_seconds = 0;
    std::optional<std::string> parent{};
};
struct session_close {
    std::string session, status;
    std::optional<std::string> reason{}, version{};
    std::uint64_t released_locks = 0;
};
struct contract_candidate {
    semantic::symbol_id symbol;
    semantic::place declaration;
    std::vector<semantic::place> callers;
};
struct scope_reprojection {
    // Subset of body_ranges whose interior edits cannot alter any external declaration signature.
    std::set<std::string, std::less<>> sealed_bodies{};
    // Cross-language FFI contract declarations (JNI / PInvoke / pybind) anchored for zero-compile break detection.
    std::map<std::string, semantic::place, std::less<>> ffi_boundaries{};
    // scope_classify: source ranges in `target` (base revision) to reproject into `revision` via CRDT anchors.
    std::vector<semantic::place> reproject_places{};
    // Published call and binding facts from the matching source revision.
    std::string contract_revision{};
    std::vector<contract_candidate> contracts{};
};
struct observation {
    semantic::place range;
    std::string file{}, version{};
    bool whole = false;
    // Nothing, not even the handle's own writes, changed the file since this whole read.
    bool current = false;
};
struct source_excerpt {
    semantic::place range;
    std::uint64_t start_line = 0, end_line = 0;
    std::optional<std::string> scope{}, text{}, version{};
    std::optional<std::string> session{}, intent{};
    std::optional<std::string> type{}, contribution{};
};
struct source_feedback {
    std::string version{};
    std::vector<source_excerpt> ranges{};
    std::optional<std::string> operation_id{};
};
struct edit_refusal {
    std::string code, message;
    source_feedback source;
};
struct search_scope {
    std::optional<std::string> path_prefix{}, glob{}, first_path{}, last_path{};
    std::optional<std::uint64_t> start_line{}, end_line{};
};
struct search_request {
    std::string query;
    std::optional<bool> regex{};
    json::flatten<search_scope> scope{};
};
struct search_match {
    std::string path;
    std::uint64_t line;
    std::string text;
};
struct search_group {
    std::uint64_t matches;
    search_scope select;
};
struct search_report {
    std::uint64_t files = 0, matches = 0, matching_files = 0;
    std::vector<search_match> items{};
    std::vector<search_group> groups{};
    bool overview = false;
};
struct search_position {
    std::string path;
    std::uint64_t line, offset, record_offset;
};
struct search_transfer {
    std::optional<search_position> from{};
};
struct search_command {
    json::flatten<search_request> selection{};
    std::optional<search_transfer> transfer{};
};
inline constexpr std::uint64_t search_transfer_bytes = 1u << 20;
struct search_chunk {
    std::string records;
    std::uint64_t files = 0, matches = 0;
    std::optional<search_position> next{};
};
struct history_filter {
    std::optional<std::string> path_prefix{}, handle{}, first{}, last{};
};
struct history_group {
    std::string first, last;
    std::uint64_t matches = 0;
};
struct history_summary {
    std::uint64_t matches = 0;
    std::vector<history_group> groups{};
};
// How a run of a target ended on the revision a contribution produced.
struct run_conclusion {
    std::string target, status;
    double seconds = 0;
    friend auto operator==(const run_conclusion&, const run_conclusion&) -> bool = default;
};
struct contribution_options {
    bool include_dependents = false;
    std::optional<history_filter> history_scope{};
    // reverse, redo and history: a set of contributions, as @N, @a..@b, a handle name or a direction name (see selector).
    std::string select{};
};
struct node_request {
    std::string action;
    std::optional<mail_input> mail{};
    std::uint64_t after = 0;
    std::string worldline = "main";
    std::string revision{};
    // The agent session making this call; a write under a session holds the scopes it edits.
    std::string session{};
    // session_bind and session_close: the key of the agent the plugin names, and of its parent agent for a sub-agent's first call.
    std::string agent{}, parent_agent{};
    // session_bind: the prompt a person last gave the agent tree, sent once by the plugin after it was submitted.
    std::string prompt{};
    std::uint64_t session_idle = 0;
    // apply/reverse/redo: the write holds the scopes it edits for its session.
    bool hold = false;
    // session_close: the sessions to close.
    std::vector<std::string> sessions{};
    std::optional<std::string> end_reason{};
    // Scope symbols (path#name) or whole paths.
    std::vector<std::string> symbols{};
    std::string note{};
    std::string operation{};
    std::string owner{};
    std::string caller_operation{};
    std::string genesis_nonce{};
    std::vector<std::string> expected{};
    std::vector<std::string> source{};
    std::vector<edit> edits{};
    std::string target{};
    std::optional<bool> activation{};
    std::string intent{};
    std::string result{};
    std::string tool{};
    std::vector<std::string> dependencies{};
    std::vector<std::string> decisions{};
    std::vector<object_part> parts{};
    std::string configuration{};
    std::string environment{};
    bool force = false;
    bool capture = false;
    // Size limits for the published state, in bytes; zero is none. The workspace limit bounds the stored history of all its projects.
    std::uint64_t file_limit = 0, project_limit = 0, workspace_limit = 0;
    // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result): bounded constant cannot overflow
    std::uint64_t max_bytes = 1024 * 1024;
    std::uint64_t limit = 100;
    std::vector<std::string> scope_refs{};
    std::vector<semantic::records::scope> analyzed_scopes{};
    std::map<std::string, semantic::place, std::less<>> declaration_ranges{};
    // Function bodies by symbol, registered as references without replying with them.
    std::map<std::string, semantic::place, std::less<>> body_ranges{};
    scope_reprojection scope_hints{};
    std::vector<observation> observations{};
    // The Gateway's fingerprint of an operation before resolving sessions and revisions.
    std::string operation_input{};
    std::optional<edit_refusal> refusal{};
    std::optional<search_command> search{};
    // run_record: the conclusion to keep on the contribution that produced revision.
    std::optional<run_conclusion> run{};
    contribution_options contributions{};
};
struct scope_classification {
    bool body_only = false;
    bool sealed_body_only = false;
    bool comment_or_whitespace_only = false;
    bool ffi_boundary_touched = false;
    std::vector<std::string> touched_files{};
    std::vector<std::string> touched_symbols{};
    std::vector<std::string> touched_ffi_symbols{};
};
struct file_view {
    std::string id, path;
    content::kind kind = content::kind::text;
    std::string digest, text;
    std::uint64_t size = 0;
    bool executable = false;
    std::string encoding = "utf8";
};
struct source_difference {
    std::string type;
    std::optional<file_view> before, after;
};
struct history_entry {
    std::string event, operation, tool, intent, result;
    std::vector<std::string> parents, dependencies;
    std::uint64_t lamport = 0;
    std::string contribution{};
    // The parents as the @N revisions they produced.
    std::vector<std::string> parent_contributions{};
    // The @N revision this contribution produced, or its #N when it produced none.
    std::string revision{};
    std::optional<std::string> session{};
    // history: whether the contribution's changes are active in the projection read; absent for one that only reversed others.
    std::optional<bool> active{};
    // The prompt a person gave the agent tree before this contribution, and the direction it was made on.
    std::optional<std::string> prompt{}, direction{};
    // history: true when the project directory already holds the contribution, from its import or a sync.
    std::optional<bool> synced{};
    // history: the latest conclusion of each target run on the revision this contribution produced.
    std::optional<std::vector<run_conclusion>> runs{};
};
struct coordination_reply {
    std::vector<scope_lock> locks{};
    std::optional<std::uint64_t> lock_observed_at{};
    std::string session{};
    std::vector<session_view> sessions{};
    std::vector<session_view> holding_sessions{};
    std::optional<std::vector<session_close>> closures{};
    std::vector<observation> observations{};
    // Input range indices that intersect the handle's recorded source reads.
    std::vector<std::size_t> observed_ranges{};
    std::optional<source_feedback> conflict_source{};
};
struct publication_labels {
    std::string revision_name{}, base_revision_name{}, contribution{};
};
struct node_reply {
    std::string code = "ok";
    std::string reason{};
    std::string project{};
    std::string operation{};
    std::string version{}, source_digest{}, receipt{}, result{};
    std::string base_version{};
    std::string worldline{};
    std::vector<std::string> frontier{}, missing{}, conflicts{}, objects{};
    std::vector<object_part> parts{};
    std::vector<file_view> files{};
    std::vector<source_difference> changes{};
    std::vector<history_entry> history{};
    json::flatten<coordination_reply> coordination{};
    std::vector<mail_message> messages{};
    // restore: the project configuration the package held, as JSON.
    std::string configuration{};
    bool stale = false;
    bool replayed = false;
    std::optional<bool> no_changes{};
    bool complete = true;
    bool truncated = false;
    std::string completeness_scope = "none";
    std::uint64_t storage_bytes = 0;
    std::vector<semantic::records::scope> scopes{};
    std::map<std::string, semantic::source_anchor, std::less<>> declaration_anchors{};
    // scope_locate: each requested reference's range in the selected version.
    std::map<std::string, semantic::place, std::less<>> located{};
    // apply: body_only when every text edit stays inside a registered body, else declaration_touched.
    std::string reach{};
    // scope_classify: net CRDT change classification from `target` to `revision`, plus reprojected places.
    std::optional<scope_classification> classification{};
    std::vector<std::optional<semantic::place>> reprojected{};
    std::string state_snapshot{};
    std::uint64_t loaded_records = 0, replayed_events = 0, snapshot_events = 0;
    json::flatten<publication_labels> labels{};
    std::optional<search_report> search{};
    std::optional<search_chunk> search_export{};
    std::optional<history_summary> history_overview{};
};
} // namespace nodes
