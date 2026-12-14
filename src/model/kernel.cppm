export module kernel;
import std;

export namespace crdt {

[[noreturn]] inline void outside_attribution() { throw std::out_of_range("expected an attribution range within the visible text"); }
[[noreturn]] inline void unknown_anchor() { throw std::out_of_range("expected a CRDT anchor inside a known run"); }

inline auto changed_range(std::string_view before, std::string_view after) -> std::tuple<std::size_t, std::size_t, std::size_t> {
    const auto length = std::min(before.size(), after.size());
    std::size_t start = 0;
    while (start < length && before[start] == after[start])
        ++start;
    std::size_t suffix = 0;
    while (suffix < length - start && before[before.size() - 1 - suffix] == after[after.size() - 1 - suffix])
        ++suffix;
    while (start && start < after.size() && (static_cast<unsigned char>(after[start]) & 0xc0) == 0x80)
        --start;
    while (suffix && (static_cast<unsigned char>(after[after.size() - suffix]) & 0xc0) == 0x80)
        --suffix;
    return {start, before.size() - suffix, after.size() - suffix};
}

template <class id_type> struct anchor {
    id_type run{};
    std::uint64_t offset{};
    auto operator<=>(const anchor&) const -> std::strong_ordering = default;
};
template <class id_type> struct removal {
    id_type run{};
    std::uint64_t offset{}, length{};
};
template <class id_type> struct splice {
    std::optional<anchor<id_type>> left{};
    std::vector<removal<id_type>> removed{};
    id_type id{};
    std::string text;
};

struct run_text {
    std::variant<std::string, std::shared_ptr<const std::string>> storage;
    std::string_view bytes;
    std::vector<std::size_t> breaks;
    std::vector<std::size_t> lone_cr;
    explicit run_text(std::string text) : storage(std::move(text)), bytes(std::get<0>(storage)) { index(); }
    explicit run_text(std::shared_ptr<const std::string> text) : storage(std::move(text)), bytes(*std::get<1>(storage)) { index(); }
    run_text(const run_text&) = delete;

private:
    void index() {
        for (auto pos = bytes.find('\n'); pos != bytes.npos; pos = bytes.find('\n', pos + 1))
            breaks.push_back(pos);
        for (auto pos = bytes.find('\r'); pos != bytes.npos; pos = bytes.find('\r', pos + 1))
            if (pos + 1 == bytes.size() || bytes[pos + 1] != '\n')
                lone_cr.push_back(pos);
    }
};

struct byte_point {
    std::size_t row{}, column{};
};

class visible_text {
    struct segment {
        std::shared_ptr<const run_text> run;
        std::size_t begin, end, offset;
        byte_point start;
        std::size_t prior_cr;
        auto cr_count(std::size_t length) const -> std::size_t {
            const auto& cr = run->lone_cr;
            return std::ranges::lower_bound(cr, offset + length) - std::ranges::lower_bound(cr, offset);
        }
        auto point(std::size_t length) const -> byte_point {
            const auto& lf = run->breaks;
            const auto first = std::ranges::lower_bound(lf, offset);
            const auto last = std::lower_bound(first, lf.end(), offset + length);
            if (first == last)
                return {start.row, start.column + length};
            return {start.row + static_cast<std::size_t>(last - first), offset + length - last[-1] - 1};
        }
    };
    std::vector<segment> segments_;
    std::size_t size_{};
    byte_point end_{};
    std::size_t lone_cr_{};
    mutable std::once_flag flattened_;
    mutable std::shared_ptr<const std::string> flat_;

    auto locate(std::size_t pos) const -> std::vector<segment>::const_iterator { return std::ranges::upper_bound(segments_, pos, {}, &segment::end); }

    template <class> friend class text_buffer;
    void append(std::shared_ptr<const run_text> run, std::size_t offset, std::size_t length) {
        if (!length)
            return;
        if (!segments_.empty() && last_byte() == '\r' && run->bytes[offset] == '\n')
            --lone_cr_;
        segments_.push_back({std::move(run), size_, size_ + length, offset, end_, lone_cr_});
        size_ += length;
        const auto& tail = segments_.back();
        end_ = tail.point(length);
        lone_cr_ += tail.cr_count(length);
        if (last_byte() == '\r' && offset + length < tail.run->bytes.size() && tail.run->bytes[offset + length] == '\n')
            ++lone_cr_;
    }

    auto last_byte() const -> char {
        const auto& s = segments_.back();
        return s.run->bytes[s.offset + s.end - s.begin - 1];
    }

public:
    visible_text() = default;
    explicit visible_text(std::shared_ptr<const run_text> run) {
        const auto length = run->bytes.size();
        append(std::move(run), 0, length);
    }
    auto line_count() const -> std::size_t { return end_.row + lone_cr_ + (size_ && last_byte() != '\n' && last_byte() != '\r'); }
    auto line_at(std::size_t pos) const -> std::size_t {
        if (pos == size_)
            return line_count();
        auto s = locate(pos);
        const auto length = pos - s->begin;
        return s->point(length).row + s->prior_cr + s->cr_count(length);
    }
    auto line_start(std::size_t line) const -> std::size_t {
        if (!line)
            return 0;
        if (line == line_count())
            return size_;
        auto low = std::size_t{}, high = size_;
        while (low < high) {
            auto middle = low + (high - low) / 2;
            if (line_at(middle) < line)
                low = middle + 1;
            else
                high = middle;
        }
        return low;
    }
    auto copy_bytes(std::size_t begin, std::size_t end) const -> std::string {
        std::string out;
        out.reserve(end - begin);
        for (auto it = locate(begin); begin < end; ++it) {
            const auto n = std::min(it->end, end) - begin;
            out.append(it->run->bytes, it->offset + begin - it->begin, n);
            begin += n;
        }
        return out;
    }
    auto size() const -> std::size_t { return size_; }
    auto chunk(std::size_t pos) const -> std::string_view {
        const auto it = locate(pos);
        if (it == segments_.end())
            return {};
        return std::string_view{it->run->bytes}.substr(it->offset + pos - it->begin, it->end - pos);
    }
    auto point(std::size_t pos) const -> byte_point {
        const auto it = locate(pos);
        return it == segments_.end() ? end_ : it->point(pos - it->begin);
    }
    auto text() const -> std::string_view {
        if (segments_.size() == 1 && segments_.front().offset + size_ == segments_.front().run->bytes.size())
            return chunk(0);
        return *bytes();
    }
    auto bytes() const -> std::shared_ptr<const std::string> {
        if (segments_.size() == 1 && size_ == segments_.front().run->bytes.size()) {
            const auto& run = segments_.front().run;
            if (run->storage.index() == 1)
                return std::get<1>(run->storage);
            return {run, &std::get<0>(run->storage)};
        }
        std::call_once(flattened_, [&] {
            std::string joined;
            joined.reserve(size_);
            for (const auto& s : segments_)
                joined.append(s.run->bytes, s.offset, s.end - s.begin);
            flat_ = std::make_shared<const std::string>(std::move(joined));
        });
        return flat_;
    }
};

enum class attribution_kind : std::uint8_t { inserted, deleted };

template <class id_type> struct attribution_hit {
    id_type id{};
    attribution_kind kind{};
    std::size_t begin{}, end{};
};

template <class id_type> struct stored_run {
    id_type id{};
    std::optional<anchor<id_type>> origin{};
    std::string text{};
};
template <class id_type> struct stored_piece {
    id_type id{};
    std::uint64_t offset{}, length{};
    std::vector<id_type> removed_by{};
    bool retracted{};
};
template <class id_type> struct stored_buffer {
    std::vector<stored_run<id_type>> runs{};
    std::vector<stored_piece<id_type>> pieces{};
};

template <class id_type> class text_buffer {
    struct piece {
        id_type id;
        std::uint64_t offset, length;
        std::shared_ptr<const run_text> text;
        std::vector<id_type> removed_by{};
        bool retracted{};
        auto hidden() const noexcept -> bool { return !removed_by.empty() || retracted; }
    };
    using position = typename std::list<piece>::iterator;
    struct run {
        std::optional<anchor<id_type>> origin;
        std::map<std::uint64_t, position> parts{};
    };
    std::list<piece> pieces_;
    std::map<id_type, run> runs_;

    auto boundary(id_type id, std::uint64_t end) -> position {
        auto& parts = runs_.at(id).parts;
        auto at = parts.lower_bound(end);
        if (at == parts.begin())
            unknown_anchor();
        auto pos = std::prev(at)->second;
        if (end > pos->offset + pos->length)
            unknown_anchor();
        if (end == pos->offset + pos->length)
            return std::next(pos);
        auto tail = pieces_.insert(std::next(pos), piece{id, end, pos->offset + pos->length - end, pos->text, pos->removed_by, pos->retracted});
        pos->length = end - pos->offset;
        parts.emplace_hint(at, end, tail);
        return tail;
    }

    void insert_at(id_type id, std::optional<anchor<id_type>> left, std::string text) {
        if (text.empty() || runs_.contains(id))
            return;
        auto pos = left ? boundary(left->run, left->offset) : pieces_.begin();
        while (pos != pieces_.end()) {
            auto ancestor = pos->id;
            if (left && ancestor == left->run)
                break;
            auto origin = runs_.at(ancestor).origin;
            while (origin && origin != left && (!left || origin->run != left->run)) {
                ancestor = origin->run;
                origin = runs_.at(ancestor).origin;
            }
            if (origin != left || ancestor < id)
                break;
            ++pos;
        }
        auto inserted = pieces_.insert(pos, piece{id, 0, text.size(), std::make_shared<const run_text>(std::move(text))});
        runs_.emplace(id, run{left, {{0, inserted}}});
    }

    void retract(id_type id, bool hidden) {
        if (auto found = runs_.find(id); found != runs_.end())
            for (auto pos : found->second.parts | std::views::values)
                pos->retracted = hidden;
    }

public:
    text_buffer() = default;
    text_buffer(text_buffer&&) noexcept = default;
    auto operator=(text_buffer&&) noexcept -> text_buffer& = default;
    text_buffer(const text_buffer& other) : pieces_(other.pieces_) {
        for (auto pos = pieces_.begin(); pos != pieces_.end(); ++pos)
            runs_.try_emplace(pos->id, run{other.runs_.at(pos->id).origin}).first->second.parts.emplace(pos->offset, pos);
    }
    auto operator=(const text_buffer& other) -> text_buffer& { return *this = text_buffer{other}; }

    explicit text_buffer(stored_buffer<id_type> from) {
        std::map<id_type, std::shared_ptr<const run_text>> texts;
        for (auto& kept : from.runs) {
            texts.emplace(kept.id, std::make_shared<const run_text>(std::move(kept.text)));
            runs_.emplace(kept.id, run{kept.origin});
        }
        for (auto& kept : from.pieces) {
            const auto pos =
                pieces_.insert(pieces_.end(), piece{kept.id, kept.offset, kept.length, texts.at(kept.id), std::move(kept.removed_by), kept.retracted});
            runs_.at(kept.id).parts.emplace(kept.offset, pos);
        }
    }

    auto stored() const -> stored_buffer<id_type> {
        stored_buffer<id_type> out;
        for (const auto& [id, kept] : runs_)
            out.runs.push_back({.id = id, .origin = kept.origin, .text = std::string{kept.parts.begin()->second->text->bytes}});
        for (const auto& part : pieces_)
            out.pieces.push_back({.id = part.id, .offset = part.offset, .length = part.length, .removed_by = part.removed_by, .retracted = part.retracted});
        return out;
    }

    void insert(id_type id, std::optional<id_type> left, std::string text, std::optional<std::uint64_t> offset = {}) {
        std::optional<anchor<id_type>> position;
        if (left)
            position = anchor<id_type>{*left, offset.value_or(runs_.at(*left).parts.begin()->second->text->bytes.size())};
        insert_at(id, position, std::move(text));
    }

    void erase(id_type id, std::uint64_t offset, std::uint64_t length, id_type by) {
        if (!length)
            return;
        auto found = runs_.find(id);
        if (found == runs_.end())
            return;
        auto& parts = found->second.parts;
        const std::uint64_t size = parts.begin()->second->text->bytes.size();
        if (offset >= size)
            return;
        const auto end = offset + std::min(length, size - offset);
        if (offset)
            (void)boundary(id, offset);
        (void)boundary(id, end);
        for (auto it = parts.lower_bound(offset); it != parts.end() && it->first < end; ++it) {
            auto& removed = it->second->removed_by;
            if (!std::ranges::contains(removed, by))
                removed.push_back(by);
        }
    }

    void restore(id_type id, std::uint64_t offset, std::uint64_t length, id_type by) {
        if (!length)
            return;
        const auto end = offset + length;
        if (offset)
            (void)boundary(id, offset);
        (void)boundary(id, end);
        auto& parts = runs_.at(id).parts;
        for (auto it = parts.lower_bound(offset); it != parts.end() && it->first < end; ++it)
            std::erase(it->second->removed_by, by);
    }

    auto replacement(id_type id, std::uint64_t begin, std::uint64_t end, std::string text) const -> splice<id_type> {
        splice<id_type> edit{.id = id, .text = std::move(text)};
        std::uint64_t cursor = 0;
        for (const auto& p : pieces_) {
            if (p.hidden())
                continue;
            const auto next = cursor + p.length;
            if (cursor < begin && begin <= next)
                edit.left = anchor<id_type>{p.id, p.offset + begin - cursor};
            const auto lo = std::max(cursor, begin), hi = std::min(next, end);
            if (lo < hi)
                edit.removed.push_back({p.id, p.offset + lo - cursor, hi - lo});
            cursor = next;
            if (cursor >= end)
                break;
        }
        if (begin > end || end > cursor)
            throw std::out_of_range("expected a replacement range within the visible text");
        return edit;
    }

    auto visible_offset(anchor<id_type> at) const -> std::size_t {
        std::size_t cursor = 0;
        for (const auto& p : pieces_) {
            if (p.hidden())
                continue;
            if (p.id == at.run && p.offset < at.offset && at.offset <= p.offset + p.length)
                return cursor + at.offset - p.offset;
            cursor += p.length;
        }
        throw std::out_of_range("expected an anchor inside the visible revision");
    }

    void apply(const splice<id_type>& edit) {
        for (const auto& r : edit.removed)
            erase(r.run, r.offset, r.length, edit.id);
        insert_at(edit.id, edit.left, edit.text);
        retract(edit.id, false);
    }

    void revert(const splice<id_type>& edit) {
        for (const auto& r : edit.removed)
            restore(r.run, r.offset, r.length, edit.id);
        retract(edit.id, true);
    }

    auto attribute(std::size_t begin, std::size_t end) const -> std::vector<attribution_hit<id_type>> {
        return attribute(begin, end, [](const id_type&) { return false; });
    }

    template <std::predicate<const id_type&> Filtered>
    auto attribute(std::size_t begin, std::size_t end, Filtered&& filtered) const -> std::vector<attribution_hit<id_type>> {
        if (begin > end)
            outside_attribution();
        std::vector<attribution_hit<id_type>> hits;
        const auto add = [&](id_type id, attribution_kind kind, std::size_t lo, std::size_t hi) {
            if (id == id_type{})
                return;
            for (auto& h : hits | std::views::reverse) {
                if (h.end < lo)
                    break;
                if (h.id == id && h.kind == kind && h.end == lo) {
                    h.end = hi;
                    return;
                }
            }
            hits.push_back({id, kind, lo, hi});
        };
        std::size_t cursor = 0;
        for (const auto& p : pieces_) {
            if (p.retracted || filtered(p.id))
                continue;
            if (std::ranges::all_of(p.removed_by, filtered)) {
                const auto next = cursor + p.length;
                if (begin == end ? cursor <= begin && begin <= next : std::max(cursor, begin) < std::min(next, end))
                    add(p.id, attribution_kind::inserted, std::max(cursor, begin), std::min(next, end));
                cursor = next;
            } else if (begin <= cursor && cursor <= end) {
                for (const auto& by : p.removed_by)
                    if (!filtered(by))
                        add(by, attribution_kind::deleted, cursor, cursor);
            }
        }
        if (begin > end || end > cursor)
            outside_attribution();
        return hits;
    }

    template <std::predicate<const id_type&> Filtered> auto visible(Filtered&& filtered) const -> std::unique_ptr<const visible_text> {
        auto view = std::make_unique<visible_text>();
        for (const auto& p : pieces_)
            if (!p.retracted && !filtered(p.id) && std::ranges::all_of(p.removed_by, filtered))
                view->append(p.text, p.offset, p.length);
        return view;
    }

    auto visible() const -> std::unique_ptr<const visible_text> {
        return visible([](const id_type&) { return false; });
    }

    auto equals(std::string_view text) const -> bool {
        for (const auto& p : pieces_) {
            if (p.hidden())
                continue;
            if (!text.starts_with(p.text->bytes.substr(p.offset, p.length)))
                return false;
            text.remove_prefix(p.length);
        }
        return text.empty();
    }

    auto materialize() const -> std::string {
        std::string out;
        for (const auto& p : pieces_)
            if (!p.hidden())
                out.append(p.text->bytes, p.offset, p.length);
        return out;
    }
};

}
