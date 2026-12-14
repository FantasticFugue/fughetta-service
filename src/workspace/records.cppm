export module workspace:records;
import std;
import dependencies;
import kernel;
import storage;

export namespace workspaces {
namespace fs = std::filesystem;

struct run_id {
    std::uint64_t revision{}, replica{}, ordinal{};
    auto operator<=>(const run_id&) const -> std::strong_ordering = default;
};
using operations = std::vector<crdt::splice<run_id>>;

struct entity {
    static constexpr std::string_view root = "syntax:module";
    std::string module, name, unit{};
    engine::producer origin{};
    std::string discriminator{};
    friend auto operator==(const entity&, const entity&) -> bool = default;
    friend auto operator<=>(const entity&, const entity&) -> std::strong_ordering = default;

    static auto within(std::string_view name, std::string_view group) -> bool {
        return name == group || (name.starts_with(group) && name.substr(group.size()).starts_with('/'));
    }
    static auto related(std::string_view a, std::string_view b) -> bool { return a == root || b == root || within(a, b) || within(b, a); }
};

struct scope_edit {
    std::size_t begin, end, inserted;
    std::string scope;
};

struct author {
    std::string handle{}, prompt{};
};

enum class change_kind : std::uint8_t { write, undo, redo, move, remove };

struct change {
    std::int64_t revision{};
    change_kind kind{};
    std::string path, destination{};
    std::optional<sql::encoded<std::shared_ptr<operations>>> edit{};
    std::string handle{}, prompt{};
    std::int64_t at{};
    std::optional<sql::encoded<std::vector<scope_edit>>> spans{};
    std::string journal{};
    std::int64_t target{};
};

struct dependency_conflict : std::runtime_error {
    std::vector<std::int64_t> revisions;
    dependency_conflict(std::string message, std::vector<std::int64_t> involved) : std::runtime_error(std::move(message)), revisions(std::move(involved)) {}
};
using changes = sql::table<"changes", change, sql::primary_key<&change::journal, &change::revision>>;

struct blame_entry {
    std::int64_t revision{};
    std::string handle{}, prompt{};
    std::int64_t at{};
    bool inserted{}, deleted{};
    std::vector<std::int64_t> blocked_by{};
};

struct base_blob {
    std::string journal{};
    std::string path{};
    std::string digest{};
};
using base_blobs = sql::table<"base_blobs", base_blob, sql::primary_key<&base_blob::journal, &base_blob::path>>;

struct buffer_snapshot {
    std::string journal{};
    std::int64_t revision{};
    std::string digest{};
};
using buffer_snapshots = sql::table<"buffers", buffer_snapshot, sql::primary_key<&buffer_snapshot::journal, &buffer_snapshot::revision>>;

struct lineage {
    std::string project, name, journal, parent{};
    std::int64_t fork{};
};
using lineages = sql::table<"worldlines", lineage, sql::primary_key<&lineage::project, &lineage::name>>;

struct receipt {
    std::string journal, handle, operation, request;
    std::int64_t before{}, after{};
};
using receipts = sql::table<"receipts", receipt, sql::primary_key<&receipt::journal, &receipt::handle, &receipt::operation>>;

struct operation_result {
    std::string journal, handle, operation, response;
};
using operation_results =
    sql::table<"operation_results", operation_result, sql::primary_key<&operation_result::journal, &operation_result::handle, &operation_result::operation>>;
}
