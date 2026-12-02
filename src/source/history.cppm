module;
#include <sqlite3.h>
module engine;
import :state;
import std;
import number;
import constants;
import content;
import meta;
import codec;
import kernel;
import durability;
import archive;
import json;
import selector;
import nodestore;
import host;
import linepattern;

namespace nodes {
using namespace persistence;
auto frontier_version(const std::string& project, const std::vector<std::string>& frontier) -> std::string {
    return digest_of(codec::encode(value::map{{"frontier", strings(frontier)}, {"project_id", project}}));
}

auto local_node::impl::version(const std::vector<std::string>& frontier) -> std::string {
    if (frontier.empty())
        return frontier_version(project, frontier);
    ensure_kernel();
    return frontier_version(project, source.frontier(frontier));
}

auto local_node::impl::revision(const std::string& version_id) const -> std::optional<value> {
    statement q{*db, "SELECT data FROM revisions WHERE id=?1"};
    q.text(1, version_id);
    if (!q.next())
        return {};
    return codec::decode(q.data(0));
}

auto local_node::impl::revision_member(const value& data, std::string_view name) -> std::optional<std::reference_wrapper<const value>> {
    auto& fields = data.object();
    auto found = fields.find(name);
    if (found == fields.end())
        return std::nullopt;
    return std::cref(found->second);
}

auto local_node::impl::revision_text(const value& data, std::string_view name) -> std::string {
    const auto found = revision_member(data, name);
    return found ? found->get().text() : std::string{};
}

auto local_node::impl::revision_number(const value& data, std::string_view name) -> std::uint64_t {
    const auto found = revision_member(data, name);
    return found ? found->get().number() : 0;
}

auto local_node::impl::revision_bool(const value& data, std::string_view name) -> bool {
    const auto found = revision_member(data, name);
    return found && found->get().boolean();
}

auto local_node::impl::conflict_array(const std::map<std::string, std::vector<std::string>, std::less<>>& index) -> value::array {
    value::array out;
    for (auto& [id, conflicts] : index)
        out.emplace_back(value::map{{"conflicts", strings(conflicts)}, {"id", id}});
    return out;
}

auto local_node::impl::conflict_map(const value& data, std::string_view name) -> std::map<std::string, std::vector<std::string>, std::less<>> {
    std::map<std::string, std::vector<std::string>, std::less<>> out;
    if (const auto found = revision_member(data, name))
        for (auto& entry : found->get().list())
            out[entry.at("id").text()] = string_list(entry.at("conflicts"));
    return out;
}

auto local_node::impl::manifest_chain(const std::string& version_id) const -> std::vector<std::pair<std::string, value>> {
    std::vector<std::pair<std::string, value>> chain;
    auto current = version_id;
    for (std::uint64_t depth = 0;; ++depth) {
        if (current.empty() || depth > constants::manifest_chain_limit)
            fail(nodes::code::missing_objects, "version manifest chain is incomplete; reconstruct from the retained archive");
        auto data = revision(current);
        if (!data || revision_text(*data, "root").empty())
            fail(nodes::code::missing_objects, "version manifest is absent; reconstruct from the retained archive");
        chain.emplace_back(current, std::move(*data));
        if (revision_bool(chain.back().second, "full"))
            return chain;
        current = revision_text(chain.back().second, "parent");
    }
}

auto local_node::impl::manifest_files(const std::string& version_id) -> std::map<std::string, std::shared_ptr<const source_file>, std::less<>> {
    auto chain = manifest_chain(version_id);
    std::map<std::string, std::shared_ptr<const source_file>, std::less<>> files;
    for (auto level = chain.rbegin(); level != chain.rend(); ++level) {
        statement q{*db, "SELECT file_id,present,path,digest,kind,size,executable FROM manifest_files WHERE version_id=?1"};
        q.text(1, level->first);
        while (q.next()) {
            auto id = q.data(0);
            ++manifest_rows_read;
            if (!q.number(1)) {
                files.erase(id);
                continue;
            }
            auto file = std::make_shared<source_file>();
            file->id = std::move(id);
            file->path = q.data(2);
            file->digest = q.data(3);
            file->kind = meta::parse<content::kind>(q.data(4)).value();
            file->stored_bytes = q.number(5);
            file->executable = q.number(6) != 0;
            file->stored = &causal;
            file->fragments_ready = false;
            files[file->id] = std::move(file);
        }
    }
    return files;
}

auto local_node::impl::manifest_entry(const std::string& version_id, const std::string& path) -> std::vector<std::shared_ptr<const source_file>> {
    auto chain = manifest_chain(version_id);
    for (auto& [level, data] : chain) {
        statement q{*db, "SELECT file_id,present FROM manifest_paths WHERE version_id=?1 AND path=?2"};
        q.text(1, level);
        q.text(2, path);
        std::vector<std::string> owners;
        bool mentioned = false;
        while (q.next()) {
            mentioned = true;
            ++manifest_rows_read;
            if (q.number(1))
                owners.push_back(q.data(0));
        }
        if (!mentioned)
            continue;
        std::vector<std::shared_ptr<const source_file>> out;
        for (auto& id : owners) {
            auto file = manifest_record(version_id, id);
            if (!file || !(*file)->present || (*file)->path != path)
                fail(nodes::code::missing_objects, "manifest path entry has no file row");
            out.push_back(std::move(*file));
        }
        return out;
    }
    return {};
}

auto local_node::impl::manifest_state(const std::string& version_id, const std::string& file_id) const -> std::optional<std::pair<bool, std::string>> {
    for (auto& [level, data] : manifest_chain(version_id)) {
        statement q{*db, "SELECT present,path FROM manifest_files WHERE version_id=?1 AND file_id=?2"};
        q.text(1, level);
        q.text(2, file_id);
        if (q.next())
            return std::pair{q.number(0) != 0, q.data(1)};
    }
    return {};
}

auto local_node::impl::manifest_record(const std::string& version_id, const std::string& file_id) -> std::optional<std::shared_ptr<source_file>> {
    for (auto& [level, data] : manifest_chain(version_id)) {
        statement f{*db, "SELECT present,path,digest,kind,size,executable FROM manifest_files WHERE version_id=?1 AND file_id=?2"};
        f.text(1, level);
        f.text(2, file_id);
        if (!f.next())
            continue;
        if (!f.number(0))
            return std::shared_ptr<source_file>{};
        auto file = std::make_shared<source_file>();
        file->id = file_id;
        file->path = f.data(1);
        file->digest = f.data(2);
        file->kind = meta::parse<content::kind>(f.data(3)).value();
        file->stored_bytes = f.number(4);
        file->executable = f.number(5) != 0;
        file->stored = &causal;
        file->fragments_ready = false;
        return file;
    }
    return std::nullopt;
}

void local_node::impl::record_revision(const std::string& version_id, const std::vector<std::string>& frontier, const source_state& state,
                                       const std::string& previous_version) {
    auto root = content_root(state.files);
    bool full = true, parent_usable = false;
    std::string parent;
    std::uint64_t depth = 0, parent_depth = 0;
    std::string parent_root;
    if (!previous_version.empty())
        if (auto data = revision(previous_version); data) {
            parent_root = revision_text(*data, "root");
            parent_depth = revision_number(*data, "depth");
            if (!parent_root.empty()) {
                parent_usable = true;
                full = false;
                parent = previous_version;
                depth = parent_depth + 1;
                if (depth >= constants::manifest_chain_limit) {
                    parent.clear();
                    full = true;
                    depth = 0;
                }
            }
        }
    // A state whose files did not change reuses its parent's manifest without deepening the chain.
    bool recorded = false;
    if (auto existing = revision(version_id); existing)
        recorded = !revision_text(*existing, "root").empty() && revision_text(*existing, "root") == root;
    const bool unchanged = !full && root == parent_root;
    if (unchanged)
        depth = parent_depth;
    // The files this revision writes: a snapshot still stores content only for the files it changed.
    std::set<std::string, std::less<>> affected;
    if (!parent_usable) {
        for (auto& [id, file] : state.files)
            affected.insert(id);
    } else if (auto parent_data = revision(previous_version); parent_data) {
        if (const auto previous_frontier = revision_member(*parent_data, "frontier"))
            for (auto& id : source.changed_files(string_list(previous_frontier->get()), frontier))
                affected.insert(id);
    }
    auto store_blob = [&](const source_file& file) {
        if (file.stored)
            return;
        const auto& content = file.content();
        write_blob(file.digest, file.kind, content.size(), file.kind == content::kind::text ? scalar_count(content) : content.size(), content);
    };
    if (!recorded && (!unchanged || full)) {
        statement drop_files{*db, "DELETE FROM manifest_files WHERE version_id=?1"};
        drop_files.text(1, version_id);
        drop_files.next();
        statement drop_paths{*db, "DELETE FROM manifest_paths WHERE version_id=?1"};
        drop_paths.text(1, version_id);
        drop_paths.next();
        statement file_row{*db, "INSERT OR REPLACE INTO manifest_files(version_id,file_id,present,path,digest,kind,size,executable) "
                                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8)"};
        statement path_row{*db, "INSERT OR REPLACE INTO manifest_paths(version_id,path,file_id,present) VALUES(?1,?2,?3,?4)"};
        auto insert_path = [&](std::string_view path, const std::string& id, bool present) {
            path_row.reset();
            path_row.text(1, version_id);
            path_row.text(2, path);
            path_row.text(3, id);
            path_row.number(4, present ? 1 : 0);
            path_row.next();
            ++manifest_rows_written;
        };
        auto insert_file = [&](const source_file& file, bool present, std::string_view path) {
            file_row.reset();
            file_row.text(1, version_id);
            file_row.text(2, file.id);
            static const std::string none;
            file_row.number(3, present ? 1 : 0);
            file_row.text(4, path);
            file_row.text(5, present ? std::string_view{file.digest} : std::string_view{none});
            file_row.text(6, present ? meta::name(file.kind) : std::string_view{none});
            file_row.number(7, present ? file.bytes() : 0);
            file_row.number(8, present && file.executable ? 1 : 0);
            file_row.next();
            ++manifest_rows_written;
        };
        if (full) {
            for (auto& [id, file] : state.files)
                if (file->present) {
                    insert_file(*file, true, file->path);
                    insert_path(file->path, id, true);
                }
        } else if (!unchanged) {
            for (auto& id : affected) {
                auto visible = state.files.find(id);
                auto hidden = state.hidden.find(id);
                const auto file = visible != state.files.end()   ? visible->second
                                  : hidden != state.hidden.end() ? hidden->second
                                                                 : std::shared_ptr<const source_file>{};
                auto prior = manifest_state(parent, id);
                bool present = file && file->present;
                std::string path = file ? file->path : prior && prior->first ? prior->second : std::string{};
                if (present) {
                    insert_file(*file, true, path);
                    if (!prior || !prior->first || prior->second != path)
                        insert_path(path, id, true);
                    if (prior && prior->first && prior->second != path)
                        insert_path(prior->second, id, false);
                } else {
                    source_file tombstone;
                    tombstone.id = id;
                    tombstone.present = false;
                    insert_file(file ? *file : tombstone, false, path);
                    if (prior && prior->first)
                        insert_path(prior->second, id, false);
                    else if (!path.empty())
                        insert_path(path, id, false);
                }
            }
        }
    }
    // Content is written whenever a file's bytes change, whichever manifest shape records it.
    if (!unchanged)
        for (auto& id : affected) {
            auto visible = state.files.find(id);
            if (visible != state.files.end() && visible->second->present)
                store_blob(*visible->second);
        }
    value::array activation;
    for (auto& [id, active] : state.activation)
        activation.emplace_back(value::map{{"id", id}, {"value", active}});
    std::vector<std::string> resolutions;
    for (auto& [id, resolved] : state.resolutions)
        if (resolved)
            resolutions.push_back(id);
    auto data = codec::encode(value::map{{"activation", std::move(activation)},
                                         {"conflicts", strings(state.conflicts)},
                                         {"control_conflicts", conflict_array(state.control_conflicts)},
                                         {"dependency_conflicts", conflict_array(state.dependency_conflicts)},
                                         {"depth", depth},
                                         {"file_conflicts", conflict_array(state.file_conflicts)},
                                         {"frontier", strings(frontier)},
                                         {"full", full},
                                         {"parent", parent},
                                         {"path_conflicts", conflict_array(state.path_conflicts)},
                                         {"resolutions", strings(resolutions)},
                                         {"root", root}});
    statement q{*db, "INSERT INTO revisions(id,data) VALUES(?1,?2) ON CONFLICT(id) DO UPDATE SET data=excluded.data"};
    q.text(1, version_id);
    q.bind(2, data);
    q.next();
}

void local_node::impl::record_head(const std::vector<std::string>& frontier, bool snapshot) {
    ensure_kernel();
    const auto state = source.projection(frontier);
    const auto id = version(frontier);
    const auto parent = !snapshot && head ? version(*head) : std::string{};
    if (parent != id)
        record_revision(id, source.frontier(frontier), *state, parent);
    statement q{*db, "INSERT INTO project_head(singleton,head_version,frontier_json) VALUES(1,?1,?2) "
                     "ON CONFLICT(singleton) DO UPDATE SET head_version=excluded.head_version,frontier_json=excluded.frontier_json"};
    q.text(1, id);
    q.text(2, json::write(frontier));
    q.next();
    name_revision(id);
}

void local_node::impl::name_revision(const std::string& version) {
    if (version.empty())
        return;
    statement insert{*db, "INSERT OR IGNORE INTO revision_numbers(number,version) "
                          "SELECT COALESCE(MAX(number)+1,0),?1 FROM revision_numbers"};
    insert.text(1, version);
    insert.next();
}

auto local_node::impl::revision_label(const std::string& version) const -> std::string {
    if (version.empty())
        return {};
    statement row{*db, "SELECT number FROM revision_numbers WHERE version=?1"};
    row.text(1, version);
    return row.next() ? "@" + std::to_string(row.number(0)) : std::string{};
}

auto local_node::impl::previous_revision(const std::string& version) const -> std::string {
    statement row{*db, "SELECT version FROM revision_numbers "
                       "WHERE number < (SELECT number FROM revision_numbers WHERE version=?1) ORDER BY number DESC LIMIT 1"};
    row.text(1, version);
    return row.next() ? row.data(0) : std::string{};
}

void local_node::impl::root_at(const std::vector<std::string>& frontier) {
    if (direction.empty()) {
        record_head(frontier);
        head = frontier;
        number_directions();
        return;
    }
    // A direction's revision is numbered like main's; only the direction's own frontier moves.
    ensure_kernel();
    const auto id = version(frontier);
    if (const auto parent = head ? version(*head) : std::string{}; parent != id)
        record_revision(id, source.frontier(frontier), *source.projection(frontier), parent);
    name_revision(id);
    statement q{*db, "UPDATE directions SET frontier_json=?2 WHERE name=?1"};
    q.text(1, direction);
    q.text(2, json::write(frontier));
    q.next();
    use_direction(direction, clock_now());
    head = frontier;
}

auto local_node::impl::identity() -> node_reply {
    node_reply out;
    out.project = project;
    out.state_snapshot = state_snapshot;
    out.loaded_records = loaded_records;
    out.replayed_events = replayed_events;
    out.snapshot_events = snapshot_events;
    return out;
}

auto local_node::impl::view(const std::vector<std::string>& frontier, bool include_text, std::string_view path) -> node_reply {
    if (frontier.empty()) {
        auto out = identity();
        out.version = version(frontier);
        out.source_digest = state_digest(source_state{});
        return out;
    }
    ensure_kernel();
    auto out = identity();
    out.frontier = source.frontier(frontier);
    out.version = version(frontier);
    auto append = [&](const std::string& id, const std::string& file_path, content::kind kind, const std::string& digest, std::uint64_t size, bool executable) {
        std::string shown;
        if (include_text) {
            auto content = read_blob(digest);
            shown = kind == content::kind::binary ? hex(content) : std::move(content);
        }
        out.files.push_back({id, file_path, kind, digest, std::move(shown), size, executable, kind == content::kind::binary ? "hex" : "utf8"});
    };
    // A recorded version answers from its manifest chain and content cache; only an unrecorded selection projects events.
    if (auto data = revision(out.version); data) {
        auto root = revision_text(*data, "root");
        if (!root.empty()) {
            out.conflicts = string_list(data->at("conflicts"));
            out.source_digest = state_digest(root, out.conflicts);
            auto append_file = [&](const std::shared_ptr<const source_file>& file) {
                append(file->id, file->path, file->kind, file->digest, file->bytes(), file->executable);
            };
            if (path.empty()) {
                auto files = manifest_files(out.version);
                if (content_root(files) != root)
                    fail(nodes::code::missing_objects, "version manifest is incomplete; reconstruct from the retained archive");
                for (auto& [id, file] : files)
                    append_file(file);
            } else {
                auto files = manifest_entry(out.version, std::string(path));
                // A point read checks the manifest's size against the immutable content it names.
                for (auto& file : files) {
                    statement size{*db, "SELECT raw_bytes FROM blobs WHERE digest=?1"};
                    size.text(1, file->digest);
                    if (!size.next() || size.number(0) != file->stored_bytes)
                        fail(nodes::code::missing_objects, "manifest file size differs from its content");
                    append_file(file);
                }
            }
            return out;
        }
    }
    auto state_owner = source.projection(frontier);
    const auto& state = *state_owner;
    out.source_digest = state.digest;
    out.conflicts = state.conflicts;
    auto append_file = [&](const std::string& id, const std::shared_ptr<const source_file>& f) {
        out.files.push_back({id, f->path, f->kind, f->digest, include_text ? (f->kind == content::kind::binary ? hex(f->content()) : f->content()) : "",
                             f->bytes(), f->executable, f->kind == content::kind::binary ? "hex" : "utf8"});
    };
    if (path.empty()) {
        for (auto& [id, file] : state.files)
            append_file(id, file);
    } else if (auto owners = state.paths.find(path); owners != state.paths.end())
        for (auto& id : *owners->second)
            append_file(id, state.files.find(id)->second);
    return out;
}

auto local_node::impl::compare(const node_request& in, const std::vector<std::string>& heads) -> node_reply {
    require_project_history(in.expected);
    auto current_owner = source.projection(heads);
    auto out = identity();
    out.base_version = version(in.expected);
    out.version = version(heads);
    out.labels.get().base_revision_name = revision_label(out.base_version);
    out.labels.get().revision_name = revision_label(out.version);
    out.frontier = source.frontier(heads);
    out.source_digest = current_owner->digest;
    out.conflicts = current_owner->conflicts;
    const shown budget{in.max_bytes, in.max_bytes};
    out.changes = differences(in.expected, heads, budget);
    return out;
}

auto local_node::impl::search(const node_request& in, const std::vector<std::string>& heads) -> node_reply {
    if (!in.search || in.search->selection.value().query.empty() || in.search->selection.value().query.find_first_of("\r\n") != std::string::npos)
        fail("invalid_argument", "search query must be nonempty and fit on one line");
    const auto& request = in.search->selection.value();
    std::optional<linepattern::regex> regex;
    if (request.regex.value_or(false)) {
        regex.emplace(request.query);
        if (!regex->valid())
            fail("invalid_argument", std::format("Invalid RE2 expression: {}", regex->error()));
    }
    const auto& scope = request.scope.get();
    const auto start_line = scope.start_line.value_or(1);
    const auto end_line = scope.end_line.value_or(std::numeric_limits<std::uint64_t>::max());
    if (!start_line || end_line < start_line || (scope.first_path && scope.last_path && *scope.first_path > *scope.last_path))
        fail("invalid_argument", "search ranges must be ordered and line numbers begin at 1");
    for (const auto& path : {std::cref(scope.first_path), std::cref(scope.last_path), std::cref(scope.glob)})
        if (path.get())
            checked_path(*path.get());
    const auto prefix = scope.path_prefix ? std::string_view{*scope.path_prefix} : std::string_view{};
    if (!prefix.empty())
        checked_path(prefix.ends_with('/') ? prefix.substr(0, prefix.size() - 1) : prefix);
    const auto pattern = scope.glob ? content::detail::split(*scope.glob) : std::vector<std::string_view>{};
    const auto picture = source.projection(heads);
    auto out = identity();
    out.worldline = in.worldline;
    out.version = version(heads);
    out.labels.get().revision_name = revision_label(out.version);
    const auto matches = [&](const source_file& file, std::uint64_t line, std::uint64_t offset, auto visit) {
        const auto loaded = file.stored ? std::optional{file.stored->file_text(file)} : std::nullopt;
        auto bytes = std::string_view{loaded ? *loaded : file.text};
        if (offset > bytes.size())
            fail("invalid_argument", "search export offset exceeds the source file");
        bytes.remove_prefix(offset);
        for (; !bytes.empty() && line <= end_line; ++line) {
            const auto newline = bytes.find_first_of("\r\n");
            const auto body = bytes.substr(0, newline);
            if (line >= start_line && (regex ? regex->matches(body) : body.contains(request.query)) && !visit(line, offset, body))
                return false;
            if (newline == std::string_view::npos)
                break;
            const auto advance = newline + (bytes.substr(newline).starts_with("\r\n") ? 2 : 1);
            bytes.remove_prefix(advance);
            offset += advance;
        }
        return true;
    };
    const auto first_path = scope.first_path ? std::string_view{*scope.first_path} : std::string_view{};
    const auto each_file = [&](std::string_view from, auto visit) {
        for (auto at = picture->paths.lower_bound(std::max({prefix, first_path, from})); at != picture->paths.end(); ++at) {
            const auto& [path, owners] = *at;
            if (!path.starts_with(prefix) || (scope.last_path && path > *scope.last_path))
                break;
            if (owners->empty() || (!pattern.empty() && !content::detail::match_segments(pattern, content::detail::split(path))))
                continue;
            const auto& file = *picture->files.at(*owners->begin());
            if (file.kind == content::kind::text && !visit(path, file))
                break;
        }
    };
    if (in.search->transfer) {
        // Keep the node frame bounded even when a serialized line spans several transfers.
        const auto capacity = std::clamp<std::uint64_t>(in.max_bytes, 4, search_transfer_bytes);
        auto& chunk = out.search_export.emplace();
        const auto& from = in.search->transfer->from;
        each_file(from ? std::string_view{from->path} : std::string_view{}, [&](const auto& path, const source_file& file) {
            const bool resumed = from && from->path == path;
            if (!resumed)
                ++chunk.files;
            auto record_offset = resumed ? from->record_offset : 0;
            return matches(file, resumed ? from->line : 1, resumed ? from->offset : 0, [&](auto line, auto offset, std::string_view body) {
                auto row = "," + json::write(search_match{path, line, std::string{body}});
                if (record_offset > row.size())
                    fail("invalid_argument", "search export offset exceeds the matching record");
                auto end = record_offset + std::min<std::uint64_t>(capacity - chunk.records.size(), row.size() - record_offset);
                while (end > record_offset && end < row.size() && (static_cast<unsigned char>(row[end]) & 0xc0) == 0x80)
                    --end;
                chunk.records.append(row, record_offset, end - record_offset);
                if (end < row.size()) {
                    chunk.next = search_position{path, line, offset, end};
                    return false;
                }
                ++chunk.matches;
                record_offset = 0;
                return true;
            });
        });
        return out;
    }

    auto& report = out.search.emplace();
    struct matched_file {
        std::reference_wrapper<const source_file> file;
        std::uint64_t count = 0, first = 0, last = 0;
    };
    std::vector<matched_file> matching;
    const auto available = in.max_bytes;
    std::uint64_t used = 0;
    each_file({}, [&](const auto& path, const source_file& file) {
        ++report.files;
        matched_file hit{std::cref(file)};
        matches(file, 1, 0, [&](auto line, auto, std::string_view body) {
            if (!hit.count++)
                hit.first = line;
            hit.last = line;
            ++report.matches;
            if (report.overview)
                return true;
            if (report.matches <= in.limit && body.size() <= available - used) {
                search_match item{path, line, std::string{body}};
                const auto bytes = json::write(item).size() + 1;
                if (bytes <= available - used) {
                    used += bytes;
                    report.items.push_back(std::move(item));
                    return true;
                }
            }
            report.overview = true;
            report.items.clear();
            return true;
        });
        if (hit.count)
            matching.push_back(hit);
        return true;
    });
    report.matching_files = matching.size();
    if (!report.overview)
        return out;

    used = 0;
    auto add = [&](std::uint64_t count, search_scope select) {
        search_group group{count, std::move(select)};
        const auto bytes = json::write(group).size() + 1;
        if (bytes <= available - used) {
            used += bytes;
            report.groups.push_back(std::move(group));
        }
    };
    if (matching.size() == 1) {
        const auto& hit = matching.front();
        auto select = scope;
        select.first_path = select.last_path = hit.file.get().path;
        select.start_line = hit.first;
        select.end_line = hit.last;
        if (hit.first < hit.last) {
            const auto middle = std::midpoint(hit.first, hit.last);
            std::uint64_t first_count = 0;
            matches(hit.file.get(), 1, 0, [&](auto line, auto, auto) {
                first_count += line <= middle;
                return true;
            });
            select.end_line = middle;
            add(first_count, select);
            select.start_line = middle + 1;
            select.end_line = hit.last;
            add(hit.count - first_count, std::move(select));
        } else
            add(hit.count, std::move(select));
    } else
        // One count per matching file, as many as the budget holds.
        for (const auto& hit : matching) {
            auto select = scope;
            select.first_path = select.last_path = hit.file.get().path;
            add(hit.count, std::move(select));
        }
    return out;
}

auto local_node::impl::difference_side(const source_file& f, std::optional<shown>& budget) -> file_view {
    std::string text;
    if (!budget)
        text = f.kind == content::kind::binary ? hex(f.content()) : f.content();
    else if (f.kind == content::kind::text && budget->per_side && budget->total) {
        const auto& all = f.content();
        auto most = std::min<std::uint64_t>({budget->per_side, budget->total, all.size()});
        while (most > 0 && most < all.size() && (static_cast<unsigned char>(all[most]) & 0xC0) == 0x80)
            --most;
        text = all.substr(0, most);
        budget->total -= most;
    }
    return {f.id, f.path, f.kind, f.digest, std::move(text), f.bytes(), f.executable, f.kind == content::kind::binary ? "hex" : "utf8"};
}

auto local_node::impl::differences(const std::vector<std::string>& before_heads, const std::vector<std::string>& after_heads, std::optional<shown> budget)
    -> std::vector<source_difference> {
    auto old_owner = source.projection(before_heads), current_owner = source.projection(after_heads);
    const auto& old = *old_owner;
    const auto& current = *current_owner;
    std::vector<source_difference> out;
    for (auto a = old.files.begin(), b = current.files.begin(); a != old.files.end() || b != current.files.end();) {
        std::optional<std::reference_wrapper<const source_file>> before, after;
        if (b == current.files.end() || (a != old.files.end() && a->first < b->first)) {
            before = std::cref(*a->second);
            ++a;
        } else if (a == old.files.end() || b->first < a->first) {
            after = std::cref(*b->second);
            ++b;
        } else {
            before = std::cref(*a->second);
            after = std::cref(*b->second);
            ++a;
            ++b;
        }
        if (before && after && before->get().path == after->get().path && before->get().digest == after->get().digest &&
            before->get().executable == after->get().executable && before->get().kind == after->get().kind)
            continue;
        source_difference change;
        change.type = !before ? "added" : !after ? "removed" : before->get().path != after->get().path ? "moved" : "modified";
        if (before)
            change.before = difference_side(before->get(), budget);
        if (after)
            change.after = difference_side(after->get(), budget);
        out.push_back(std::move(change));
    }
    return out;
}

static auto contribution_number(std::string_view label) -> std::uint64_t {
    if (!label.starts_with('#'))
        fail("invalid_argument", "Use a contribution number such as #14.");
    label.remove_prefix(1);
    const auto result = util::parse_number<std::uint64_t>(label);
    if (!result || !*result || *result > std::numeric_limits<std::int64_t>::max())
        fail("invalid_argument", "Use a positive contribution number such as #14.");
    return *result;
}

auto local_node::impl::history(const node_request& in, const std::vector<std::string>& read) -> node_reply {
    if (!in.target.empty() || in.after)
        fail("invalid_argument", "Use an inclusive contribution range to narrow history.");
    // A direction named in select is looked at with the projection read, the way a handle sent there reads it.
    auto heads = read;
    if (auto named = direction_head(in.contributions.select)) {
        std::ranges::copy(*named, std::back_inserter(heads));
        heads = source.frontier(std::move(heads));
    }
    const auto filter = in.contributions.history_scope.value_or(history_filter{});
    // Bounds come as #N or as the @N an overview group names.
    const auto bound = [&](const std::string& label) {
        return contribution_number(label.starts_with('@') ? contribution_label(resolve_contribution(label)) : label);
    };
    const auto first = filter.first ? bound(*filter.first) : 1;
    const auto last = filter.last ? bound(*filter.last) : std::numeric_limits<std::uint64_t>::max();
    if (last < first)
        fail("invalid_argument", "The last contribution must follow the first contribution.");
    const auto prefix = filter.path_prefix ? std::string_view{*filter.path_prefix} : std::string_view{};
    if (!prefix.empty())
        checked_path(prefix.ends_with('/') ? prefix.substr(0, prefix.size() - 1) : prefix);

    auto out = identity();
    out.worldline = in.worldline;
    out.frontier = source.frontier(heads);
    out.version = version(heads);
    out.labels.get().revision_name = revision_label(out.version);
    auto& overview = out.history_overview.emplace();
    const auto fixed = json::write(filter).size() + 384;
    const auto available = in.max_bytes - std::min<std::uint64_t>(in.max_bytes, fixed);
    std::uint64_t used = 0;
    std::set<std::string, std::less<>> selected;
    if (!in.contributions.select.empty())
        for (auto& id : selection(in.contributions.select, heads, in.session))
            selected.insert(std::move(id));
    // A contribution in the frontier the bound directory last agreed on is already in that directory.
    std::vector<std::vector<std::string>> exchanged;
    for (statement q{*db, "SELECT frontier FROM exchanges"}; q.next();)
        if (auto frontier = json::read<std::vector<std::string>>(q.data(0)))
            exchanged.push_back(std::move(*frontier));
    std::vector<std::string> matches;
    for (const auto& [number, event] : source.numbered_contributions(heads)) {
        if (number < first || number > last)
            continue;
        const std::string id{event};
        if (!in.contributions.select.empty() && !selected.contains(id))
            continue;
        if (filter.handle) {
            const auto member = coordination("receipt-session:" + id);
            if (!member || member->at("id").text() != *filter.handle)
                continue;
        }
        if (!prefix.empty() && !touches(id, prefix))
            continue;
        matches.push_back(id);
        if (out.truncated)
            continue;
        auto entry = entry_of(id);
        if (const auto& batch = get(id, "batch"); batch.at("tool").text() != "source.reverse/1") {
            const auto changes = source.effect_ids(id);
            entry.active = std::ranges::any_of(changes, [&](const auto& effect) { return source.active(heads, effect); });
        }
        if (std::ranges::any_of(exchanged, [&](const auto& frontier) { return source.includes(frontier, id); }))
            entry.synced = true;
        const auto bytes = json::write(entry).size() + 1;
        if (matches.size() > in.limit || bytes > available - used) {
            out.truncated = true;
            out.history.clear();
        } else {
            used += bytes;
            out.history.push_back(std::move(entry));
        }
    }
    overview.matches = matches.size();
    if (out.truncated && matches.size() > 1) {
        constexpr std::size_t max_groups = 8;
        const auto groups = std::min(max_groups, matches.size());
        used = 0;
        for (std::size_t group = 0; group < groups; ++group) {
            const auto begin = group * matches.size() / groups, end = (group + 1) * matches.size() / groups;
            history_group item{selection_label(matches[begin]), selection_label(matches[end - 1]), end - begin};
            const auto bytes = json::write(item).size() + 1;
            if (bytes > available - used)
                break;
            used += bytes;
            overview.groups.push_back(std::move(item));
        }
    }
    return out;
}

auto local_node::impl::entry_of(const std::string& id) -> history_entry {
    auto& b = get(id, "batch");
    auto& caller = b.at("caller_operation").text();
    history_entry entry{id,
                        caller.empty() ? b.at("operation").text() : caller,
                        b.at("tool").text(),
                        b.at("intent").text(),
                        get(b.at("result").text(), "blob").at("data").raw(),
                        string_list(b.at("parents")),
                        string_list(b.at("dependencies")),
                        b.at("lamport").number(),
                        contribution_label(id),
                        {}};
    for (const auto& parent : entry.parents)
        entry.parent_contributions.push_back(selection_label(parent));
    entry.revision = selection_label(id);
    if (const auto member = coordination("receipt-session:" + id))
        entry.session = member->at("id").text();
    if (const auto prompt = coordination("receipt-prompt:" + id))
        if (const auto text = coordination("prompt:" + prompt->at("digest").text()))
            entry.prompt = text->at("text").text();
    if (const auto saved = coordination("receipt-direction:" + id))
        entry.direction = saved->at("name").text();
    if (const auto saved = coordination("run-conclusions:" + id))
        if (auto runs = json::read<std::vector<run_conclusion>>(saved->at("runs").text()); runs && !runs->empty())
            entry.runs = std::move(*runs);
    return entry;
}

auto local_node::impl::record_run(const node_request& in) -> node_reply {
    if (!in.run || in.run->target.empty() || !in.revision.starts_with('@'))
        fail("invalid_argument", "a run record names an @N revision and a run conclusion");
    const auto id = resolve_contribution(in.revision);
    const auto key = "run-conclusions:" + id;
    std::vector<run_conclusion> runs;
    if (const auto saved = coordination(key))
        if (auto stored = json::read<std::vector<run_conclusion>>(saved->at("runs").text()))
            runs = std::move(*stored);
    std::erase_if(runs, [&](const auto& run) { return run.target == in.run->target; });
    runs.push_back(*in.run);
    transaction tx{*db};
    metadata(key, codec::encode(value::map{{"runs", json::write(runs)}}));
    tx.commit();
    return identity();
}

auto local_node::impl::contribution_label(const std::string& id) const -> std::string {
    statement row{*db, "SELECT seq FROM events WHERE event_id=?1"};
    row.text(1, id);
    if (!row.next())
        fail(nodes::code::storage_failure, "contribution is absent from the event index");
    return "#" + std::to_string(row.number(0) + 1);
}

static auto numbered_revision(std::string_view label) -> std::uint64_t {
    if (!label.starts_with('@'))
        fail("invalid_argument", "Select contributions with @N, @a..@b or a handle name.");
    label.remove_prefix(1);
    const auto result = util::parse_number<std::uint64_t>(label);
    if (!result || *result > std::numeric_limits<std::int64_t>::max())
        fail("invalid_argument", "Select contributions with @N, @a..@b or a handle name.");
    return *result;
}

auto local_node::impl::resolve_contribution(const std::string& target) const -> std::string {
    if (target.starts_with('@')) {
        statement row{*db, "SELECT r.id FROM receipts r JOIN revision_numbers n ON n.version=r.version WHERE n.number=?1"};
        row.number(1, numbered_revision(target));
        if (!row.next())
            fail("not_found", target + " names no contribution");
        return row.data(0);
    }
    if (!target.starts_with('#'))
        return target;
    const auto value = contribution_number(target);
    statement row{*db, "SELECT event_id FROM events WHERE seq=?1"};
    row.number(1, value - 1);
    if (!row.next())
        fail(nodes::code::missing_objects, "contribution not found");
    return row.data(0);
}

auto local_node::impl::touches(const std::string& id, std::string_view prefix) -> bool {
    const auto& batch = get(id, "batch");
    auto parents = string_list(batch.at("parents"));
    std::set<std::string, std::less<>> files;
    for (const auto& effect : batch.at("effects").list()) {
        const auto& kind = effect.at("type").text();
        if (kind == "activate") {
            for (const auto& target : effect.at("selections").list()) {
                statement file{*db, "SELECT file_id FROM file_effects WHERE effect_id=?1"};
                file.text(1, target.text());
                while (file.next())
                    files.insert(file.data(0));
            }
        } else if (kind != "resolve") {
            if (kind == "path" && effect.at("value").text().starts_with(prefix))
                return true;
            files.insert(effect.at("file").text());
        }
    }
    if (files.empty())
        return false;
    const auto before = source.projection(parents);
    return std::ranges::any_of(files, [&](const auto& identity) {
        if (auto file = before->files.find(identity); file != before->files.end())
            return file->second->path.starts_with(prefix);
        if (auto file = before->hidden.find(identity); file != before->hidden.end())
            return file->second->path.starts_with(prefix);
        return false;
    });
}

auto local_node::impl::selection(const std::string& select, const std::vector<std::string>& heads, const std::string& caller, std::string_view path)
    -> std::vector<std::string> {
    ensure_kernel();
    selector::parsed parsed;
    try {
        parsed = selector::parse(select);
    } catch (const std::invalid_argument& error) {
        fail("invalid_argument", error.what());
    }
    std::vector<std::string> out;
    if (const auto* range = std::get_if<selector::revisions>(&parsed)) {
        statement rows{*db, "SELECT r.id FROM receipts r JOIN revision_numbers n ON n.version=r.version JOIN events e ON e.event_id=r.id "
                            "WHERE n.number BETWEEN ?1 AND ?2 ORDER BY e.seq"};
        rows.number(1, range->first);
        rows.number(2, range->last);
        while (rows.next())
            if (source.includes(heads, rows.data(0)))
                out.push_back(rows.data(0));
        if (out.empty())
            fail("not_found", range->first == range->last ? select + " names no contribution" : "no contribution produced a revision in " + select);
    } else if (const auto* named = std::get_if<selector::direction>(&parsed)) {
        if (!direction_head(named->name))
            fail("not_found", "no direction named " + select);
        for (const auto& [number, event] : source.numbered_contributions(heads))
            if (const std::string id{event}; contribution_direction(id) == select)
                out.push_back(id);
        if (out.empty())
            fail("not_found", "direction " + select + " has no contributions");
    } else {
        for (const auto& [number, event] : source.numbered_contributions(heads)) {
            const std::string id{event};
            if (const auto member = coordination("receipt-session:" + id); member && member->at("id").text() == select)
                out.push_back(id);
        }
        if (out.empty())
            fail("not_found", "handle " + select + " has no contributions here");
    }
    if (!path.empty()) {
        checked_path(path.ends_with('/') ? path.substr(0, path.size() - 1) : path);
        std::erase_if(out, [&](const std::string& id) { return !touches(id, path); });
        if (out.empty())
            fail("not_found", "no contribution in " + select + " touches " + std::string{path});
    }
    if (session_parent(caller)) {
        // A sub-agent's handle reaches its own contributions and those of its descendants.
        for (const auto& id : out) {
            const auto member = coordination("receipt-session:" + id);
            auto owner = member ? member->at("id").text() : std::string{};
            while (!owner.empty() && owner != caller)
                owner = session_parent(owner).value_or("");
            if (owner.empty())
                fail("not_yours", selection_label(id) + " belongs to another handle; a sub-agent selects only its own contributions");
        }
    }
    return out;
}

auto local_node::impl::selection_label(const std::string& id) const -> std::string {
    statement row{*db, "SELECT version FROM receipts WHERE id=?1"};
    row.text(1, id);
    if (row.next())
        if (auto label = revision_label(row.data(0)); !label.empty())
            return label;
    return contribution_label(id);
}

auto local_node::impl::contribution(const node_request& in) -> node_reply {
    if (in.target.empty())
        fail(nodes::code::invalid_record, "a contribution names a history entry");
    ensure_kernel();
    const auto target = resolve_contribution(in.target);
    if (!has_object(target) || get(target).at("kind").text() != "batch")
        fail(nodes::code::missing_objects, "no batch has this history entry");
    if (!head || !source.includes(*head, target))
        fail("not_found", "the contribution is outside this project history");
    const auto& b = get(target, "batch");
    auto parents = string_list(b.at("parents"));
    const std::vector<std::string> after{target};
    auto out = identity();
    out.worldline = "main";
    out.history.push_back(entry_of(target));
    out.base_version = version(parents);
    out.version = version(after);
    out.labels.get().base_revision_name = revision_label(out.base_version);
    out.labels.get().revision_name = revision_label(out.version);
    // A shown text shorter than its file's size is cut.
    out.changes = differences(parents, after, shown{in.max_bytes, 16u << 20});
    return out;
}

auto local_node::impl::receipt(const std::string& id, bool replayed) -> node_reply {
    if (id.starts_with("operation:")) {
        auto saved = coordination(id);
        if (!saved)
            fail(nodes::code::outcome_unknown, "operation receipt not found");
        auto reply = json::read<node_reply>(saved->at("reply").text());
        if (!reply)
            fail(nodes::code::storage_failure, "operation receipt is unreadable");
        reply->replayed = replayed;
        return std::move(*reply);
    }
    statement row{*db, "SELECT r.operation,r.caller_operation,r.result,r.prior,r.frontier,r.version,r.base_version,r.reach,COALESCE(e.seq+1,0) "
                       "FROM receipts r LEFT JOIN events e ON e.event_id=r.id WHERE r.id=?1"};
    row.text(1, id);
    if (!row.next())
        fail(nodes::code::outcome_unknown, "original receipt has not been committed");
    auto out = identity();
    out.frontier = string_list(codec::decode(row.data(4)).at("frontier"));
    out.version = row.data(5);
    out.base_version = row.data(6);
    out.worldline = "main";
    out.labels.get().revision_name = revision_label(out.version);
    out.labels.get().base_revision_name = revision_label(out.base_version);
    out.reach = row.data(7);
    if (const auto contribution = row.number(8); contribution != 0)
        out.labels.get().contribution = "#" + std::to_string(contribution);
    auto record_state = [&] {
        ensure_kernel();
        auto state_owner = source.projection(out.frontier);
        out.source_digest = state_owner->digest;
        out.conflicts = state_owner->conflicts;
    };
    if (auto data = revision(out.version); data) {
        auto root = revision_text(*data, "root");
        if (!root.empty()) {
            out.conflicts = string_list(data->at("conflicts"));
            out.source_digest = state_digest(root, out.conflicts);
        } else
            record_state();
    } else
        record_state();
    // The digest describes the entire resulting revision. A receipt reports only conflicts introduced by its own contribution.
    if (out.labels.get().contribution.empty())
        out.conflicts.clear();
    if (!out.conflicts.empty()) {
        std::vector<std::string> before;
        if (auto data = revision(out.base_version); data && !revision_text(*data, "root").empty())
            before = string_list(data->at("conflicts"));
        else {
            ensure_kernel();
            before = source.projection(string_list(codec::decode(row.data(3)).at("frontier")))->conflicts;
        }
        std::erase_if(out.conflicts, [&](const auto& conflict) { return std::ranges::contains(before, conflict); });
    }
    out.receipt = id;
    out.operation = row.data(1).empty() ? row.data(0) : row.data(1);
    out.result = get(row.data(2), "blob").at("data").raw();
    if (auto recorded = coordination("receipt-session:" + id))
        out.coordination.get().session = recorded->at("id").text();
    out.replayed = replayed;
    return out;
}

void local_node::impl::binding(const std::string& operation, const std::string& digest, const std::string& result) {
    statement q{*db, "INSERT INTO bindings(author,operation,digest,receipt) VALUES(?1,?2,?3,?4) ON CONFLICT(author,operation) DO UPDATE SET "
                     "receipt=excluded.receipt WHERE digest=excluded.digest"};
    q.text(1, writer);
    q.text(2, operation);
    q.text(3, digest);
    q.text(4, result);
    q.next();
}

void local_node::impl::record_outcome(const node_request& in, node_reply& reply, const std::string& digest) {
    reply.operation = in.caller_operation;
    reply.receipt = "operation:" + in.operation;
    metadata(reply.receipt, codec::encode(value::map{{"reply", json::write(reply)}}));
    binding(in.operation, digest, reply.receipt);
}

auto local_node::impl::executed(const std::string& operation) -> std::optional<std::string> {
    statement q{*db, "SELECT receipt FROM bindings WHERE author=?1 AND operation=?2"};
    q.text(1, writer);
    q.text(2, operation);
    if (q.next() && !q.data(0).empty())
        return q.data(0);
    return {};
}

auto local_node::impl::retry(const node_request& in, const std::string& digest) -> std::optional<node_reply> {
    statement q{*db, "SELECT digest,receipt FROM bindings WHERE author=?1 AND operation=?2"};
    q.text(1, writer);
    q.text(2, in.operation);
    if (!q.next())
        return {};
    if (q.data(0) != digest)
        fail(nodes::code::identity_conflict, "operation ID has different input");
    if (q.data(1).empty())
        return {};
    return receipt(q.data(1), true);
}

auto local_node::impl::commit(const node_request& in, const std::string& request_digest, const std::vector<std::string>& prior,
                              const std::vector<std::string>& frontier, const std::string& event, const std::string& result_id) -> std::string {
    const auto& id = event;
    statement record{*db, "INSERT INTO receipts(id,operation,caller_operation,author,result,prior,frontier,version,base_version) "
                          "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)"};
    record.text(1, id);
    record.text(2, in.operation);
    record.text(3, in.caller_operation);
    record.text(4, writer);
    record.text(5, result_id);
    record.bind(6, codec::encode(value::map{{"frontier", strings(prior)}}));
    record.bind(7, codec::encode(value::map{{"frontier", strings(frontier)}}));
    record.text(8, version(frontier));
    record.text(9, version(prior));
    record.next();
    if (!in.session.empty()) {
        metadata("receipt-session:" + id, codec::encode(value::map{{"id", in.session}}));
        if (auto prompt = session_prompt(in.session); !prompt.empty())
            metadata("receipt-prompt:" + id, codec::encode(value::map{{"digest", prompt}}));
    }
    if (!direction.empty())
        metadata("receipt-direction:" + id, codec::encode(value::map{{"name", direction}}));
    binding(in.operation, request_digest, id);
    root_at(frontier);
    return id;
}

void local_node::impl::record_refusal(const node_request& in, node_reply& reply) {
    auto digest = in.operation_input.empty() ? digest_of(codec::encode(request_body(in, project))) : in.operation_input;
    transaction tx{*db};
    const bool conflict = reply.code == "stale_scope" || reply.code == "scope_conflict" || reply.code == "callee_contract_changed" ||
                          reply.code == "dependency_conflict" || reply.code == nodes::code::source_conflict || reply.code == "ambiguous_edit" ||
                          reply.code == "ambiguous_observation";
    if (conflict && !in.operation_input.empty()) {
        if (auto previous = retry(in, digest))
            reply = std::move(*previous);
        else {
            const auto& feedback = reply.coordination.get().conflict_source;
            const auto active = sessions();
            if (feedback && !in.session.empty() && !reply.version.empty() &&
                std::ranges::any_of(active, [&](const auto& row) { return row.id == in.session; })) {
                ensure_kernel();
                const auto heads = selected_heads(reply.version);
                const auto state = source.projection(heads);
                for (const auto& quoted : feedback->ranges) {
                    auto path = state->paths.find(quoted.range.path);
                    if (quoted.text && path != state->paths.end() && path->second->size() == 1)
                        record_observation(in.session, reply.version, *state, {.range = quoted.range, .file = {}, .version = {}});
                }
            }
            record_outcome(in, reply, digest);
        }
        tx.commit();
        return;
    }
    statement q{*db, "INSERT OR IGNORE INTO bindings(author,operation,digest,receipt) VALUES(?1,?2,?3,'')"};
    q.text(1, writer);
    q.text(2, in.operation);
    q.text(3, digest);
    q.next();
    tx.commit();
}

void local_node::impl::interrupt_at(std::string_view boundary) {
    if (const auto value = host::environment_value("NODE_FAULT"); value && boundary == *value)
        std::_Exit(86);
}
} // namespace nodes
