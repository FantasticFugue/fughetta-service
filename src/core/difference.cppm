export module difference;
import std;

export namespace difference {
struct text_edit {
    std::uint64_t offset, count;
    std::string_view replacement;
};

auto text_edits(std::string_view before, std::string_view after) -> std::vector<text_edit>;
auto unified(std::string_view before, std::string_view after, std::string_view old_path, std::string_view new_path) -> std::string;
// The 1-based line ranges of `after` that differ from `before`; an empty range [first, first) marks lines removed before line first.
struct line_range {
    std::uint64_t first, end;
};
auto changed_lines(std::string_view before, std::string_view after) -> std::vector<line_range>;
} // namespace difference

namespace difference {
namespace {
struct block {
    std::size_t old_begin, old_end, new_begin, new_end;
};

enum class granularity { line, scalar };

struct tokens {
    std::string_view text;
    std::vector<std::size_t> boundaries{0};

    template <granularity Unit> static auto split(std::string_view bytes) -> tokens {
        tokens out{bytes};
        for (std::size_t at = 0; at < bytes.size();) {
            if constexpr (Unit == granularity::line) {
                const auto newline = bytes.find_first_of("\r\n", at);
                at = newline == std::string_view::npos ? bytes.size() : newline + 1;
                if (at < bytes.size() && bytes[at - 1] == '\r' && bytes[at] == '\n')
                    ++at;
            } else {
                ++at;
                while (at < bytes.size() && (static_cast<unsigned char>(bytes[at]) & 0xc0) == 0x80)
                    ++at;
            }
            out.boundaries.push_back(at);
        }
        return out;
    }

    auto slice(std::size_t begin, std::size_t end) const -> std::string_view { return text.substr(boundaries[begin], boundaries[end] - boundaries[begin]); }
    auto operator[](std::size_t index) const -> std::string_view { return slice(index, index + 1); }
    auto size() const -> std::size_t { return boundaries.size() - 1; }
};

auto shares_token(const tokens& before, const tokens& after, block range) -> bool {
    if (range.old_end - range.old_begin > range.new_end - range.new_begin)
        return shares_token(after, before, {range.new_begin, range.new_end, range.old_begin, range.old_end});
    std::unordered_set<std::string_view> old;
    for (auto at = range.old_begin; at < range.old_end; ++at)
        old.insert(before[at]);
    for (auto at = range.new_begin; at < range.new_end; ++at)
        if (old.contains(after[at]))
            return true;
    return false;
}

// Find the midpoint of a shortest edit path by walking from both ends.
// Each diagonal retains its furthest reached position, rather than the path history.
auto midpoint(const tokens& before, const tokens& after, block range) -> std::optional<std::pair<std::size_t, std::size_t>> {
    using index = std::ptrdiff_t;
    const auto old_size = static_cast<index>(range.old_end - range.old_begin);
    const auto new_size = static_cast<index>(range.new_end - range.new_begin);
    const auto delta = old_size - new_size;
    const auto rounds = (old_size + new_size + 1) / 2;
    const auto center = rounds + 1;
    const auto width = static_cast<std::size_t>(2 * center + 1);
    std::vector<index> front(width, -1), back(width, -1);
    front[center + 1] = back[center + 1] = 0;
    index front_start = 0, front_end = 0, back_start = 0, back_end = 0;
    const bool odd = delta % 2 != 0;
    auto advance = [&](std::vector<index>& wave, const std::vector<index>& opposite, index distance, index& start, index& end,
                       bool reverse) -> std::optional<std::pair<std::size_t, std::size_t>> {
        for (auto diagonal = -distance + start; diagonal <= distance - end; diagonal += 2) {
            const auto slot = center + diagonal;
            auto x = diagonal == -distance || (diagonal != distance && wave[slot - 1] < wave[slot + 1]) ? wave[slot + 1] : wave[slot - 1] + 1;
            auto y = x - diagonal;
            if (x < 0 || y < 0)
                continue;
            while (x < old_size && y < new_size) {
                const auto old_at = reverse ? range.old_end - 1 - x : range.old_begin + x;
                const auto new_at = reverse ? range.new_end - 1 - y : range.new_begin + y;
                if (before[old_at] != after[new_at])
                    break;
                ++x;
                ++y;
            }
            wave[slot] = x;
            if (x > old_size) {
                end += 2;
                continue;
            }
            if (y > new_size) {
                start += 2;
                continue;
            }
            const auto opposing = center + delta - diagonal;
            if (reverse == odd || opposing < 0 || opposing >= static_cast<index>(width) || opposite[opposing] < 0 || x < old_size - opposite[opposing])
                continue;
            const auto split = reverse ? opposite[opposing] : x;
            const auto split_diagonal = reverse ? delta - diagonal : diagonal;
            return std::pair{range.old_begin + split, range.new_begin + split - split_diagonal};
        }
        return {};
    };
    for (index distance = 0; distance <= rounds; ++distance) {
        if (auto split = advance(front, back, distance, front_start, front_end, false))
            return split;
        if (auto split = advance(back, front, distance, back_start, back_end, true))
            return split;
    }
    return {};
}

auto changes(const tokens& before, const tokens& after) -> std::vector<block> {
    std::vector<block> out, pending{{0, before.size(), 0, after.size()}};
    auto emit = [&](block range) {
        if (range.old_begin == range.old_end && range.new_begin == range.new_end)
            return;
        if (!out.empty() && out.back().old_end == range.old_begin && out.back().new_end == range.new_begin) {
            out.back().old_end = range.old_end;
            out.back().new_end = range.new_end;
        } else
            out.push_back(range);
    };
    while (!pending.empty()) {
        auto range = pending.back();
        pending.pop_back();
        while (range.old_begin < range.old_end && range.new_begin < range.new_end && before[range.old_begin] == after[range.new_begin]) {
            ++range.old_begin;
            ++range.new_begin;
        }
        while (range.old_begin < range.old_end && range.new_begin < range.new_end && before[range.old_end - 1] == after[range.new_end - 1]) {
            --range.old_end;
            --range.new_end;
        }
        if (range.old_begin == range.old_end || range.new_begin == range.new_end || !shares_token(before, after, range)) {
            emit(range);
            continue;
        }
        const auto split = midpoint(before, after, range);
        if (!split || *split == std::pair{range.old_begin, range.new_begin} || *split == std::pair{range.old_end, range.new_end}) {
            emit(range);
            continue;
        }
        const auto [old_at, new_at] = *split;
        pending.push_back({old_at, range.old_end, new_at, range.new_end});
        pending.push_back({range.old_begin, old_at, range.new_begin, new_at});
    }
    return out;
}

auto scalars(std::string_view text) -> std::uint64_t {
    return static_cast<std::uint64_t>(std::ranges::count_if(text, [](unsigned char byte) { return (byte & 0xc0) != 0x80; }));
}
} // namespace

auto text_edits(std::string_view before, std::string_view after) -> std::vector<text_edit> {
    if (before == after)
        return {};
    const auto old_lines = tokens::split<granularity::line>(before), new_lines = tokens::split<granularity::line>(after);
    std::vector<text_edit> out;
    std::uint64_t offset = 0;
    std::size_t previous = 0;
    for (const auto& lines : changes(old_lines, new_lines)) {
        offset += scalars(old_lines.slice(previous, lines.old_begin));
        const auto old_text = tokens::split<granularity::scalar>(old_lines.slice(lines.old_begin, lines.old_end));
        const auto new_text = tokens::split<granularity::scalar>(new_lines.slice(lines.new_begin, lines.new_end));
        for (const auto& characters : changes(old_text, new_text))
            out.push_back({offset + characters.old_begin, characters.old_end - characters.old_begin, new_text.slice(characters.new_begin, characters.new_end)});
        offset += old_text.size();
        previous = lines.old_end;
    }
    return out;
}

auto changed_lines(std::string_view before, std::string_view after) -> std::vector<line_range> {
    std::vector<line_range> out;
    if (before == after)
        return out;
    for (const auto& lines : changes(tokens::split<granularity::line>(before), tokens::split<granularity::line>(after)))
        out.push_back({lines.new_begin + 1, lines.new_end + 1});
    return out;
}

auto unified(std::string_view before, std::string_view after, std::string_view old_path, std::string_view new_path) -> std::string {
    const auto old_lines = tokens::split<granularity::line>(before), new_lines = tokens::split<granularity::line>(after);
    const auto edits = changes(old_lines, new_lines);
    if (edits.empty())
        return {};

    const auto file = [](std::string_view path, std::string_view prefix) {
        if (path.empty())
            return std::string{"/dev/null"};
        if (path.find_first_of("\\\"\t\r\n") == std::string_view::npos)
            return std::string{prefix} + std::string{path};
        auto name = std::string{"\""} + std::string{prefix};
        for (const auto ch : path)
            switch (ch) {
            case '\\':
                name += "\\\\";
                break;
            case '"':
                name += "\\\"";
                break;
            case '\t':
                name += "\\t";
                break;
            case '\r':
                name += "\\r";
                break;
            case '\n':
                name += "\\n";
                break;
            default:
                name += ch;
                break;
            }
        return name + '"';
    };
    auto out = std::format("--- {}\n+++ {}\n", file(old_path, "a/"), file(new_path, "b/"));
    const auto print = [&](char prefix, const tokens& lines, std::size_t begin, std::size_t end) {
        for (auto at = begin; at < end; ++at) {
            const auto line = lines[at];
            out += prefix;
            out += line;
            if (!line.ends_with('\n')) {
                out += '\n';
                if (!line.ends_with('\r'))
                    out += "\\ No newline at end of file\n";
            }
        }
    };
    const auto range = [](std::size_t begin, std::size_t end) {
        const auto count = end - begin;
        return count == 1 ? std::to_string(begin + 1) : std::format("{},{}", begin + (count != 0), count);
    };
    constexpr std::size_t context = 3;
    for (std::size_t first = 0; first < edits.size();) {
        auto last = first;
        while (last + 1 < edits.size() && edits[last + 1].old_begin - edits[last].old_end <= 2 * context)
            ++last;
        const auto leading = std::min(context, edits[first].old_begin);
        const auto trailing = std::min(context, old_lines.size() - edits[last].old_end);
        const auto old_begin = edits[first].old_begin - leading, new_begin = edits[first].new_begin - leading;
        const auto old_end = edits[last].old_end + trailing, new_end = edits[last].new_end + trailing;
        out += std::format("@@ -{} +{} @@\n", range(old_begin, old_end), range(new_begin, new_end));
        auto cursor = old_begin;
        for (auto at = first; at <= last; ++at) {
            const auto& edit = edits[at];
            print(' ', old_lines, cursor, edit.old_begin);
            print('-', old_lines, edit.old_begin, edit.old_end);
            print('+', new_lines, edit.new_begin, edit.new_end);
            cursor = edit.old_end;
        }
        print(' ', old_lines, cursor, old_end);
        first = last + 1;
    }
    return out;
}
} // namespace difference
