export module tools:source;
import utility;
import constants;
import mnemonic;
import std;
import provider;
import knowledge;
import json;
import coroutine;
import meta;
import protocol;
import mcp;
import configuration;
import usage;
import world;
import codec;
import archive;
import registry;
import fleet;
import commands;
export import templates;
export import publication;
import native;
import difference;
import overview;

export import :common;

export namespace tools {
namespace lines {
auto base64(std::string_view bytes) -> std::string {
    static constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        std::uint32_t n = static_cast<unsigned char>(bytes[i]) << 16;
        if (i + 1 < bytes.size())
            n |= static_cast<unsigned char>(bytes[i + 1]) << 8;
        if (i + 2 < bytes.size())
            n |= static_cast<unsigned char>(bytes[i + 2]);
        out += alphabet[(n >> 18) & 63];
        out += alphabet[(n >> 12) & 63];
        out += i + 1 < bytes.size() ? alphabet[(n >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? alphabet[n & 63] : '=';
    }
    return out;
}
auto unbase64(std::string_view text) -> std::string {
    auto value = [](char c) -> int {
        if (c >= 'A' && c <= 'Z')
            return c - 'A';
        if (c >= 'a' && c <= 'z')
            return c - 'a' + 26;
        if (c >= '0' && c <= '9')
            return c - '0' + 52;
        if (c == '+')
            return 62;
        if (c == '/')
            return 63;
        return -1;
    };
    if (text.size() % 4)
        throw tool_error("invalid_argument", "data_base64 is not base64");
    std::string out;
    for (std::size_t i = 0; i < text.size(); i += 4) {
        int v[4];
        for (int k = 0; k < 4; ++k) {
            v[k] = text[i + k] == '=' && i + 4 == text.size() && k >= 2 ? 0 : value(text[i + k]);
            if (v[k] < 0)
                throw tool_error("invalid_argument", "data_base64 is not base64");
        }
        std::uint32_t n = (v[0] << 18) | (v[1] << 12) | (v[2] << 6) | v[3];
        out += static_cast<char>(n >> 16);
        if (text[i + 2] != '=')
            out += static_cast<char>((n >> 8) & 255);
        if (text[i + 3] != '=')
            out += static_cast<char>(n & 255);
    }
    return out;
}
auto hex(std::string_view bytes) -> std::string {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out(bytes.size() * 2, '0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        auto c = static_cast<unsigned char>(bytes[i]);
        out[2 * i] = digits[c >> 4];
        out[2 * i + 1] = digits[c & 0x0f];
    }
    return out;
}
auto unhex(std::string_view text) -> std::string {
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(text.size() / 2);
    for (std::size_t i = 0; i + 1 < text.size(); i += 2) {
        int hi = nibble(text[i]), lo = nibble(text[i + 1]);
        if (hi < 0 || lo < 0)
            throw tool_error(nodes::code::invalid_record, "data_hex is not hexadecimal");
        out += static_cast<char>((hi << 4) | lo);
    }
    return out;
}
// Bytes the engine keeps as text: valid UTF-8 without NUL.
auto textual(std::string_view bytes) -> bool {
    if (bytes.find('\0') != std::string_view::npos)
        return false;
    for (std::size_t i = 0; i < bytes.size();) {
        auto c = static_cast<unsigned char>(bytes[i]);
        std::size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!n || i + n > bytes.size())
            return false;
        for (std::size_t k = 1; k < n; ++k)
            if ((static_cast<unsigned char>(bytes[i + k]) >> 6) != 2)
                return false;
        i += n;
    }
    return true;
}
auto bytes_of(const nodes::file_view& f) -> std::string { return f.encoding == "hex" ? unhex(f.text) : f.text; }
// Caller-chosen operation IDs become the engine's 32-byte operation identities.
auto operation_of(std::string_view id, std::string_view session = {}) -> std::string {
    if (id.empty() || id.size() > 256)
        throw tool_error(nodes::code::invalid_record, "an operation_id of 1 through 256 characters is required");
    if (!session.empty())
        return content::hash_of("session-operation:" + json::write(std::tuple{session, id})).str();
    return content::hash_of("operation:" + std::string{id}).str();
}
// The length of the longest prefix of `text` within `most` bytes that ends between characters.
auto cut(std::string_view text, std::uint64_t most) -> std::size_t {
    if (text.size() <= most)
        return text.size();
    auto n = static_cast<std::size_t>(most);
    while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80)
        --n;
    return n;
}
auto scalars(std::string_view text) -> std::uint64_t {
    return static_cast<std::uint64_t>(std::ranges::count_if(text, [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
}

struct entry {
    std::string path, digest, kind;
    std::uint64_t size = 0;
    bool executable = false;
};
auto manifest(const nodes::node_reply& tree) -> std::vector<entry> {
    std::vector<entry> out;
    for (auto& f : tree.files)
        out.push_back({f.path, f.digest, f.kind, f.size, f.executable});
    std::ranges::sort(out, {}, &entry::path);
    return out;
}
} // namespace lines

auto node_call(services& s, const std::string& project, nodes::node_request request, const worlds::actor& actor, bool reading = false)
    -> coroutine::task<nodes::node_reply> {
    // The source refuses some requests before they reach the node; those carry a code too, and nothing was done.
    std::optional<tool_error> refused;
    nodes::node_reply reply;
    try {
        reply = co_await s.files.node(s.core, project, std::move(request), actor, reading);
    } catch (const transport::remote_error& e) {
        if (e.code.empty())
            throw;
        refused.emplace(e.code, e.what());
    }
    if (refused)
        throw *refused;
    if (reply.code != "ok")
        throw tool_error(reply.code, std::move(reply.reason), std::move(reply.coordination.get().conflict_source));
    co_return reply;
}

auto revision_name(const std::string& label, const std::string& version) -> const std::string& {
    if (label.empty() && !version.empty())
        throw tool_error(nodes::code::storage_failure, "source revision has no public name");
    // NOLINTNEXTLINE(bugprone-return-const-ref-from-parameter): accessor returns its argument; the caller owns it
    return label;
}

auto source_receipt(services& s, const std::string& project, const std::string& operation, const std::string& input, const worlds::actor& actor)
    -> coroutine::task<std::optional<nodes::node_reply>> {
    auto reply = co_await s.files.node(s.core, project, {.action = "receipt", .operation = operation, .operation_input = input}, actor, true);
    if (reply.code == nodes::code::outcome_unknown)
        co_return std::nullopt;
    if (reply.code != "ok")
        throw tool_error(reply.code, std::move(reply.reason), std::move(reply.coordination.get().conflict_source));
    co_return reply;
}
auto chosen_line(const std::optional<std::string>& selected) -> std::string {
    if (selected && *selected != "main")
        throw tool_error("invalid_argument", "select a project revision");
    return "main";
}

auto resolve_handle(services& s, const std::string& project, const std::optional<std::string>& handle, const std::optional<std::string>& parent,
                    const worlds::actor& actor) -> coroutine::task<std::string> {
    if (!handle && !parent)
        co_return std::string{};
    auto reply = co_await node_call(s, project, {.action = "session_resolve", .session = handle.value_or(""), .parent = parent.value_or("")}, actor);
    co_return std::move(reply.coordination.get().session);
}

struct source_positions {
    std::vector<std::uint64_t> lines{0};
    std::uint64_t size = 0;

    explicit source_positions(std::string_view text) {
        for (std::size_t byte = 0; byte < text.size();) {
            const auto c = static_cast<unsigned char>(text[byte]);
            ++size;
            if (c == '\n' || (c == '\r' && (byte + 1 == text.size() || text[byte + 1] != '\n')))
                lines.push_back(size);
            byte += c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        }
    }

    auto locate(const semantic::place& range) const -> semantic::coordinates {
        if (range.begin > range.end || range.end > size)
            throw tool_error("invalid_semantic_range", "semantic range exceeds its source snapshot");
        auto point = [&](std::uint64_t offset) {
            const auto line = std::upper_bound(lines.begin(), lines.end(), offset) - lines.begin();
            return std::pair{static_cast<std::uint64_t>(line), offset - lines.at(line - 1) + 1};
        };
        const auto [line, column] = point(range.begin);
        const auto [end_line, end_column] = point(range.end);
        return {line, column, end_line, end_column};
    }

    auto offset(std::uint64_t line, std::uint64_t column) const -> std::optional<std::uint64_t> {
        if (!line || line > lines.size() || !column)
            return std::nullopt;
        const auto start = lines[line - 1];
        const auto end = line < lines.size() ? lines[line] : size;
        if (column - 1 > end - start)
            return std::nullopt;
        return start + column - 1;
    }
};

using active_scope_lock = nodes::scope_lock;

auto summarize_locks(nodes::node_reply& result) -> std::optional<std::vector<active_scope_lock>> {
    auto out = std::move(result.coordination.get().locks);
    if (out.empty())
        return std::nullopt;
    for (auto& lock : out)
        lock.version = result.labels.get().revision_name;
    return out;
}

auto diagnostic_lock(const nodes::node_reply& state, const semantic::place& location) -> std::optional<nodes::scope_lock> {
    const auto& coordination = state.coordination.get();
    auto matched = coordination.locks.end();
    for (auto at = coordination.locks.begin(); at != coordination.locks.end(); ++at) {
        const auto& lock = *at;
        if (!lock.valid || lock.path != location.path)
            continue;
        auto overlaps = [&](const auto& range) {
            return location.begin == location.end ? range.begin <= location.begin && location.begin < range.end
                                                  : range.begin < location.end && location.begin < range.end;
        };
        if (!(lock.ranges ? std::ranges::any_of(*lock.ranges, overlaps) : overlaps(lock)))
            continue;
        if (matched != coordination.locks.end() && matched->session != lock.session)
            return std::nullopt;
        if (matched == coordination.locks.end() || lock.end - lock.begin < matched->end - matched->begin)
            matched = at;
    }
    if (matched == coordination.locks.end() || !coordination.lock_observed_at)
        return std::nullopt;
    auto result = *matched;
    result.version = state.labels.get().revision_name;
    result.observed_at = coordination.lock_observed_at;
    return result;
}

auto diagnostic_locks(services& s, const std::string& project, const std::string& worldline, const std::string& version, std::vector<std::string> files,
                      const worlds::actor& actor) -> coroutine::task<nodes::node_reply> {
    co_return co_await s.files.node(s.core, project, {.action = "scope_list", .worldline = worldline, .revision = version, .symbols = std::move(files)}, actor,
                                    true);
}

auto contract_candidates(services& s, const std::string& project, const std::string& revision, const std::vector<nodes::edit>& edits)
    -> coroutine::task<std::vector<nodes::contract_candidate>> {
    std::map<std::string, std::vector<semantic::place>, std::less<>> changed;
    for (const auto& edit : edits) {
        if (!edit.observed_revision.empty() && edit.observed_revision != revision)
            continue;
        if (edit.kind == nodes::edit_kind::edit) {
            const auto end = edit.offset + std::min(edit.count, std::numeric_limits<std::uint64_t>::max() - edit.offset);
            changed[edit.path].push_back({edit.path, edit.offset, end});
        } else if (edit.kind == nodes::edit_kind::write || edit.kind == nodes::edit_kind::remove)
            changed[edit.path].push_back({edit.path, 0, std::numeric_limits<std::uint64_t>::max()});
    }
    if (changed.empty())
        co_return std::vector<nodes::contract_candidate>{};
    co_return co_await s.files.with_semantic(s.core, [project, revision, changed = std::move(changed)](semantic::store& store) {
        std::map<std::pair<semantic::symbol_id, semantic::place>, std::set<semantic::place>> candidates;
        for (const auto& id : store.currents(project, "main")) {
            const auto description = store.describe(id);
            const auto& pin = semantic::snapshot_for(description.snapshots, project);
            if (pin.version != revision)
                continue;
            const auto view = store.load(id);
            for (const auto& [path, ranges] : changed) {
                const auto [first, last] = view->positions.equal_range(path);
                for (auto at = first; at != last; ++at) {
                    const auto& declaration = view->occurrence(at->second);
                    if (!declaration.location.source || declaration.location.project.value_or(project) != project ||
                        (!std::ranges::contains(declaration.roles, semantic::role{"declaration"}) &&
                         !std::ranges::contains(declaration.roles, semantic::role{"definition"})))
                        continue;
                    auto header = *declaration.location.source;
                    if (declaration.body && declaration.body->path == path)
                        header.end = std::min(header.end, declaration.body->begin);
                    if (header.begin >= header.end || !std::ranges::any_of(ranges, [&](const auto& edit) {
                            return edit.begin == edit.end ? header.begin <= edit.begin && edit.begin <= header.end
                                                          : edit.begin < header.end && header.begin < edit.end;
                        }))
                        continue;
                    const auto [from, to] = view->incoming.equal_range(declaration.symbol);
                    for (auto incoming = from; incoming != to; ++incoming) {
                        const auto& relation = view->relation(incoming->second);
                        if ((relation.kind != "calls" && relation.kind != "binds") || relation.resolution != "resolved" ||
                            (relation.to_context && *relation.to_context != declaration.ownership.context))
                            continue;
                        const auto [begin, end] = view->occurrences.equal_range(relation.from);
                        for (auto it = begin; it != end; ++it) {
                            const auto& caller = view->occurrence(it->second);
                            if (!caller.location.source || caller.location.project.value_or(project) != project ||
                                (relation.from_context && *relation.from_context != caller.ownership.context))
                                continue;
                            if (!std::ranges::contains(caller.roles, semantic::role{"definition"}) &&
                                !std::ranges::contains(caller.roles, semantic::role{"declaration"}))
                                continue;
                            auto location = *caller.location.source;
                            if (caller.body && caller.body->path == location.path)
                                location.end = std::max(location.end, caller.body->end);
                            if (location.begin < location.end)
                                candidates[{declaration.symbol, header}].insert(std::move(location));
                        }
                    }
                }
            }
        }
        std::vector<nodes::contract_candidate> out;
        for (auto& [key, callers] : candidates)
            out.push_back({key.first, key.second, {callers.begin(), callers.end()}});
        return out;
    });
}

// The frontier of a version of a worldline, or of its current state when no version is named.
auto selected(services& s, const std::string& project, const std::string& worldline, const std::string& version, const worlds::actor& actor)
    -> coroutine::task<nodes::node_reply> {
    co_return co_await node_call(s, project, {.action = "tree", .worldline = worldline, .revision = version}, actor, true);
}

using change_kind = json::literal<"edit", "replace", "write", "create", "remove", "move", "mode">;
struct change {
    json::described<"edit, replace, write, create, remove, move or mode", change_kind> kind;
    json::described<"Path relative to the project root", std::string> path;
    json::described_non_null<"edit: first Unicode scalar to replace, in the observed version; replace: first scalar of the search window", std::uint64_t>
        offset{};
    json::described_non_null<"edit: number of Unicode scalars to replace (0 inserts); replace: length of the search window", std::uint64_t> count{};
    json::described_non_null<"replace: text that occurs exactly once in the window", std::string> old_text{};
    json::described_non_null<"replace: its replacement", std::string> new_text{};
    json::described_non_null<"replace: path#name, #name or path:line for the scope in the observed version", std::string> scope{};
    json::described_non_null<"edit/write/create: new text", std::string> text{};
    json::described_non_null<"write/create: new bytes, base64", std::string> data_base64{};
    json::described_non_null<"create/mode: executable flag", bool> executable{};
    json::described_non_null<"move: new path", std::string> destination{};
};

auto replacement_scope(const change& change) -> std::string {
    const auto& scope = *change.scope.value();
    return scope.starts_with('#') ? change.path.value() + scope : scope;
}

void validate_change(const change& c) {
    const auto kind = c.kind.value().view();
    const bool contents = kind == "write" || kind == "create";
    if (contents && c.text.value().has_value() == c.data_base64.value().has_value())
        throw tool_error("invalid_argument", std::string{kind} + " requires exactly one of text or data_base64");
    const auto allowed = [kind](bool present, bool valid, std::string_view field) {
        if (present && !valid)
            throw tool_error("invalid_argument", std::format("{} does not accept {}", kind, field));
    };
    allowed(c.offset.value().has_value(), kind == "edit" || kind == "replace", "offset");
    allowed(c.count.value().has_value(), kind == "edit" || kind == "replace", "count");
    allowed(c.old_text.value().has_value(), kind == "replace", "old_text");
    allowed(c.new_text.value().has_value(), kind == "replace", "new_text");
    allowed(c.scope.value().has_value(), kind == "replace", "scope");
    allowed(c.text.value().has_value(), contents || kind == "edit", "text");
    allowed(c.data_base64.value().has_value(), contents, "data_base64");
    allowed(c.executable.value().has_value(), kind == "create" || kind == "mode", "executable");
    allowed(c.destination.value().has_value(), kind == "move", "destination");
}

// The byte where a text's scalar at `scalar` begins, or its size past the end.
auto byte_of(std::string_view text, std::uint64_t scalar) -> std::size_t {
    std::size_t at = 0;
    for (; at < text.size(); ++at)
        if ((static_cast<unsigned char>(text[at]) & 0xC0) != 0x80 && scalar-- == 0)
            return at;
    return text.size();
}

struct replacement_match {
    std::size_t begin, end;
    std::string_view from_indent{}, to_indent{};
};

auto leading_indent(std::string_view line) -> std::string_view { return line.substr(0, line.find_first_not_of(" \t")); }

auto shift_indentation(std::string_view text, std::string_view from, std::string_view to) -> std::optional<std::string> {
    std::string out;
    while (!text.empty()) {
        const auto newline = text.find('\n');
        const auto line = text.substr(0, newline);
        if (line.empty() || line == "\r")
            out += line;
        else {
            if (!line.starts_with(from))
                return std::nullopt;
            out += to;
            out += line.substr(from.size());
        }
        if (newline == std::string_view::npos)
            break;
        out += '\n';
        text.remove_prefix(newline + 1);
    }
    return out;
}

auto find_replacements(std::string_view text, std::size_t begin, std::size_t end, std::string_view old_text) -> std::vector<replacement_match> {
    if (old_text.empty())
        return {};
    const auto window = text.substr(begin, end - begin);
    std::vector<replacement_match> found;
    constexpr std::size_t shown_matches = 8;
    for (auto at = window.find(old_text); at != std::string_view::npos && found.size() < shown_matches; at = window.find(old_text, at + 1))
        found.push_back({begin + at, begin + at + old_text.size()});
    if (!found.empty())
        return found;
    const auto first_line = old_text.substr(0, old_text.find('\n'));
    const auto original = leading_indent(first_line);
    if (first_line.size() == original.size())
        return found;
    auto at = begin;
    if (at != 0 && text[at - 1] != '\n') {
        const auto newline = text.find('\n', at);
        at = newline == std::string_view::npos ? end : newline + 1;
    }
    while (at < end && found.size() < shown_matches) {
        const auto remaining = text.substr(at, end - at);
        const auto newline = remaining.find('\n');
        const auto actual = leading_indent(remaining.substr(0, newline));
        if (remaining.substr(actual.size()).starts_with(first_line.substr(original.size()))) {
            if (auto expected = shift_indentation(old_text, original, actual); expected && remaining.starts_with(*expected))
                found.push_back({at, at + expected->size(), original, actual});
        }
        if (newline == std::string_view::npos)
            break;
        at += newline + 1;
    }
    return found;
}

auto replacement_position(std::string_view source, const std::string& path, replacement_match match, const std::string& version,
                          const std::optional<std::string>& scope) -> nodes::source_excerpt {
    const auto first = static_cast<std::uint64_t>(std::ranges::count(source.substr(0, match.begin), '\n')) + 1;
    const auto last_byte = match.end == match.begin ? match.end : match.end - 1;
    const auto last = static_cast<std::uint64_t>(std::ranges::count(source.substr(0, last_byte), '\n')) + 1;
    return {.range = {path, lines::scalars(source.substr(0, match.begin)), lines::scalars(source.substr(0, match.end))},
            .start_line = first,
            .end_line = last,
            .scope = scope,
            .version = version.empty() ? std::nullopt : std::optional{version}};
}

// Engine edits for one batch. A whole new content is checked against the file limit here; the node checks the state it publishes.
// `located` holds the observed range of each scope a replace names.
auto edits_of(const std::vector<change>& changes, const nodes::node_reply& observed, const config::effective_limits& limits,
              const std::map<std::string, semantic::place, std::less<>>& located = {}) -> std::vector<nodes::edit> {
    std::map<std::string_view, std::reference_wrapper<const nodes::file_view>, std::less<>> files;
    for (auto& f : observed.files)
        files.emplace(f.path, std::cref(f));
    std::vector<nodes::edit> out;
    for (auto& c : changes) {
        validate_change(c);
        auto& kind = c.kind.value();
        auto& path = c.path.value();
        auto found = files.find(path);
        auto content = [&] {
            auto bytes = c.data_base64.value() ? lines::unbase64(*c.data_base64.value()) : *c.text.value();
            if (bytes.size() > limits.max_file_bytes)
                throw tool_error(nodes::code::resource_limit, std::format("{} exceeds the {} byte file limit", path, limits.max_file_bytes));
            return bytes;
        };
        if (kind == change_kind::make<"edit">()) {
            if (!c.offset.value() || !c.text.value())
                throw tool_error("invalid_argument", "an edit names offset and text");
            out.push_back(
                {.kind = nodes::edit_kind::edit, .path = path, .text = *c.text.value(), .offset = *c.offset.value(), .count = c.count.value().value_or(0)});
        } else if (kind == change_kind::make<"replace">()) {
            if (!c.old_text.value() || c.old_text.value()->empty() || !c.new_text.value())
                throw tool_error("invalid_argument", "a replace names a non-empty old_text and new_text");
            if (c.scope.value() && (c.offset.value() || c.count.value()))
                throw tool_error("invalid_argument", "choose scope or offset and count for the replacement window");
            if (found == files.end())
                throw tool_error("not_found", path + " is absent from the observed revision");
            if (found->second.get().kind != "text")
                throw tool_error("invalid_argument", path + " is binary in the observed revision");
            const std::string_view text = found->second.get().text;
            std::uint64_t first = c.offset.value().value_or(0), last = std::numeric_limits<std::uint64_t>::max();
            if (c.count.value())
                last = first + std::min(*c.count.value(), last - first);
            if (c.scope.value()) {
                auto range = located.find(replacement_scope(c));
                if (range == located.end())
                    throw tool_error(nodes::code::invalid_record, "the replacement scope is resolved before the edit applies");
                if (range->second.path != path)
                    throw tool_error(nodes::code::invalid_record, "scope " + *c.scope.value() + " is in " + range->second.path + ", not " + path);
                first = range->second.begin;
                last = range->second.end;
            }
            const auto begin = byte_of(text, first), end = std::max(begin, byte_of(text, last));
            const auto matches = find_replacements(text, begin, end, *c.old_text.value());
            if (matches.empty())
                throw tool_error("text_not_found", "old_text does not occur in the window of " + path);
            if (matches.size() > 1) {
                const auto& version = observed.labels.get().revision_name;
                nodes::source_feedback candidates{.version = version};
                for (const auto& match : matches)
                    candidates.ranges.push_back(replacement_position(text, path, match, version, c.scope.value()));
                throw tool_error("ambiguous_edit", "old_text occurs more than once in the window of " + path + ". Select a scope or offset.",
                                 std::move(candidates));
            }
            const auto match = matches.front();
            auto replacement =
                match.from_indent != match.to_indent ? shift_indentation(*c.new_text.value(), match.from_indent, match.to_indent) : c.new_text.value();
            if (!replacement)
                throw tool_error("invalid_argument", "new_text must preserve the indentation used for the replacement");
            out.push_back({.kind = nodes::edit_kind::edit,
                           .path = path,
                           .text = std::move(*replacement),
                           .offset = lines::scalars(text.substr(0, match.begin)),
                           .count = lines::scalars(text.substr(match.begin, match.end - match.begin))});
        } else if (kind == change_kind::make<"write">() || kind == change_kind::make<"create">()) {
            auto bytes = content();
            const bool text =
                kind == change_kind::make<"write">() && bytes.empty() && found != files.end() ? found->second.get().kind == "text" : lines::textual(bytes);
            if (kind == change_kind::make<"create">())
                out.push_back({.kind = text ? nodes::edit_kind::create : nodes::edit_kind::binary_create,
                               .path = path,
                               .text = text ? bytes : lines::hex(bytes),
                               .executable = c.executable.value().value_or(false)});
            else {
                if (found == files.end())
                    throw tool_error(nodes::code::invalid_record, path + " does not exist; create it");
                if (text != (found->second.get().kind == "text"))
                    throw tool_error(nodes::code::invalid_record, "a write keeps a file text or binary; remove and create it to change that");
                out.push_back({.kind = text ? nodes::edit_kind::write : nodes::edit_kind::binary, .path = path, .text = text ? bytes : lines::hex(bytes)});
            }
        } else if (kind == change_kind::make<"remove">())
            out.push_back({.kind = nodes::edit_kind::remove, .path = path});
        else if (kind == change_kind::make<"move">()) {
            if (!c.destination.value())
                throw tool_error(nodes::code::invalid_record, "a move names its destination");
            out.push_back({.kind = nodes::edit_kind::move, .path = path, .target = *c.destination.value()});
        } else if (kind == change_kind::make<"mode">()) {
            if (!c.executable.value())
                throw tool_error(nodes::code::invalid_record, "a mode change names executable");
            out.push_back({.kind = nodes::edit_kind::mode, .path = path, .executable = *c.executable.value()});
        }
    }
    return out;
}

// A retried file tool answers from its receipt: recomputing the change on the current revision would be another input.
// What a file tool records with its batch: the digest of the tool input it was asked for, and its count of replacements.
struct record {
    std::string input;
    std::uint64_t replacements = 0;
    std::optional<std::string> observed{};
};
auto recorded(services& s, const std::string& project, const worlds::actor& actor, const std::optional<std::string>& operation_id, const std::string& input)
    -> coroutine::task<std::optional<std::pair<nodes::node_reply, record>>> {
    if (!operation_id)
        co_return std::nullopt;
    auto r = co_await s.files.node(
        s.core, project, {.action = "receipt", .operation = lines::operation_of(*operation_id), .caller_operation = std::string{*operation_id}}, actor, true);
    if (r.code == nodes::code::outcome_unknown)
        co_return std::nullopt;
    if (r.code != "ok")
        throw tool_error(r.code, r.reason);
    auto kept = json::read<record>(r.result);
    if (!kept || kept->input != input)
        throw tool_error(nodes::code::identity_conflict, "operation ID reused with different input");
    co_return std::pair{std::move(r), *kept};
}
// An operation ID's answer is its receipt. A retry that overlapped its original can meet the original's own change while it derives
// its batch, and fail on it; it then answers from the receipt the original left.
template <class T, class Fresh, class Replay>
auto once(services& s, const std::string& project, const worlds::actor& actor, std::optional<std::string> operation_id, std::string input, Fresh fresh,
          Replay replay) -> coroutine::task<T> {
    if (auto done = co_await recorded(s, project, actor, operation_id, input))
        co_return replay(*done);
    std::exception_ptr failed;
    try {
        co_return co_await fresh();
    } catch (const tool_error&) {
        failed = util::capture_current_exception();
    }
    // When even the receipt cannot be read, the caller hears the first answer, which may be outcome_unknown.
    std::optional<std::pair<nodes::node_reply, record>> done;
    try {
        done = co_await recorded(s, project, actor, operation_id, input);
        // NOLINTNEXTLINE(bugprone-empty-catch): without a receipt the caller hears the first answer
    } catch (const std::exception&) {
    }
    if (done)
        co_return replay(*done);
    std::rethrow_exception(failed);
}

struct source_operations {
    struct input {
        json::described<"Project", std::optional<std::string>> project{};
        json::described<"inspect, read, compare, apply, receipt, history, contribution, reverse, redo, export or restore", std::string> action;
        json::described<"The view handle returned by an earlier call", std::optional<std::string>> session{};
        json::described<"A sub-agent's first call: its parent's handle", std::optional<std::string>> parent{};
        json::described<"Selected revision", std::optional<std::string>> version{};
        json::described<"Observed revision for apply, reverse, redo or compare", std::optional<std::string>> observed{};
        json::described<"read: first Unicode scalar to return in a text file", std::optional<std::uint64_t>> offset{};
        json::described<"read: Unicode scalars to return; bounded by the project read_max_bytes", std::optional<std::uint64_t>> count{};
        json::described<"read: omit content when this digest is unchanged", std::optional<std::string>> known_digest{};
        json::described<"read: file path", std::optional<std::string>> path{};
        json::skip<std::optional<std::uint64_t>> start_line{}, end_line{};
        json::skip<bool> open_session{};
        json::described<"apply/reverse/redo/restore: caller-chosen ID of this operation", std::optional<std::string>> operation_id{};
        json::described<"apply/reverse/redo: what this change is for", std::optional<std::string>> intent{};
        json::described<"apply: one atomic batch", std::optional<std::vector<change>>> changes{};
        json::described<"export: replace a package of that name", std::optional<bool>> force{};
        json::described<"export/restore: package name, shared by the workspace's projects", std::optional<std::string>> package{};
        json::described<"reverse/redo/contribution: the history entry to undo, restore or describe", std::optional<std::string>> target{};
        json::described<"Reverse dependent contributions with the selected contribution", std::optional<bool>> include_dependents{};
        json::described<"History scope by path prefix, handle or inclusive first and last contribution numbers", std::optional<nodes::history_filter>> filter{};
    };
    struct history_entry {
        std::string id, operation_id, intent, tool;
        std::vector<std::string> parents;
        std::optional<std::string> handle{};
    };
    // One side of a changed file. Text is included up to the project's read limit; binary content never is.
    struct file_side {
        std::string path, digest, kind;
        std::uint64_t size = 0;
        bool executable = false;
        std::optional<std::string> text{};
        bool text_truncated = false;
    };
    struct file_change {
        std::string type;
        std::optional<file_side> before{}, after{};
    };
    struct output {
        std::optional<std::string> version{}, base_version{}, path{}, digest{}, kind{}, data_base64{}, receipt{}, operation_id{}, text{};
        // The view handle for later calls.
        std::optional<std::string> handle{}, parent{};
        std::optional<std::string> project{}, observed{};
        // Apply reach uses the observed revision. syntax_body_only leaves caller impact open.
        std::optional<std::string> reach{};
        std::optional<std::uint64_t> size{}, offset{}, count{}, total_scalars{}, next_offset{};
        std::optional<std::uint64_t> start_line{}, end_line{}, total_lines{};
        std::optional<std::string> directory{};
        std::optional<bool> executable{}, replayed{}, truncated{}, unchanged{}, clamped{};
        std::optional<bool> no_changes{};
        std::optional<std::vector<lines::entry>> files{};
        std::optional<std::vector<std::string>> conflicts{};
        std::optional<std::vector<history_entry>> entries{};
        std::optional<std::vector<nodes::scope_lock>> locks{};
        std::optional<std::vector<active_scope_lock>> active_locks{};
        std::optional<std::vector<file_change>> changes{};
        // restore: the project configuration the package held, as JSON, for the caller to apply where it wants it.
        std::optional<std::string> configuration{};
        std::optional<std::string> diff{};
        std::optional<nodes::history_summary> history_overview{};
        std::optional<nodes::history_filter> filter{};
    };

    struct line_window {
        std::uint64_t first;
        std::optional<std::uint64_t> last{};
    };

    static auto next_line(std::string_view bytes, std::size_t begin) -> std::optional<std::size_t> {
        const auto newline = bytes.find_first_of("\r\n", begin);
        if (newline == std::string_view::npos)
            return std::nullopt;
        return newline + 1 + (bytes[newline] == '\r' && newline + 1 < bytes.size() && bytes[newline + 1] == '\n');
    }

    static auto select_lines(output& out, std::string_view bytes, line_window window, std::uint64_t max_bytes, std::uint32_t max_lines) -> std::string_view {
        if (window.first == 0)
            throw tool_error("invalid_argument", "start_line must be at least 1");
        if (window.last && *window.last < window.first)
            throw tool_error("invalid_argument", std::format("end_line {} precedes start_line {}", *window.last, window.first));
        std::size_t begin = 0;
        for (std::uint64_t line = 1; line < window.first; ++line) {
            const auto next = next_line(bytes, begin);
            if (!next)
                throw tool_error("invalid_argument", std::format("start_line {} exceeds the file's {} lines", window.first, line));
            begin = *next;
        }
        const auto requested_lines = window.last ? *window.last - window.first + 1 : std::numeric_limits<std::uint64_t>::max();
        const auto allowed_lines = std::min<std::uint64_t>(requested_lines, max_lines);
        auto line_end = begin;
        for (std::uint64_t line = 0; line < allowed_lines; ++line) {
            const auto next = next_line(bytes, line_end);
            if (!next) {
                line_end = bytes.size();
                break;
            }
            line_end = *next;
        }
        auto end = begin + std::min<std::uint64_t>(max_bytes, line_end - begin);
        if (end < line_end) {
            while (end > begin && (static_cast<unsigned char>(bytes[end]) & 0xC0) == 0x80)
                --end;
            if (end > begin && bytes[end - 1] == '\r' && bytes[end] == '\n')
                --end;
        }
        const auto selected = bytes.substr(begin, end - begin);
        auto last = window.first;
        for (auto next = next_line(selected, 0); next; next = next_line(selected, *next))
            ++last;
        auto total = last;
        for (auto next = next_line(bytes, end); next; next = next_line(bytes, *next))
            ++total;
        if ((selected.ends_with('\n') || selected.ends_with('\r')) && (end < bytes.size() || last - window.first >= allowed_lines))
            --last;
        out.start_line = window.first;
        out.end_line = last;
        out.total_lines = total;
        if (window.last && *window.last > total)
            out.clamped = true;
        out.offset = lines::scalars(bytes.substr(0, begin));
        out.count = lines::scalars(selected);
        out.next_offset = *out.offset + *out.count;
        out.total_scalars = *out.next_offset + lines::scalars(bytes.substr(end));
        out.truncated = end < line_end || (allowed_lines < requested_lines && line_end < bytes.size());
        return selected;
    }

    static auto observed_edits(services& s, const std::string& project, const std::string& session, const std::vector<change>& changes,
                               const config::effective_limits& limits, const worlds::actor& actor) -> coroutine::task<std::vector<nodes::edit>> {
        std::set<std::string, std::less<>> paths;
        for (const auto& change : changes)
            paths.insert(change.path.value());
        auto stored = co_await node_call(
            s, project, {.action = "session_observations", .session = session, .symbols = std::vector<std::string>{paths.begin(), paths.end()}}, actor);
        std::map<std::pair<std::string, std::string>, nodes::node_reply> snapshots;
        std::vector<nodes::edit> result;
        for (const auto& original : changes) {
            const auto& path = original.path.value();
            const auto kind = original.kind.value().view();
            if (kind == "create") {
                result.push_back(edits_of({original}, {}, limits).front());
                continue;
            }
            const auto current = std::ranges::find(stored.files, path, &nodes::file_view::path);
            if (current == stored.files.end())
                throw tool_error("observation_required", path + " is absent from the current revision; read its current location before editing");
            std::map<std::tuple<std::string, std::uint64_t, std::uint64_t>, nodes::edit> candidates;
            for (const auto& observation : stored.coordination.get().observations) {
                if (observation.file != current->id || (!observation.whole && kind != "replace" && kind != "edit"))
                    continue;
                const auto& observed_path = observation.range.path;
                auto [snapshot, inserted] = snapshots.try_emplace({observed_path, observation.version});
                if (inserted)
                    snapshot->second =
                        co_await node_call(s, project, {.action = "read", .revision = observation.version, .target = observed_path}, actor, true);
                change selected = original;
                selected.path = observed_path;
                std::uint64_t first = observation.range.begin, last = observation.range.end;
                if (kind == "replace") {
                    if (selected.scope.value()) {
                        auto scope = replacement_scope(original);
                        if (observed_path != path && scope.starts_with(path) && scope.size() > path.size() &&
                            (scope[path.size()] == '#' || scope[path.size()] == ':'))
                            scope.replace(0, path.size(), observed_path);
                        if (selected.offset.value() || selected.count.value())
                            throw tool_error(nodes::code::invalid_record, "choose a scope or an offset window");
                        auto scopes =
                            co_await node_call(s, project, {.action = "scope_locate", .revision = observation.version, .scope_refs = {scope}}, actor, true);
                        const auto& location = scopes.located.at(scope);
                        if (location.path != observed_path)
                            continue;
                        first = std::max<std::uint64_t>(first, location.begin);
                        last = std::min<std::uint64_t>(last, location.end);
                        selected.scope = std::nullopt;
                    } else {
                        auto start = selected.offset.value().value_or(0);
                        first = std::max<std::uint64_t>(first, start);
                        if (auto count = selected.count.value())
                            last = std::min<std::uint64_t>(last, start + std::min(*count, std::numeric_limits<std::uint64_t>::max() - start));
                    }
                    if (last < first)
                        continue;
                    selected.offset = first;
                    selected.count = last - first;
                    const auto file = std::ranges::find(snapshot->second.files, observed_path, &nodes::file_view::path);
                    if (file == snapshot->second.files.end() || file->kind != "text" || !selected.old_text.value())
                        continue;
                    const auto bytes = std::string_view{file->text};
                    if (find_replacements(bytes, byte_of(bytes, first), byte_of(bytes, last), *selected.old_text.value()).empty())
                        continue;
                }
                auto edit = edits_of({selected}, snapshot->second, limits).front();
                if (edit.kind == nodes::edit_kind::edit && (edit.offset < first || edit.offset > last || edit.count > last - edit.offset))
                    continue;
                edit.path = path;
                edit.observed_path = observed_path;
                edit.observed_revision = observation.version;
                edit.document = observation.file;
                candidates.try_emplace({observation.version, edit.offset, edit.count}, std::move(edit));
            }
            if (candidates.empty())
                throw tool_error("observation_required", "read the target range of " + path);
            if (candidates.size() > 1) {
                nodes::source_feedback locations;
                for (const auto& [position, edit] : candidates) {
                    const auto& snapshot = snapshots.at({edit.observed_path, edit.observed_revision});
                    const auto file = std::ranges::find(snapshot.files, edit.observed_path, &nodes::file_view::path);
                    if (file == snapshot.files.end() || file->kind != "text")
                        continue;
                    const auto bytes = std::string_view{file->text};
                    locations.ranges.push_back(replacement_position(bytes, edit.observed_path,
                                                                    {byte_of(bytes, edit.offset), byte_of(bytes, edit.offset + edit.count)},
                                                                    snapshot.labels.get().revision_name, original.scope.value()));
                }
                throw tool_error("ambiguous_edit", "select a scope or offset for " + path, std::move(locations));
            }
            result.push_back(std::move(candidates.begin()->second));
        }
        co_return result;
    }

    static auto remember_read(services& s, const std::string& project, const std::optional<std::string>& session, const std::optional<std::string>& parent,
                              bool open_session, output& out, const worlds::actor& actor) -> coroutine::task<> {
        const bool browse = !session && !parent && !open_session;
        if (browse && !out.path)
            co_return;
        nodes::node_request observation{.action = browse ? "scope_observe" : "session_observe",
                                        .revision = out.version.value(),
                                        .session = session.value_or(""),
                                        .parent = parent.value_or("")};
        if (out.path && out.kind) {
            const auto begin = out.offset.value_or(0), end = begin + out.count.value_or(0);
            const bool whole = !out.offset || (begin == 0 && out.count && out.count == out.total_scalars);
            observation.observations.push_back({.range = {*out.path, begin, end}, .whole = whole});
        }
        auto observed = co_await node_call(s, project, std::move(observation), actor, browse);
        if (!browse)
            out.handle = std::move(observed.coordination.get().session);
        out.parent = std::move(observed.coordination.get().parent);
        out.active_locks = summarize_locks(observed);
    }

    // Source text is valid UTF-8. Scan disjoint portions once, and only
    // copy/encode the selected byte window after applying the output limit.
    static auto render_read(const nodes::file_view& file, std::optional<std::uint64_t> offset_input, std::optional<std::uint64_t> count_input,
                            std::uint64_t max_bytes, std::optional<line_window> window = {}, bool unchanged = false,
                            std::uint32_t max_lines = std::numeric_limits<std::uint32_t>::max()) -> output {
        std::string decoded;
        if (file.encoding == "hex")
            decoded = lines::unhex(file.text);
        const std::string_view bytes = file.encoding == "hex" ? decoded : std::string_view{file.text};
        output out{.path = file.path, .digest = file.digest, .kind = file.kind, .size = bytes.size(), .executable = file.executable};
        auto selected = bytes;
        if (window) {
            if (file.kind != "text")
                throw tool_error(nodes::code::invalid_record, "source line ranges require a text file");
            selected = select_lines(out, bytes, *window, max_bytes, max_lines);
        } else if (offset_input || count_input) {
            if (file.kind != "text")
                throw tool_error(nodes::code::invalid_record, "source scalar ranges require a text file");
            const auto offset = offset_input.value_or(0);
            const auto wanted = count_input.value_or(std::numeric_limits<std::uint64_t>::max());
            std::uint64_t total = 0, returned = 0;
            std::size_t at = 0, start = bytes.size(), end = bytes.size();
            // Count leading bytes in blocks so the prefix scan can be
            // vectorized. A block has at most this many scalars, so it
            // cannot overshoot the requested offset. Finish a character
            // crossing the block boundary before starting the next one.
            constexpr std::size_t block = 256;
            while (offset - total >= block && bytes.size() - at >= block) {
                total += lines::scalars(bytes.substr(at, block));
                at += block;
                while (at < bytes.size() && (static_cast<unsigned char>(bytes[at]) & 0xc0) == 0x80)
                    ++at;
            }
            while (at < bytes.size()) {
                if (total == offset)
                    start = end = at;
                auto next = at + 1;
                while (next < bytes.size() && (static_cast<unsigned char>(bytes[next]) & 0xc0) == 0x80)
                    ++next;
                if (total >= offset) {
                    if (returned == wanted || next - start > max_bytes)
                        break;
                    end = next;
                    ++returned;
                }
                at = next;
                ++total;
            }
            // Only the unvisited suffix is counted; neither endpoint is
            // searched from the beginning again. No offset+count overflow.
            total += lines::scalars(bytes.substr(at));
            if (offset > total)
                throw tool_error(nodes::code::invalid_record, "read offset is beyond the text");
            const auto requested = std::min(wanted, total - offset);
            selected = bytes.substr(start, end - start);
            out.offset = offset;
            out.count = returned;
            out.total_scalars = total;
            out.next_offset = offset + returned;
            out.truncated = returned < requested;
        }
        if (unchanged && !out.truncated.value_or(false))
            out.unchanged = true;
        else if (file.kind == "text")
            out.text = std::string{selected};
        else
            out.data_base64 = lines::base64(selected);
        return out;
    }

    static auto read_directory(services& s, const std::string& project, const std::string& version, std::string path, const worlds::actor& actor)
        -> coroutine::task<output> {
        if (path.ends_with('/'))
            path.pop_back();
        if (path == ".")
            path.clear();
        const auto prefix = path.empty() ? std::string{} : path + '/';
        auto tree = co_await selected(s, project, "main", version, actor);
        std::map<std::string, lines::entry, std::less<>> entries;
        for (const auto& file : tree.files) {
            if (!file.path.starts_with(prefix))
                continue;
            if (const auto slash = file.path.find('/', prefix.size()); slash != std::string::npos) {
                auto directory = file.path.substr(0, slash);
                entries.try_emplace(directory, lines::entry{.path = directory, .digest = {}, .kind = "directory"});
            } else
                entries.try_emplace(file.path, lines::entry{file.path, file.digest, file.kind, file.size, file.executable});
        }
        if (entries.empty() && !path.empty())
            throw tool_error(nodes::code::missing_objects, path + " is not in this version");
        const auto limit = config::resolve(*s.snapshot(), project).limits.list_max_entries;
        output out{.version = revision_name(tree.labels.get().revision_name, tree.version), .directory = std::move(path), .truncated = entries.size() > limit};
        out.files.emplace();
        for (auto& [_, entry] : entries | std::views::take(limit))
            out.files->push_back(std::move(entry));
        co_return out;
    }

    static auto delta(services& s, const std::string& project, const std::string& before, const std::string& after, const worlds::actor& actor,
                      bool include_patch = true) -> coroutine::task<output> {
        const auto budget = include_patch ? config::resolve(*s.snapshot(), project).limits.read_max_bytes : 0;
        auto base = co_await node_call(s, project, {.action = "head", .revision = before}, actor, true);
        auto diff = co_await node_call(s, project, {.action = "compare", .revision = after, .expected = base.frontier, .max_bytes = budget}, actor, true);
        output out{.version = revision_name(diff.labels.get().revision_name, diff.version),
                   .base_version = revision_name(diff.labels.get().base_revision_name, diff.base_version)};
        out.changes.emplace();
        out.files.emplace();
        out.conflicts = diff.conflicts;
        auto side = [](const auto& file) {
            return file_side{.path = file.path, .digest = file.digest, .kind = file.kind, .size = file.size, .executable = file.executable};
        };
        std::string patch;
        for (const auto& change : diff.changes) {
            out.changes->push_back({change.type, change.before ? std::optional{side(*change.before)} : std::nullopt,
                                    change.after ? std::optional{side(*change.after)} : std::nullopt});
            if (change.after) {
                const auto& f = *change.after;
                out.files->push_back({f.path, f.digest, f.kind, f.size, f.executable});
            }
            if (!include_patch || (change.before && change.before->kind != "text") || (change.after && change.after->kind != "text"))
                continue;
            const auto bytes = [](const std::optional<nodes::file_view>& f) -> std::string_view { return f ? std::string_view{f->text} : ""; };
            const auto path = [](const std::optional<nodes::file_view>& f) -> std::string_view { return f ? std::string_view{f->path} : ""; };
            if ((change.before && bytes(change.before).size() < change.before->size) || (change.after && bytes(change.after).size() < change.after->size)) {
                out.truncated = true;
                continue;
            }
            auto part = difference::unified(bytes(change.before), bytes(change.after), path(change.before), path(change.after));
            if (patch.size() + part.size() <= budget)
                patch += part;
            else
                out.truncated = true;
        }
        if (!patch.empty())
            out.diff = std::move(patch);
        co_return out;
    }

    static auto render_receipt(services& s, const std::string& project, const nodes::node_reply& receipt, const worlds::actor& actor)
        -> coroutine::task<output> {
        const auto& coordination = receipt.coordination.get();
        const auto& labels = receipt.labels.get();
        output out;
        if (labels.contribution.empty()) {

            out.version = revision_name(labels.revision_name, receipt.version);
            if (!coordination.locks.empty()) {
                out.locks = coordination.locks;
                for (auto& lock : *out.locks)
                    lock.version = *out.version;
            }
        } else {
            out = co_await delta(s, project, receipt.base_version, receipt.version, actor, false);
            out.conflicts = receipt.conflicts;
        }
        out.receipt = !labels.contribution.empty() ? labels.contribution : receipt.operation;
        out.operation_id = receipt.operation;
        out.replayed = receipt.replayed;
        out.no_changes = receipt.no_changes;
        if (!coordination.session.empty())
            out.handle = coordination.session;
        out.parent = coordination.parent;
        if (!receipt.reach.empty())
            out.reach = receipt.reach;
        co_return out;
    }

    enum class session_mode { agent, sessionless };

    static void validate_observed(std::string_view observed) {
        if (content::is_hash(observed))
            return;
        const auto separator = observed.find('@');
        const auto revision = separator == std::string_view::npos ? observed : observed.substr(separator + 1);
        const bool numbered = std::ranges::all_of(revision, [](char c) { return c >= '0' && c <= '9'; });
        if (!config::valid_name(revision) || (separator == std::string_view::npos && numbered) ||
            (separator != 0 && separator != std::string_view::npos && !config::valid_name(observed.substr(0, separator))))
            throw tool_error("invalid_argument", "Pass the observed revision as @N, such as @14, from the target source read.");
    }

    static auto load_edit_sources(services& s, const std::string& project, nodes::node_reply& observed, const std::vector<change>& changes,
                                  const worlds::actor& actor) -> coroutine::task<std::map<std::string, semantic::place, std::less<>>> {
        std::set<std::string, std::less<>> loaded, scopes;
        for (const auto& change : changes) {
            const auto& kind = change.kind.value();
            if ((kind == "edit" || kind == "replace" || kind == "write") && loaded.insert(change.path.value()).second) {
                auto file = co_await node_call(s, project, {.action = "read", .revision = observed.version, .target = change.path.value()}, actor, true);
                observed.files.insert(observed.files.end(), std::make_move_iterator(file.files.begin()), std::make_move_iterator(file.files.end()));
            }
            if (kind == "replace" && change.scope.value())
                scopes.insert(replacement_scope(change));
        }
        if (scopes.empty())
            co_return std::map<std::string, semantic::place, std::less<>>{};
        auto located = co_await node_call(
            s, project, {.action = "scope_locate", .revision = observed.version, .scope_refs = std::vector<std::string>{scopes.begin(), scopes.end()}}, actor,
            true);
        co_return std::move(located.located);
    }

    static auto check_unobserved_locks(services& s, const std::string& project, const std::string& session, const std::vector<change>& changes,
                                       const config::effective_limits& limits, const worlds::actor& actor) -> coroutine::task<> {
        auto observed = co_await node_call(s, project, {.action = "head"}, actor, true);
        std::vector<nodes::edit> edits;
        std::vector<std::string> unlocated;
        for (const auto& change : changes) {
            observed.files.clear();
            try {
                const std::vector requested{change};
                auto locations = co_await load_edit_sources(s, project, observed, requested, actor);
                auto candidate = edits_of(requested, observed, limits, locations);
                std::ranges::move(candidate, std::back_inserter(edits));
            } catch (const tool_error& e) {
                if (e.code != "not_found" && e.code != "missing_objects" && e.code != "text_not_found" && e.code != "ambiguous_edit" &&
                    e.code != "symbol_not_found" && e.code != "no_syntax_scopes" && e.code != "scope_ambiguous")
                    throw;
                unlocated.push_back(change.path.value());
            }
        }
        if (!edits.empty() || !unlocated.empty())
            co_await node_call(
                s, project,
                {.action = "scope_check_edits", .session = session, .symbols = std::move(unlocated), .expected = observed.frontier, .edits = std::move(edits)},
                actor, true);
    }

    static auto run(services& s, mcp::call_context, input in, mcp::notifier&, const worlds::actor& actor, session_mode mode = session_mode::agent)
        -> coroutine::task<output> {
        auto project = project_of(in);
        auto& action = in.action.value();
        if (in.observed.value())
            validate_observed(*in.observed.value());
        if (in.include_dependents.value() && action != "reverse")
            throw tool_error("invalid_argument", "include_dependents belongs to reverse");
        if (in.filter.value() && action != "history")
            throw tool_error("invalid_argument", "filter belongs to history");
        if (action == "apply" && in.changes.value())
            for (const auto& change : *in.changes.value())
                validate_change(change);
        const bool mutates = action == "apply" || action == "reverse" || action == "redo";
        std::string operation, operation_input;
        if (action == "receipt" && in.target.value()) {
            if (in.operation_id.value() || !in.target.value()->starts_with('#'))
                throw tool_error("invalid_argument", "receipt takes a contribution such as #14 in target, or an operation_id");
            auto receipt = co_await node_call(s, project, {.action = "receipt", .target = *in.target.value()}, actor, true);
            receipt.replayed = true;
            co_return co_await render_receipt(s, project, receipt, actor);
        }
        if (mutates || action == "receipt") {
            operation = lines::operation_of(in.operation_id.value().value_or(""), in.session.value().value_or(""));
            if (mutates)
                operation_input = content::hash_of(json::write(in)).str();
            if (auto receipt = co_await source_receipt(s, project, operation, operation_input, actor)) {
                receipt->replayed = true;
                co_return co_await render_receipt(s, project, *receipt, actor);
            }
            if (action == "receipt")
                throw tool_error(nodes::code::outcome_unknown, "original receipt has not been committed");
        }
        const bool line_read = action == "source_read";
        const auto session = co_await resolve_handle(s, project, in.session.value(), in.parent.value(), actor);
        const auto session_out = session.empty() ? std::nullopt : std::optional{session};
        output out{.handle = session_out};
        if (action == "inspect") {
            auto tree = co_await selected(s, project, "main", in.version.value().value_or(""), actor);
            out.version = revision_name(tree.labels.get().revision_name, tree.version);
            out.files = lines::manifest(tree);
            out.conflicts = tree.conflicts;
        } else if (action == "read" || line_read) {
            const auto& path = in.path.value();
            if (!line_read && !path)
                throw tool_error(nodes::code::invalid_record, "read names a path");
            auto version = in.version.value().value_or("");
            if (!line_read && in.known_digest.value()) {
                auto tree = co_await node_call(s, project, {.action = "stat", .revision = version, .target = *path}, actor, true);
                auto found = std::ranges::find(tree.files, *path, &nodes::file_view::path);
                if (found == tree.files.end())
                    throw tool_error(nodes::code::missing_objects, "file not in this version");
                if (found->digest == *in.known_digest.value())
                    co_return output{.version = revision_name(tree.labels.get().revision_name, tree.version),
                                     .path = found->path,
                                     .digest = found->digest,
                                     .kind = found->kind,
                                     .size = found->size,
                                     .executable = found->executable,
                                     .unchanged = true};
                version = tree.version;
            }
            const auto& start = in.start_line.value();
            const auto& end = in.end_line.value();
            bool directory = line_read && (!path || path->empty() || *path == "." || path->ends_with('/'));
            if (!directory) {
                auto files = co_await node_call(s, project, {.action = "read", .revision = version, .target = *path}, actor, true);
                version = files.version;
                auto file = std::ranges::find(files.files, *path, &nodes::file_view::path);
                if (file == files.files.end()) {
                    if (!line_read)
                        throw tool_error(nodes::code::missing_objects, *path + " is not in this version");
                    directory = true;
                } else {
                    std::optional<line_window> window;
                    if (line_read && (file->kind == "text" || start || end))
                        window = line_window{start.value_or(1), end};
                    const auto bounded = window || in.offset.value() || in.count.value();
                    const auto unchanged = in.known_digest.value() == file->digest;
                    const auto limits = bounded ? config::resolve(*s.snapshot(), project).limits : config::effective_limits{};
                    out = render_read(*file, in.offset.value(), in.count.value(), limits.read_max_bytes, window, unchanged, limits.read_max_lines);

                    out.version = revision_name(files.labels.get().revision_name, files.version);
                }
            }
            if (directory) {
                if (start || end)
                    throw tool_error(nodes::code::invalid_record, "line ranges require a file");
                out = co_await read_directory(s, project, version, path.value_or(""), actor);
            }
            if (line_read) {
                out.project = project;
                if (out.path)
                    out.observed = out.version;
                if (mode == session_mode::agent)
                    co_await remember_read(s, project, in.session.value(), in.parent.value(), in.open_session.value(), out, actor);
            }
        } else if (action == "compare") {
            if (!in.observed.value())
                throw tool_error(nodes::code::invalid_record, "compare requires observed");
            co_return co_await delta(s, project, *in.observed.value(), in.version.value().value_or(""), actor);
        } else if (action == "apply" || action == "reverse" || action == "redo") {
            const bool implicit = !in.observed.value() && action == "apply" && !session.empty();
            const auto changes = in.changes.value().value_or(std::vector<change>{});
            const auto limits = config::resolve(*s.snapshot(), project).limits;
            if (!implicit && !in.observed.value()) {
                if (action == "apply")
                    co_await check_unobserved_locks(s, project, session, changes, limits, actor);
                throw tool_error("observation_required", "read the target first or supply its observed revision");
            }
            auto observed = co_await node_call(s, project, {.action = "head", .revision = in.observed.value().value_or("")}, actor, true);
            nodes::node_request request{.action = action,
                                        .session = session,
                                        .parent = in.parent.value().value_or(""),
                                        .hold = mode == session_mode::agent,
                                        .note = in.intent.value().value_or("").substr(0, 200),
                                        .operation = operation,
                                        .caller_operation = std::string{in.operation_id.value().value_or("")},
                                        .expected = observed.frontier,
                                        .target = in.target.value().value_or(""),
                                        .intent = in.intent.value().value_or(""),
                                        .operation_input = operation_input,
                                        .contributions = {.include_dependents = in.include_dependents.value().value_or(false)}};
            if (action == "apply") {
                std::exception_ptr missing_observation;
                try {
                    if (implicit)
                        request.edits = co_await observed_edits(s, project, session, changes, limits, actor);
                    else {
                        const auto located = co_await load_edit_sources(s, project, observed, changes, actor);
                        request.edits = edits_of(changes, observed, limits, located);
                    }
                } catch (const tool_error& error) {
                    if (error.code == "observation_required")
                        missing_observation = util::capture_current_exception();
                    else if (!error.conflict_source || (error.code != "ambiguous_edit" && error.code != "ambiguous_observation"))
                        throw;
                    else {
                        request.action = "edit_refusal";
                        request.refusal = nodes::edit_refusal{error.code, error.what(), *error.conflict_source};
                    }
                }
                if (missing_observation) {
                    co_await check_unobserved_locks(s, project, session, changes, limits, actor);
                    std::rethrow_exception(missing_observation);
                }
                if (request.refusal) {
                    auto recorded = co_await node_call(s, project, std::move(request), actor);
                    co_return co_await render_receipt(s, project, recorded, actor);
                }
                if (request.edits.empty())
                    throw tool_error(nodes::code::invalid_record, "apply needs at least one change");
                if (mode == session_mode::agent && (!session.empty() || in.parent.value())) {
                    request.scope_hints.contract_revision = observed.version;
                    request.scope_hints.contracts = co_await contract_candidates(s, project, observed.version, request.edits);
                }
            }
            auto r = co_await node_call(s, project, std::move(request), actor);
            co_return co_await render_receipt(s, project, r, actor);
        } else if (action == "history") {
            if (in.target.value())
                throw tool_error("invalid_argument", "Narrow history with filter.first and filter.last, a path prefix or a handle.");
            const auto limits = config::resolve(*s.snapshot(), project).limits;
            auto r = co_await node_call(s, project,
                                        {.action = "history",
                                         .revision = in.version.value().value_or(""),
                                         .max_bytes = limits.read_max_bytes,
                                         .limit = limits.list_max_entries,
                                         .contributions = {.history_scope = in.filter.value()}},
                                        actor, true);
            std::vector<history_entry> entries;
            for (auto& h : r.history)
                entries.push_back({h.contribution, h.operation, h.intent, h.tool, h.parent_contributions, h.session});
            out.project = project;
            out.version = revision_name(r.labels.get().revision_name, r.version);
            out.entries = std::move(entries);
            out.truncated = r.truncated;
            out.history_overview = std::move(r.history_overview);
            out.filter = in.filter.value();
        } else if (action == "export") {
            // Any project in the workspace can restore a package.
            if (!in.package.value())
                throw tool_error(nodes::code::invalid_record, "an export names its package");
            // The package keeps the project's configuration beside its files.
            const auto pinned = co_await node_call(s, project, {.action = "head", .revision = in.version.value().value_or("")}, actor, true);
            const auto config = s.snapshot();
            const auto settings = config->projects.find(project);
            auto r = co_await node_call(s, project,
                                        {.action = "export",
                                         .revision = pinned.version,
                                         .target = *in.package.value(),
                                         .configuration = settings != config->projects.end() ? config::write(settings->second) : std::string{},
                                         .force = in.force.value().value_or(false)},
                                        actor);
            out.version = revision_name(pinned.labels.get().revision_name, pinned.version);
            out.files = lines::manifest(r);
        } else if (action == "restore") {
            if (!in.package.value() || !in.operation_id.value())
                throw tool_error(nodes::code::invalid_record, "a restore names its package and an operation_id");
            // A retry finds the original restore receipt.
            auto r = co_await node_call(s, project,
                                        {.action = "restore",
                                         .operation = lines::operation_of(*in.operation_id.value()),
                                         .caller_operation = *in.operation_id.value(),
                                         .target = *in.package.value()},
                                        actor);
            auto tree = co_await selected(s, project, "main", r.version, actor);
            out = {.version = revision_name(tree.labels.get().revision_name, tree.version),
                   .receipt = !r.labels.get().contribution.empty() ? r.labels.get().contribution : r.operation,
                   .operation_id = in.operation_id.value(),
                   .replayed = r.replayed};
            out.files = lines::manifest(tree);
            if (!r.configuration.empty())
                out.configuration = r.configuration;
        } else if (action == "contribution") {
            if (!in.target.value())
                throw tool_error(nodes::code::invalid_record, "a contribution names a history entry");
            auto most = config::resolve(*s.snapshot(), project).limits.read_max_bytes;
            nodes::node_request ask{.action = "contribution", .target = *in.target.value()};
            ask.max_bytes = most;
            auto r = co_await node_call(s, project, std::move(ask), actor, true);
            auto side = [most](const nodes::file_view& f) {
                file_side out{.path = f.path, .digest = f.digest, .kind = f.kind, .size = f.size, .executable = f.executable};
                if (f.kind == "text") {
                    out.text_truncated = f.text.size() > most || f.text.size() < f.size;
                    out.text = f.text.substr(0, lines::cut(f.text, most));
                }
                return out;
            };
            std::vector<file_change> changes;
            for (auto& c : r.changes)
                changes.push_back({c.type, c.before ? std::optional{side(*c.before)} : std::nullopt, c.after ? std::optional{side(*c.after)} : std::nullopt});
            std::vector<history_entry> entries;
            for (auto& h : r.history)
                entries.push_back({h.contribution, h.operation, h.intent, h.tool, h.parent_contributions, h.session});

            if (!r.labels.get().revision_name.empty())
                out.version = r.labels.get().revision_name;
            if (!r.labels.get().base_revision_name.empty())
                out.base_version = r.labels.get().base_revision_name;
            out.entries = std::move(entries);
            out.changes = std::move(changes);
        } else
            throw tool_error(nodes::code::invalid_record, "unknown source action " + action);
        co_return out;
    }
};

struct source_read : tool<"source_read",
                          "Read text at numbered lines or list the direct entries of a directory. Omit path for the root. "
                          "Pass open_handle on the first read for collaboration, or parent to join a parent handle. "
                          "Pass a known digest to omit the unchanged bytes.",
                          &read_only_annotations> {
    struct input {
        json::described<"Project", std::optional<std::string>> project{};
        json::described<"The view handle returned by an earlier call", std::optional<std::string>> handle{};
        json::described<"Parent session on a sub-agent's first read", std::optional<std::string>> parent{};
        json::described<"Recorded revision. Defaults to the current project state.", std::optional<std::string>> version{};
        json::described<"File or directory path, relative to the project root", std::optional<std::string>> path{};
        json::described<"First requested line, starting at 1", std::optional<std::uint64_t>> start_line{};
        json::described<"Last requested line, inclusive", std::optional<std::uint64_t>> end_line{};
        json::described<"Digest of cached file contents", std::optional<std::string>> known_digest{};
        json::described<"Set true to open a view handle and remember the source returned in this read", std::optional<bool>> open_handle{};
    };
    using output = source_operations::output;
    static auto run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output>;
};

struct source_search : tool<"source_search",
                            "Find text on source lines. Set regex: true for an RE2 expression. Narrow by path_prefix, glob, first_path and last_path, or "
                            "start_line and end_line. "
                            "Returns matching lines or groups with narrower queries. Set export_all to deliver all matches in a JSON artifact. "
                            "Pass a revision to search recorded source.",
                            &read_only_annotations> {
    struct input {
        json::described<"Project", std::optional<std::string>> project{};
        std::optional<std::string> version{}, handle{}, parent{};
        json::flatten<nodes::search_request> search{};
        json::described<"Deliver all matching source lines in a JSON artifact", std::optional<bool>> export_all{};
    };
    struct output {
        std::string project, version;
        std::optional<std::string> handle{};
        std::optional<nodes::search_request> selection{};
        json::flatten<nodes::search_report> report{};
        std::optional<query_artifact> artifact{};
    };
    static auto run(services& s, mcp::call_context, input in, mcp::notifier&, const worlds::actor& actor) -> coroutine::task<output> {
        const auto project = project_of(in);
        const auto handle = co_await resolve_handle(s, project, in.handle, in.parent, actor);
        const auto version = in.version.value_or("");
        const auto limits = config::resolve(*s.snapshot(), project).limits;
        nodes::node_request request{.action = "search",
                                    .revision = version,
                                    .max_bytes = limits.read_max_bytes,
                                    .limit = limits.search_max_matches,
                                    .search = nodes::search_command{.selection = std::move(in.search.value())}};
        if (in.export_all.value().value_or(false)) {
            request.search->transfer.emplace();
            request.max_bytes = nodes::search_transfer_bytes;
        }
        auto reply = co_await node_call(s, project, request, actor, true);
        output out{.project = project,
                   .version = revision_name(reply.labels.get().revision_name, reply.version),
                   .handle = handle.empty() ? std::nullopt : std::optional{handle},
                   .selection = request.search->selection.value()};
        const auto fits = [&] { return overview::wire_bytes(json::to_value(out), "source_search", limits.read_max_bytes) <= limits.read_max_bytes; };
        if (!request.search->transfer) {
            auto& report = out.report.value();
            report = std::move(reply.search.value());
            if (fits())
                co_return out;
            if (!report.overview && !report.items.empty()) {
                request.revision = reply.version;
                request.limit = 0;
                auto grouped = co_await node_call(s, project, request, actor, true);
                report = std::move(grouped.search.value());
            }
            while (!fits()) {
                if (report.groups.empty())
                    throw tool_error(nodes::code::resource_limit, "The source search summary exceeds the response budget.");
                report.groups.pop_back();
            }
            co_return out;
        }
        request.revision = std::move(reply.version);
        auto report = json::write(json::object{{"project", project}, {"version", out.version}, {"selection", json::to_value(out.selection)}});
        report.pop_back();
        report += R"(,"items":[)";
        bool has_rows = false;
        auto& counts = out.report.value();
        for (;;) {
            auto chunk = std::move(reply.search_export.value());
            counts.files += chunk.files;
            counts.matches += chunk.matches;
            auto records = std::string_view{chunk.records};
            if (!has_rows && !records.empty()) {
                records.remove_prefix(1);
                has_rows = true;
            }
            if (records.size() > constants::export_bytes - report.size())
                throw tool_error(nodes::code::resource_limit, "The source search report exceeds the export size limit. Narrow the search scope.");
            report.append(records);
            if (!chunk.next)
                break;
            request.search->transfer->from = std::move(chunk.next);
            reply = co_await node_call(s, project, request, actor, true);
        }
        report += std::format(R"(],"matches":{},"files":{}}})", counts.matches, counts.files);
        out.artifact = co_await deliver_query_report(s, project, "source-search.json", std::move(report), counts.matches);
        if (!fits()) {
            out.selection.reset();
            if (!fits())
                throw tool_error(nodes::code::resource_limit, "The search artifact receipt exceeds the response budget.");
        }
        co_return out;
    }
};

struct source_diff : tool<"source_diff", "Compare two project revisions and return a unified diff for changed text.", &read_only_annotations> {
    struct revision {
        json::described<"Recorded revision. Defaults to the current project state.", std::optional<std::string>> version{};
    };
    struct input {
        json::described<"Project", std::optional<std::string>> project{};
        revision base, head;
        std::optional<std::string> handle{}, parent{};
    };
    using output = source_operations::output;
    static auto run(services& s, mcp::call_context, input in, mcp::notifier&, const worlds::actor& actor) -> coroutine::task<output> {
        const auto project = project_of(in);
        co_await resolve_handle(s, project, in.handle, in.parent, actor);
        const auto base = in.base.version.value().value_or("");
        const auto head = in.head.version.value().value_or("");
        auto out = co_await source_operations::delta(s, project, base, head, actor);
        out.project = project;
        co_return out;
    }
};

struct source_edit : tool<"source_edit", "Replace unique old_text in one file or submit one atomic changes batch. Read the target before editing. "
                                         "Pass observed for an explicit revision. A scope such as src/parser.cpp#parse narrows a replacement."> {
    static constexpr mcp::tool_annotations annotations{
        .readOnlyHint = false, .destructiveHint = true, .idempotentHint = false, .openWorldHint = false, .title = "Edit source"};

    struct input {
        json::described<"Project", std::optional<std::string>> project{};
        std::optional<std::string> handle{}, parent{}, observed{}, operation_id{}, intent{};
        json::described<"One file for a replacement", std::optional<std::string>> path{};
        json::described<"Unique source text to replace", std::optional<std::string>> old_text{};
        json::described<"Replacement text", std::optional<std::string>> new_text{};
        json::described<"Scope reference such as path#name or path:line", std::optional<std::string>> scope{};
        json::described<"An atomic batch of file changes", std::optional<std::vector<change>>> changes{};
    };
    using output = source_operations::output;
    static auto run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output>;
};

struct history : tool<"history", "Read project history, inspect or undo a contribution, redo a reversal, or recover a write receipt.", &write_annotations> {
    using history_action = json::literal<"history", "contribution", "reverse", "redo", "receipt">;
    struct input {
        json::described<"Project", std::optional<std::string>> project{};
        history_action action{};
        std::optional<std::string> handle{}, parent{}, version{}, observed{}, operation_id{}, intent{}, target{};
        json::described<"Reverse dependent contributions with the selected contribution", std::optional<bool>> include_dependents{};
        json::described<"History scope by path prefix, handle or inclusive first and last contribution numbers", std::optional<nodes::history_filter>> filter{};
    };
    using output = source_operations::output;
    static auto run(services& s, mcp::call_context context, input in, mcp::notifier& note, const worlds::actor& actor) -> coroutine::task<output> {
        co_return co_await source_operations::run(s, context,
                                                  {.project = std::move(in.project.value()),
                                                   .action = in.action.view(),
                                                   .session = std::move(in.handle),
                                                   .parent = std::move(in.parent),
                                                   .version = std::move(in.version),
                                                   .observed = std::move(in.observed),
                                                   .operation_id = std::move(in.operation_id),
                                                   .intent = std::move(in.intent),
                                                   .target = std::move(in.target),
                                                   .include_dependents = in.include_dependents.value(),
                                                   .filter = in.filter.value()},
                                                  note, actor);
    }
};

// File operations read a snapshot and submit edits against that observed version.
auto main_tree(services& s, const std::string& project, const worlds::actor& actor, bool text = false) -> coroutine::task<nodes::node_reply> {
    co_return co_await node_call(s, project, {.action = text ? "inspect" : "tree"}, actor, true);
}
auto main_apply(services& s, const std::string& project, const worlds::actor& actor, const nodes::node_reply& observed, std::vector<change> changes,
                std::string operation_id, std::string intent, std::string result = {}) -> coroutine::task<nodes::node_reply> {
    auto limits = config::resolve(*s.snapshot(), project).limits;
    co_return co_await node_call(s, project,
                                 {.action = "apply",
                                  .operation = lines::operation_of(operation_id),
                                  .caller_operation = std::string{operation_id},
                                  .expected = observed.frontier,
                                  .edits = edits_of(changes, observed, limits),
                                  .intent = std::move(intent),
                                  .result = std::move(result)},
                                 actor);
}

} // namespace tools
