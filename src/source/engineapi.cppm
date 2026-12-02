export module engine:api;
import std;
export import nodes;
import codec;
import kernel;
import archive;
import utility;

export namespace nodes {
auto decode_causal(std::string_view bytes, std::size_t event) -> causal_set;

struct node_work {
    std::uint64_t projected_files = 0, manifest_rows_read = 0, blob_reads = 0, manifest_rows_written = 0, blob_writes = 0, state_bytes_written = 0;
    bool causal_loaded = false;
    std::uint64_t causal_headers_read = 0, causal_effects_read = 0, file_histories_read = 0, file_payloads_read = 0, state_bytes_read = 0;
    std::string causal_scope = "none";
    std::uint64_t cache_evictions = 0, state_bytes_decoded = 0;
};
// Asked as each write transaction commits; a throw refuses the write.
class commit_check {
public:
    virtual void check() = 0;

protected:
    ~commit_check() = default;
};

// A file as the bound directory held it when the two last agreed.
struct exchanged_file {
    std::string path, digest;
    std::uint64_t size = 0;
    bool executable = false, binary = false;
    friend auto operator==(const exchanged_file&, const exchanged_file&) -> bool = default;
};
// What a directory and the project last agreed on: `files` is the projection of `frontier`. While `pending` names an operation,
// `staged` is what the directory held when that operation was sent; it replaces `files` once the operation is known to have committed.
struct exchange_record {
    std::vector<std::string> frontier;
    std::vector<exchanged_file> files;
    std::string pending;
    std::vector<exchanged_file> staged;
};

class local_node {
    struct impl;
    std::unique_ptr<impl> state_;

public:
    explicit local_node(std::filesystem::path root, bool rebuild = false, bool read_only = false);
    local_node(const local_node&) = delete;
    ~local_node();
    auto call(const node_request& in) -> node_reply;
    auto initialize(std::string genesis_nonce = {}) -> node_reply;
    auto project_id() const -> std::string;
    auto node_id() const -> std::string;
    auto statistics() const -> node_work;
    auto coordination_counts() const -> coordination_usage;
    auto session_deadline() const -> std::optional<std::uint64_t>;
    void expire_idle_sessions();
    auto exchanged(std::string_view directory) const -> std::optional<exchange_record>;
    void record_exchange(std::string_view directory, const exchange_record& record);
    // The directory the project was imported from; a project binds at most one.
    auto bound_directory() const -> std::optional<std::string>;
    // `check`, while set, is asked as each write commits.
    void confirm_with(std::optional<std::reference_wrapper<commit_check>> check);
};
} // namespace nodes
