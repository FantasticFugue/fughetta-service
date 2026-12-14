export module difference;
import std;

export namespace difference {
struct replacement {
    std::size_t start, end;
    std::string_view text;
};
auto byte_edits(std::string_view before, std::string_view after) -> std::vector<replacement>;
auto unified(std::string_view before, std::span<const replacement> edits, std::string_view old_path, std::string_view new_path) -> std::string;

template <class source>
concept line_source = requires(const source& lines, std::size_t at) {
    { lines.line_count() } -> std::same_as<std::size_t>;
    { lines.line_at(at) } -> std::same_as<std::size_t>;
    { lines.line_start(at) } -> std::same_as<std::size_t>;
    { lines.copy_bytes(at, at) } -> std::convertible_to<std::string_view>;
};

struct text_edit {
    std::uint64_t offset, count;
    std::string_view replacement;
};

auto text_edits(std::string_view before, std::string_view after) -> std::vector<text_edit>;
auto unified(std::string_view before, std::string_view after, std::string_view old_path, std::string_view new_path) -> std::string;
struct line_range {
    std::uint64_t first, end;
};
auto changed_lines(std::string_view before, std::string_view after) -> std::vector<line_range>;
}

namespace difference {
namespace detail {
struct block {
    std::size_t old_begin, old_end, new_begin, new_end;
};

enum class granularity { line, scalar };

struct tokens {
    std::string_view text;
    std::vector<std::size_t> boundaries{0};

    template <granularity unit> static auto split(std::string_view bytes) -> tokens {
        tokens out{bytes};
        std::size_t cr = std::string_view::npos, lf = std::string_view::npos;
        if constexpr (unit == granularity::line) {
            cr = bytes.find('\r');
            lf = bytes.find('\n');
        }
        for (std::size_t at = 0; at < bytes.size();) {
            if constexpr (unit == granularity::line) {
                const auto newline = std::min(cr, lf);
                at = newline == std::string_view::npos ? bytes.size() : newline + 1;
                if (at < bytes.size() && bytes[at - 1] == '\r' && bytes[at] == '\n')
                    ++at;
                if (cr < at)
                    cr = bytes.find('\r', at);
                if (lf < at)
                    lf = bytes.find('\n', at);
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
    auto range(std::size_t begin, std::size_t end) const -> std::ranges::view auto {
        return std::views::iota(begin, end) | std::views::transform([this](std::size_t index) { return (*this)[index]; });
    }
};

auto shares_token(const tokens& before, const tokens& after, block range) -> bool {
    if (range.old_end - range.old_begin > range.new_end - range.new_begin)
        return shares_token(after, before, {range.new_begin, range.new_end, range.old_begin, range.old_end});
    std::unordered_set<std::string_view> old;
    old.insert_range(before.range(range.old_begin, range.old_end));
    return std::ranges::any_of(after.range(range.new_begin, range.new_end), [&](std::string_view token) { return old.contains(token); });
}

auto midpoint(const tokens& before, const tokens& after, block range, std::size_t max_distance) -> std::optional<std::pair<std::size_t, std::size_t>> {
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
    for (index distance = 0; distance <= rounds && static_cast<std::size_t>(distance) <= max_distance; ++distance) {
        if (auto split = advance(front, back, distance, front_start, front_end, false))
            return split;
        if (auto split = advance(back, front, distance, back_start, back_end, true))
            return split;
    }
    return {};
}

auto changes(const tokens& before, const tokens& after, std::size_t max_distance = std::numeric_limits<std::size_t>::max()) -> std::vector<block> {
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
        const auto split = midpoint(before, after, range, max_distance);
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
}
using namespace detail;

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

namespace detail {
auto diff_header(std::string_view old_path, std::string_view new_path) -> std::string {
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
    return std::format("--- {}\n+++ {}\n", file(old_path, "a/"), file(new_path, "b/"));
}

void append_hunks(std::string& out, const tokens& old_lines, const tokens& new_lines, std::span<const block> edits, std::size_t old_offset,
                  std::size_t new_offset) {
    const auto print = [&](char prefix, const tokens& lines, std::size_t begin, std::size_t end) {
        for (const auto line : lines.range(begin, end)) {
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
        out += std::format("@@ -{} +{} @@\n", range(old_offset + old_begin, old_offset + old_end), range(new_offset + new_begin, new_offset + new_end));
        auto cursor = old_begin;
        for (const auto& edit : edits.subspan(first, last - first + 1)) {
            print(' ', old_lines, cursor, edit.old_begin);
            print('-', old_lines, edit.old_begin, edit.old_end);
            print('+', new_lines, edit.new_begin, edit.new_end);
            cursor = edit.old_end;
        }
        print(' ', old_lines, cursor, old_end);
        first = last + 1;
    }
}

auto continuation(char c) -> bool { return (static_cast<unsigned char>(c) & 0xc0) == 0x80; }

auto trim(std::string_view old, std::string_view next, std::size_t offset) -> replacement {
    const auto common = std::min(old.size(), next.size());
    std::size_t first = 0, tail = 0;
    while (first < common && old[first] == next[first])
        ++first;
    while (first && first < next.size() && continuation(next[first]))
        --first;
    while (tail < common - first && old[old.size() - 1 - tail] == next[next.size() - 1 - tail])
        ++tail;
    while (tail && continuation(next[next.size() - tail]))
        --tail;
    return {offset + first, offset + old.size() - tail, next.substr(first, next.size() - first - tail)};
}
}

auto byte_edits(std::string_view before, std::string_view after) -> std::vector<replacement> {
    std::vector<replacement> out;
    if (before == after)
        return out;
    auto refine = [&](std::size_t begin, std::size_t end, std::string_view next) {
        auto e = trim(before.substr(begin, end - begin), next, begin);
        if (e.start == e.end || e.text.empty()) {
            if (e.start != e.end || !e.text.empty())
                out.push_back(e);
            return;
        }
        const auto old = before.substr(e.start, e.end - e.start);
        const auto left = tokens::split<granularity::line>(old), right = tokens::split<granularity::line>(e.text);
        for (auto h : changes(left, right, 64)) {
            auto part = trim(left.slice(h.old_begin, h.old_end), right.slice(h.new_begin, h.new_end), e.start + left.boundaries[h.old_begin]);
            if (h.old_end - h.old_begin == 1 && h.new_end - h.new_begin == 1 && part.end - part.start > 1 && part.text.size() > 1) {
                const auto a = tokens::split<granularity::scalar>(before.substr(part.start, part.end - part.start));
                const auto b = tokens::split<granularity::scalar>(part.text);
                for (auto c : changes(a, b, 64))
                    out.push_back({part.start + a.boundaries[c.old_begin], part.start + a.boundaries[c.old_end], b.slice(c.new_begin, c.new_end)});
            } else if (part.start != part.end || !part.text.empty())
                out.push_back(part);
        }
    };
    std::size_t begin = 0;
    constexpr std::size_t stride = 64;
    const auto common = before.size() == after.size() ? before.size() : 0;
    for (std::size_t pos = 0; pos + stride <= common; pos += stride) {
        if (before.substr(pos, stride) != after.substr(pos, stride))
            continue;
        auto left = pos, right = pos + stride;
        while (left < right && continuation(after[left]))
            ++left;
        while (right > left && ((right < after.size() && continuation(after[right])) || (right < before.size() && continuation(before[right]))))
            --right;
        if (left == right)
            continue;
        if (begin < left)
            refine(begin, left, after.substr(begin, left - begin));
        begin = right;
    }
    refine(begin, before.size(), after.substr(begin));
    std::ranges::reverse(out);
    return out;
}

auto unified(std::string_view before, std::string_view after, std::string_view old_path, std::string_view new_path) -> std::string {
    const auto old_lines = tokens::split<granularity::line>(before), new_lines = tokens::split<granularity::line>(after);
    const auto edits = changes(old_lines, new_lines);
    if (edits.empty())
        return {};
    auto out = diff_header(old_path, new_path);
    append_hunks(out, old_lines, new_lines, edits, 0, 0);
    return out;
}

template <class source_type>
auto render_edits(const source_type& lines, std::span<const replacement> edits, std::string_view old_path, std::string_view new_path) -> std::string {
    if (edits.empty())
        return {};
    auto window = [&](const replacement& edit) {
        constexpr std::size_t padding = 4;
        auto first = lines.line_at(edit.start), last = lines.line_at(edit.end);
        return std::pair{first - std::min(first, padding), std::min(lines.line_count(), last + 1 + padding)};
    };
    auto forward = edits | std::views::reverse;
    std::string out;
    std::size_t old_cursor = 0, new_cursor = 0;
    for (auto it = forward.begin(); it != forward.end();) {
        auto [first, last] = window(*it);
        auto stop = it + 1;
        for (; stop != forward.end(); ++stop) {
            auto [next_first, next_last] = window(*stop);
            if (next_first > last)
                break;
            last = std::max(last, next_last);
        }
        const auto start = lines.line_start(first), end = lines.line_start(last);
        const auto original = lines.copy_bytes(start, end);
        const std::string_view bytes{original};
        std::string updated;
        auto cursor = start;
        for (; it != stop; ++it) {
            updated.append(bytes.substr(cursor - start, it->start - cursor));
            updated.append(it->text);
            cursor = it->end;
        }
        updated.append(bytes.substr(cursor - start));
        const auto old_lines = tokens::split<granularity::line>(bytes);
        const auto new_lines = tokens::split<granularity::line>(updated);
        const auto hunks = changes(old_lines, new_lines);
        new_cursor += first - old_cursor;
        if (!hunks.empty()) {
            if (out.empty())
                out = diff_header(old_path, new_path);
            append_hunks(out, old_lines, new_lines, hunks, first, new_cursor);
        }
        old_cursor = last;
        new_cursor += new_lines.size();
    }
    return out;
}
export auto unified(const line_source auto& before, std::span<const replacement> edits, std::string_view old_path, std::string_view new_path) -> std::string {
    return render_edits(before, edits, old_path, new_path);
}

auto unified(std::string_view before, std::span<const replacement> edits, std::string_view old_path, std::string_view new_path) -> std::string {
    if (edits.empty())
        return {};
    struct flat_lines {
        tokens lines;
        auto line_at(std::size_t byte) const -> std::size_t { return std::ranges::upper_bound(lines.boundaries, byte) - lines.boundaries.begin() - 1; }
        auto line_start(std::size_t row) const -> std::size_t { return lines.boundaries[row]; }
        auto line_count() const -> std::size_t { return lines.size(); }
        auto copy_bytes(std::size_t begin, std::size_t end) const -> std::string_view { return lines.text.substr(begin, end - begin); }
    };
    return render_edits(flat_lines{tokens::split<granularity::line>(before)}, edits, old_path, new_path);
}
}
