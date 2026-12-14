export module workspace:tree;
import std;
import content;
import dependencies;
import kernel;
import projectmodel;
import cas;
import :records;
import :document;

export namespace workspaces {
struct holding {
    std::string scope;
    std::int64_t revision{};
};
struct edit_values {
    engine::projections graph;
    std::shared_ptr<const document> predecessor;
    engine::derived<crdt::text_buffer<run_id>> operations;
    engine::derived<document> visible;
    engine::derived<projection> complete;
    engine::derived<std::vector<holding>> scopes;
    explicit edit_values(std::int64_t revision)
        : operations("edit.runs", std::to_string(revision), graph.generation), visible("edit.document", std::to_string(revision), graph.generation),
          complete("edit.filter", std::to_string(revision), graph.generation), scopes("edit.ownership", std::to_string(revision), graph.generation) {}
};
struct stored_text {
    cas::directory objects;
    content::hash digest{};
};

struct node;
using entry = std::shared_ptr<const node>;
struct node {
    fs::path backing;
    bool directory{};
    std::map<std::string, entry, std::less<>> children;
    std::int64_t revision{};
    std::shared_ptr<edit_values> values{};
    entry previous{};
    std::shared_ptr<const std::string> pinned_base{};
    std::shared_ptr<const operations> edits{};
    bool reverting{};
    std::weak_ptr<edit_values> retained{};
    std::shared_ptr<engine::projections> facts{};
    engine::node_id operation{};
    std::optional<stored_text> stored{};
};

struct scope_claim {
    std::string path;
    std::int64_t revision;
    std::vector<scope_edit> edits;
};

struct held_scope {
    entity scope;
    std::int64_t revision{};
    std::string handle, prompt;
    std::int64_t at{};
};

struct directory_snapshot {
    std::map<std::string, entry, std::less<>> entries;
    std::vector<std::pair<fs::path, fs::file_time_type>> directories;

    auto current() const -> bool {
        return std::ranges::all_of(directories, [](const auto& item) {
            std::error_code failed;
            return fs::last_write_time(item.first, failed) == item.second && !failed;
        });
    }

    auto select(std::string_view pattern) const -> std::shared_ptr<const projectmodel::source_layout> {
        return facts.derive<projectmodel::source_layout>("edit.select", std::string{pattern}, [&] {
            auto result = std::make_shared<projectmodel::source_layout>();
            const projectmodel::source_filter filter{pattern};
            content::sha256 names;
            for (const auto& [path, file] : entries) {
                if (file->directory || !filter.matches(path))
                    continue;
                result->paths.push_back(path);
                names.update(path);
                names.update(std::string_view{"\0", 1});
            }
            result->digest = content::to_hex(names.finish());
            return result;
        });
    }
    engine::projections facts;
};
}
