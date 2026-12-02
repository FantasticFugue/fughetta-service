export module semantic;
import std;
import json;
import profiles;
export import records;

export namespace semantic {
struct preparation_history {
    std::string key;
    std::optional<view_id> previous{};
};
struct view {
    // The store allocates the ID when it publishes the view.
    view_id id{};
    snapshot_vector snapshots;
    std::string configuration{};
    std::vector<input_object> effective_profile{};
    query_defaults defaults{};
    std::map<unit_id, std::vector<shard_id>> units{};
    semantic::coverage coverage{};
    json::literal<"pending", "published", "expired"> state{};
    std::optional<language::computation> computation{};
    std::map<unit_id, std::vector<shard_id>> checkpoint{};
    std::vector<shard_receipt> receipts{};
    std::vector<artifact_receipt> artifact_receipts{};
    std::optional<preparation_history> preparation{};
    // Units the preparation took from earlier work or the public index instead of computing them.
    std::uint64_t reused_units = 0;

    auto has_deferred_work() const -> bool { return std::ranges::any_of(coverage.missing, &semantic::missing::deferred); }
};
inline auto schemas() -> json::value {
    json::object out;
    out["request"] = json::schema<request>();
    out["result"] = json::schema<result>();
    out["shard"] = json::schema<shard>();
    out["view"] = json::schema<view>();
    out["helper"] = language::helper::schemas();
    return out;
}
} // namespace semantic
