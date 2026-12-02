// Import a directory into a project once, then sync the two many times, keeping relative paths, bytes and the executable bit.
export module directories;
import std;
import json;
import content;
import codec;
import constants;
import durability;
import engine;
import protocol;

export namespace directories {
namespace detail {
using nodes::exchange_record;
using nodes::exchanged_file;

struct refused : std::runtime_error {
    std::string code;
    std::vector<std::string> paths;
    refused(std::string_view c, std::string why, std::vector<std::string> p) : std::runtime_error(std::move(why)), code(c), paths(std::move(p)) {}
};

auto checked(const nodes::node_reply& reply, std::string_view doing) -> const nodes::node_reply& {
    if (reply.code != nodes::code::ok)
        nodes::fail(reply.code, std::format("{} failed: {}", doing, reply.reason));
    return reply;
}

auto binary(std::string_view bytes) -> bool {
    if (bytes.find('\0') != std::string_view::npos)
        return true;
    try {
        (void)nodes::scalars(bytes);
    } catch (const nodes::error& error) {
        if (error.code != nodes::code::invalid_record)
            throw;
        return true;
    }
    return false;
}

auto slurp(const std::filesystem::path& path, std::uint64_t limit) -> std::string {
    std::string out;
    for (auto piece : durability::read_plain(path, limit))
        out.append(reinterpret_cast<const char*>(piece.data()), piece.size());
    return out;
}

struct exchange_note {
    std::string tool, directory;
};

struct scanned {
    exchanged_file entry;
    std::string bytes;
};

// The directory's files with their bytes; `.git` at any depth, ignored paths and temporary files are left out.
auto scan(const std::filesystem::path& root, std::span<const std::string> ignore, std::uint64_t file_limit) -> std::map<std::string, scanned, std::less<>> {
    std::map<std::string, scanned, std::less<>> out;
    std::vector<std::string> unsupported;
    std::error_code ec;
    auto it = std::filesystem::recursive_directory_iterator(root, ec);
    if (ec)
        throw std::system_error(ec, std::format("cannot scan {}", root.string()));
    for (auto end = std::filesystem::recursive_directory_iterator{}; it != end; it.increment(ec)) {
        if (ec)
            throw std::system_error(ec, std::format("cannot scan {}", root.string()));
        auto rel = it->path().lexically_relative(root).generic_string();
        auto status = it->symlink_status();
        if (it->path().filename() == ".git" || content::ignored(ignore, rel) || rel.ends_with(constants::temporary_suffix)) {
            if (std::filesystem::is_directory(status))
                it.disable_recursion_pending();
            continue;
        }
        if (std::filesystem::is_directory(status))
            continue;
        if (!std::filesystem::is_regular_file(status)) {
            unsupported.push_back(rel);
            continue;
        }
        if (file_limit && it->file_size() > file_limit) {
            unsupported.push_back(rel);
            continue;
        }
        auto bytes = slurp(it->path(), file_limit ? file_limit : std::numeric_limits<std::uint64_t>::max());
        exchanged_file entry{rel, content::hash_of(bytes).str(), bytes.size(), durability::is_executable(it->path()), binary(bytes)};
        out.emplace(rel, scanned{std::move(entry), std::move(bytes)});
    }
    if (ec)
        throw std::system_error(ec, std::format("cannot scan {}", root.string()));
    if (!unsupported.empty())
        throw refused{nodes::code::unsupported_content,
                      "the directory holds symbolic links, special files or files over the size limit, which a project cannot keep", std::move(unsupported)};
    return out;
}

auto by_path(const std::vector<exchanged_file>& files) -> std::map<std::string, exchanged_file, std::less<>> {
    std::map<std::string, exchanged_file, std::less<>> out;
    for (const auto& f : files)
        out.emplace(f.path, f);
    return out;
}

auto listed(const nodes::node_reply& tree) -> std::vector<exchanged_file> {
    std::vector<exchanged_file> out;
    for (const auto& f : tree.files)
        out.push_back({f.path, f.digest, f.size, f.executable, f.kind == content::kind::binary});
    std::ranges::sort(out, {}, &exchanged_file::path);
    return out;
}

// Settle an import whose answer was lost: keep its files if it committed, forget it if it did not.
auto settled(nodes::local_node& node, std::string_view directory) -> std::optional<exchange_record> {
    auto record = node.exchanged(directory);
    if (!record || record->pending.empty())
        return record;
    auto done = node.call({.action = "receipt", .operation = record->pending, .owner = node.node_id()});
    if (done.code == nodes::code::ok) {
        record->frontier = {done.receipt};
        record->files = std::move(record->staged);
    } else if (done.code != nodes::code::outcome_unknown)
        checked(done, "reading the last import's receipt");
    record->pending.clear();
    record->staged.clear();
    node.record_exchange(directory, *record);
    return record;
}

auto revision_name(nodes::local_node& node) -> std::string { return checked(node.call({.action = "head"}), "reading the mainline").labels.get().revision_name; }

// Take the directory's changes since the agreed base into the project as one contribution; the CRDT merges them with concurrent writes.
auto inbound(nodes::local_node& node, const jobs::node_exchange& in, const std::string& directory) -> jobs::exchange_reply {
    const std::filesystem::path root{directory};
    auto files = scan(root, in.ignore, in.file_limit);
    if (node.project_id().empty())
        checked(node.initialize(), "creating the project history");
    auto record = settled(node, directory);
    if (!record) {
        auto head = checked(node.call({.action = "head"}), "reading the mainline");
        auto tree = checked(node.call({.action = "tree", .revision = head.version}), "listing the mainline");
        record = exchange_record{head.frontier, listed(tree), {}, {}};
    }
    auto base = by_path(record->files);
    std::vector<nodes::edit> edits;
    std::vector<std::string> unsupported;
    std::vector<exchanged_file> staged;
    for (auto& [path, file] : files) {
        staged.push_back(file.entry);
        const auto& entry = file.entry;
        auto found = base.find(path);
        if (found == base.end()) {
            edits.push_back({.kind = entry.binary ? nodes::edit_kind::binary_create : nodes::edit_kind::create,
                             .path = path,
                             .text = entry.binary ? nodes::hex(file.bytes) : std::move(file.bytes),
                             .executable = entry.executable});
            continue;
        }
        const auto& was = found->second;
        if (was.binary != entry.binary) {
            unsupported.push_back(path + (entry.binary ? " (a text file became binary)" : " (a binary file became text)"));
            continue;
        }
        if (was.digest != entry.digest)
            edits.push_back({.kind = entry.binary ? nodes::edit_kind::binary : nodes::edit_kind::write,
                             .path = path,
                             .text = entry.binary ? nodes::hex(file.bytes) : std::move(file.bytes)});
        if (was.executable != entry.executable)
            edits.push_back({.kind = nodes::edit_kind::mode, .path = path, .executable = entry.executable});
    }
    for (const auto& [path, was] : base) {
        if (files.contains(path))
            continue;
        // A path the project now ignores was left out of the scan, not deleted from the directory.
        if (content::ignored(in.ignore, path) || std::filesystem::exists(std::filesystem::symlink_status(root / path))) {
            staged.push_back(was);
            continue;
        }
        edits.push_back({.kind = nodes::edit_kind::remove, .path = path});
    }
    if (!unsupported.empty())
        throw refused{nodes::code::unsupported_content, "a file changed between text and binary; remove it in one sync and add it in the next",
                      std::move(unsupported)};
    std::ranges::sort(staged, {}, &exchanged_file::path);
    jobs::exchange_reply out{.files = files.size()};
    if (edits.empty()) {
        record->files = std::move(staged);
        node.record_exchange(directory, *record);
        out.revision = revision_name(node);
        return out;
    }
    const std::string_view tool = in.action == jobs::exchange_action::bind ? "import" : "sync";
    auto operation = nodes::hex(nodes::random_bytes(32));
    record->pending = operation;
    record->staged = staged;
    node.record_exchange(directory, *record);
    out.received = edits.size();
    auto reply = node.call({.action = "apply",
                            .operation = operation,
                            .owner = node.node_id(),
                            .caller_operation = operation,
                            .expected = record->frontier,
                            .edits = std::move(edits),
                            .intent = std::format("{} {}", tool, directory),
                            .result = json::write(exchange_note{std::format("workspace.{}/1", tool), directory}),
                            .tool = std::format("workspace.{}/1", tool),
                            .file_limit = in.file_limit,
                            .project_limit = in.project_limit});
    if (reply.code != nodes::code::ok) {
        // The node refused the change, so nothing committed.
        if (reply.code != nodes::code::outcome_unknown) {
            record->pending.clear();
            record->staged.clear();
            node.record_exchange(directory, *record);
        }
        checked(reply, "taking in the directory");
    }
    node.record_exchange(directory, exchange_record{{reply.receipt}, std::move(staged), {}, {}});
    out.revision = reply.labels.get().revision_name;
    return out;
}

struct on_disk {
    bool present = false;
    std::string digest;
    bool executable = false;
    friend auto operator==(const on_disk&, const on_disk&) -> bool = default;
};

auto state(const exchanged_file& f) -> on_disk { return {true, f.digest, f.executable}; }

// What the directory holds at `path`; anything other than a plain file reads as an unhashable change.
auto observe(const std::filesystem::path& root, const std::string& path) -> on_disk {
    auto at = root;
    for (const auto& part : std::filesystem::path{path}) {
        at /= part;
        auto status = std::filesystem::symlink_status(at);
        if (!std::filesystem::exists(status))
            return {};
        if (std::filesystem::is_symlink(status))
            return {true, "symlink", false};
    }
    auto status = std::filesystem::symlink_status(at);
    if (!std::filesystem::is_regular_file(status))
        return {true, "special", false};
    return {true, content::hash_of(slurp(at, std::numeric_limits<std::uint64_t>::max())).str(), durability::is_executable(at)};
}

auto bytes_of(nodes::local_node& node, const std::string& version, const exchanged_file& f) -> std::string {
    std::string bytes;
    constexpr std::uint64_t chunk = 8u << 20;
    for (std::uint64_t at = 0; at < f.size || (f.size == 0 && at == 0); at += chunk) {
        nodes::node_request ask{.action = "content", .revision = version};
        ask.parts.push_back({f.digest, at, std::min(chunk, f.size - at), {}});
        auto read = node.call(ask);
        if (read.code != nodes::code::ok || read.parts.size() != 1)
            nodes::fail(nodes::code::storage_failure, "reading " + f.path + " failed: " + read.reason);
        bytes += nodes::unhex(read.parts[0].data);
        if (f.size == 0)
            break;
    }
    if (bytes.size() != f.size || content::hash_of(bytes).str() != f.digest)
        nodes::fail(nodes::code::storage_failure, "the project's bytes for " + f.path + " do not match its digest");
    return bytes;
}

// Remove the directories a deletion emptied, up to the synced root.
void prune(const std::filesystem::path& root, std::filesystem::path dir) {
    while (dir != root && dir.native().starts_with(root.native())) {
        std::error_code ec;
        if (!std::filesystem::is_empty(dir, ec) || ec || !std::filesystem::remove(dir, ec) || ec)
            return;
        dir = dir.parent_path();
    }
}

// Write the mainline to the directory, refusing paths the directory changed since the agreed base.
auto outbound(nodes::local_node& node, const std::string& directory) -> jobs::exchange_reply {
    const std::filesystem::path root{directory};
    auto record = settled(node, directory);
    auto head = checked(node.call({.action = "head"}), "reading the mainline");
    auto tree = checked(node.call({.action = "tree", .revision = head.version}), "listing the mainline");
    auto mainline = listed(tree);
    auto target = by_path(mainline);
    auto expected = record ? by_path(record->files) : std::map<std::string, exchanged_file, std::less<>>{};
    std::set<std::string, std::less<>> paths;
    for (const auto& [path, f] : target)
        paths.insert(path);
    for (const auto& [path, f] : expected)
        paths.insert(path);
    std::vector<std::string> changed;
    std::vector<std::string> writes, removals;
    for (const auto& path : paths) {
        auto disk = observe(root, path);
        auto was = expected.find(path);
        auto now = target.find(path);
        const auto agreed = was == expected.end() ? on_disk{} : state(was->second);
        const auto wanted = now == target.end() ? on_disk{} : state(now->second);
        if (disk != agreed && disk != wanted)
            changed.push_back(path);
        else if (disk != wanted)
            (wanted.present ? writes : removals).push_back(path);
    }
    if (!changed.empty())
        throw refused{nodes::code::directory_changed, "the directory changed while it was synced; sync again", std::move(changed)};
    for (const auto& path : writes) {
        const auto& f = target.at(path);
        auto file = root / path;
        durability::durable_directories(file.parent_path());
        // A directory link created after the check would carry the write outside the root.
        if (observe(root, path).digest == "symlink")
            throw refused{nodes::code::directory_changed, "a path goes through a link", {path}};
        auto disk = observe(root, path);
        if (disk.present && disk.digest == f.digest)
            durability::set_executable(file, f.executable);
        else
            durability::durable_write(file, bytes_of(node, tree.version, f), f.executable);
    }
    for (const auto& path : removals) {
        durability::durable_remove(root / path);
        prune(root, (root / path).parent_path());
    }
    if (!record || record->frontier != head.frontier || record->files != mainline)
        node.record_exchange(directory, exchange_record{head.frontier, mainline, {}, {}});
    return {.files = mainline.size(), .written = writes.size(), .removed = removals.size(), .revision = head.labels.get().revision_name};
}

auto mainline_files(nodes::local_node& node) -> std::vector<exchanged_file> {
    auto head = checked(node.call({.action = "head"}), "reading the mainline");
    return listed(checked(node.call({.action = "tree", .revision = head.version}), "listing the mainline"));
}

auto bind(nodes::local_node& node, const jobs::node_exchange& in) -> jobs::exchange_reply {
    if (auto bound = node.bound_directory())
        throw refused{nodes::code::already_exists, std::format("the project was imported from {}; sync it instead", *bound), {}};
    if (!node.project_id().empty() && !mainline_files(node).empty())
        throw refused{nodes::code::already_exists, "the project already has files", {}};
    auto out = inbound(node, in, in.directory);
    out.directory = in.directory;
    return out;
}

auto sync(nodes::local_node& node, const jobs::node_exchange& in) -> jobs::exchange_reply {
    auto bound = node.bound_directory();
    if (!bound)
        throw refused{nodes::code::not_found, "the project has no directory; import one first", {}};
    if (!std::filesystem::is_directory(*bound))
        throw refused{nodes::code::not_found, std::format("{} is no longer a directory", *bound), {}};
    auto in_reply = inbound(node, in, *bound);
    auto out = outbound(node, *bound);
    out.received = in_reply.received;
    out.directory = *bound;
    return out;
}
} // namespace detail

auto exchange(nodes::local_node& node, const jobs::node_exchange& in) -> jobs::exchange_reply {
    if (in.action == jobs::exchange_action::bind) {
        if (!std::filesystem::path{in.directory}.is_absolute())
            return {.code = "invalid_argument", .reason = "the directory must be an absolute path"};
        if (!std::filesystem::is_directory(in.directory))
            return {.code = "invalid_argument", .reason = in.directory + " is not a directory"};
    }
    try {
        return in.action == jobs::exchange_action::bind ? detail::bind(node, in) : detail::sync(node, in);
    } catch (const detail::refused& e) {
        return {.code = e.code, .reason = e.what(), .paths = e.paths};
    } catch (const nodes::error& e) {
        return {.code = e.code, .reason = e.what()};
    }
}
// Why the project's history must stay: the mainline holds files its directory has not received. Empty when it may go.
auto kept(nodes::local_node& node, bool discard) -> std::optional<jobs::remove_reply> {
    if (discard || node.project_id().empty())
        return std::nullopt;
    try {
        auto bound = node.bound_directory();
        auto record = bound ? detail::settled(node, *bound) : std::nullopt;
        auto agreed = detail::by_path(record ? record->files : std::vector<nodes::exchanged_file>{});
        auto mainline = detail::by_path(detail::mainline_files(node));
        std::vector<std::string> paths;
        for (const auto& [path, f] : mainline)
            if (auto was = agreed.find(path); was == agreed.end() || was->second != f)
                paths.push_back(path);
        for (const auto& [path, f] : agreed)
            if (!mainline.contains(path))
                paths.push_back(path);
        if (paths.empty())
            return std::nullopt;
        std::ranges::sort(paths);
        return jobs::remove_reply{.code = std::string{nodes::code::unsynced},
                                  .reason = bound ? std::format("{} has not received these changes; sync first or discard them", *bound)
                                                  : "the project has files no directory holds; discard them to delete it",
                                  .paths = std::move(paths),
                                  .directory = bound.value_or("")};
    } catch (const nodes::error& e) {
        return jobs::remove_reply{.code = e.code, .reason = e.what()};
    }
}
} // namespace directories
