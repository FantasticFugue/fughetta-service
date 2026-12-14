export module codec;
import sodium;
import utility;
import std;
import content;
import meta;

export namespace nodes {
namespace code {
inline constexpr std::string_view ok = "ok";
inline constexpr std::string_view invalid_record = "invalid_record";
inline constexpr std::string_view storage_failure = "storage_failure";
inline constexpr std::string_view resource_limit = "resource_limit";
inline constexpr std::string_view missing_objects = "missing_objects";
inline constexpr std::string_view source_conflict = "source_conflict";
inline constexpr std::string_view permission_denied = "permission_denied";
inline constexpr std::string_view outcome_unknown = "outcome_unknown";
inline constexpr std::string_view policy_denied = "policy_denied";
inline constexpr std::string_view identity_conflict = "identity_conflict";
inline constexpr std::string_view directory_changed = "directory_changed";
inline constexpr std::string_view unsupported_content = "unsupported_content";
inline constexpr std::string_view already_exists = "already_exists";
inline constexpr std::string_view not_found = "not_found";
inline constexpr std::string_view unsynced = "unsynced";
}

struct error : std::runtime_error, util::retained_exception {
    std::string code;
    std::vector<std::string> missing;
    std::vector<std::string> conflicts;
    error(std::string_view c, std::string message) : std::runtime_error(message), code(c) {}
    ~error() override;
    auto retain() const noexcept -> std::exception_ptr override;
};
auto error::retain() const noexcept -> std::exception_ptr { return util::copy_current_exception(*this); }

error::~error() = default;

[[noreturn]] void fail(std::string_view code, std::string reason) { throw error{code, std::move(reason)}; }
inline void checked_path(std::string_view path) {
    try {
        content::checked_path(path);
    } catch (const std::invalid_argument& e) {
        fail(nodes::code::invalid_record, e.what());
    }
}
inline void checked_name(std::string_view name) {
    try {
        content::checked_name(name);
    } catch (const std::invalid_argument& e) {
        fail(nodes::code::invalid_record, e.what());
    }
}
auto digest_of(std::string_view bytes) -> std::string;

struct bytes {
    std::string data;
    auto operator==(const bytes&) const -> bool = default;
};
struct value {
    using array = std::vector<value>;
    struct map : std::vector<std::pair<std::string, value>> {
        using base = std::vector<std::pair<std::string, value>>;
        map() = default;
        map(std::initializer_list<base::value_type> fields);
        auto lower(std::string_view key) const -> std::size_t;
        auto find(std::string_view key) -> base::iterator;
        auto find(std::string_view key) const -> base::const_iterator;
        auto operator[](std::string_view key) -> value&;
        auto emplace(std::string key, value item) -> std::pair<base::iterator, bool>;
        auto operator==(const map& other) const -> bool;
    };
    std::variant<std::monostate, bool, std::uint64_t, bytes, std::string, array, map> data;
    value() = default;
    template <std::same_as<bool> flag_type> value(flag_type v) : data(v) {}
    value(std::uint64_t v) : data(v) {}
    value(bytes v) : data(std::move(v)) {}
    value(std::string v) : data(std::move(v)) {}
    template <std::size_t size> value(const char (&v)[size]) : data(std::string{std::string_view{v}}) {}
    template <class enum_type>
        requires std::is_enum_v<enum_type>
    value(enum_type v) : data(std::string{meta::name(v)}) {}
    value(array v) : data(std::move(v)) {}
    value(map v) : data(std::move(v)) {}
    value(const value& other) {
        switch (other.data.index()) {
        case 0:
            break;
        case 1:
            data.emplace<bool>(other.boolean());
            break;
        case 2:
            data.emplace<std::uint64_t>(other.number());
            break;
        case 3:
            data.emplace<bytes>(bytes{other.raw()});
            break;
        case 4:
            data.emplace<std::string>(other.text());
            break;
        case 5:
            data.emplace<array>(other.list());
            break;
        case 6:
            data.emplace<map>(other.object());
            break;
        default:
            fail(nodes::code::invalid_record, "expected an in-memory record value of a known kind");
        }
    }
    value(value&&) = default;
    auto operator=(value&&) -> value& = default;
    auto operator=(const value& other) -> value& {
        if (this != &other) {
            value copy{other};
            data.swap(copy.data);
        }
        return *this;
    }
    auto operator==(const value&) const -> bool = default;
    auto object() const -> const map& {
        if (std::holds_alternative<map>(data))
            return std::get<map>(data);
        fail(nodes::code::invalid_record, "expected map");
    }
    auto list() const -> const array& {
        if (std::holds_alternative<array>(data))
            return std::get<array>(data);
        fail(nodes::code::invalid_record, "expected array");
    }
    auto text() const -> const std::string& {
        if (std::holds_alternative<std::string>(data))
            return std::get<std::string>(data);
        fail(nodes::code::invalid_record, "expected string");
    }
    auto raw() const -> const std::string& {
        if (std::holds_alternative<bytes>(data))
            return std::get<bytes>(data).data;
        fail(nodes::code::invalid_record, "expected bytes");
    }
    auto number() const -> std::uint64_t {
        if (std::holds_alternative<std::uint64_t>(data))
            return std::get<std::uint64_t>(data);
        fail(nodes::code::invalid_record, "expected unsigned integer");
    }
    auto boolean() const -> bool {
        if (std::holds_alternative<bool>(data))
            return std::get<bool>(data);
        fail(nodes::code::invalid_record, "expected boolean");
    }
    auto at(std::string_view key) const -> const value& {
        auto& m = object();
        auto index = m.lower(key);
        const std::span fields{m};
        if (index == m.size() || std::string_view{fields[index].first} != key)
            fail(nodes::code::invalid_record, std::format("expected a record field named {}", key));
        return fields[index].second;
    }
};
inline value::map::map(std::initializer_list<base::value_type> fields) : base(fields) {
    if (!std::ranges::is_sorted(*this, {}, &base::value_type::first))
        std::ranges::sort(*this, {}, &base::value_type::first);
    if (std::ranges::adjacent_find(*this, {}, &base::value_type::first) != end())
        fail(nodes::code::invalid_record, "expected distinct map keys");
}
inline auto value::map::lower(std::string_view key) const -> std::size_t {
    std::size_t first = 0, last = size();
    const std::span fields{*this};
    while (first < last) {
        auto middle = first + (last - first) / 2;
        if (std::string_view{fields[middle].first} < key)
            first = middle + 1;
        else
            last = middle;
    }
    return first;
}
inline auto value::map::find(std::string_view key) -> base::iterator {
    auto index = lower(key);
    return index < size() && std::string_view{data()[index].first} == key ? begin() + index : end();
}
inline auto value::map::find(std::string_view key) const -> base::const_iterator {
    auto index = lower(key);
    return index < size() && std::string_view{data()[index].first} == key ? begin() + index : end();
}
inline auto value::map::operator[](std::string_view key) -> value& {
    auto index = lower(key);
    auto it = index < size() ? begin() + index : end();
    if (it == end() || it->first != key)
        it = insert(it, {std::string(key), value{}});
    return it->second;
}
inline auto value::map::emplace(std::string key, value item) -> std::pair<base::iterator, bool> {
    auto index = lower(key);
    auto it = index < size() ? begin() + index : end();
    if (it != end() && it->first == key)
        return {it, false};
    return {insert(it, {std::move(key), std::move(item)}), true};
}
inline auto value::map::operator==(const map& other) const -> bool { return static_cast<const base&>(*this) == static_cast<const base&>(other); }

inline auto strings(std::span<const std::string> input) -> value {
    value::array out;
    out.reserve(input.size());
    for (auto& s : input)
        out.emplace_back(s);
    return out;
}
inline auto string_list(const value& input) -> std::vector<std::string> {
    std::vector<std::string> out;
    out.reserve(input.list().size());
    for (auto& v : input.list())
        out.push_back(v.text());
    return out;
}
inline auto canonical_less(std::string_view a, std::string_view b) -> bool {
    auto left = static_cast<std::uint64_t>(a.size()), right = static_cast<std::uint64_t>(b.size());
    for (unsigned i = 0; i < 8; ++i) {
        auto x = (left >> (i * 8)) & 255, y = (right >> (i * 8)) & 255;
        if (x != y)
            return x < y;
    }
    return a < b;
}
inline auto canonical_set(std::vector<std::string> values) -> std::vector<std::string> {
    std::ranges::sort(values, canonical_less);
    values.erase(std::unique(values.begin(), values.end()), values.end());
    return values;
}
inline void fields(const value& v, std::initializer_list<std::string_view> names) {
    if (!std::ranges::equal(v.object(), names, {}, [](const auto& field) { return std::string_view{field.first}; }))
        fail(nodes::code::invalid_record, "expected exactly the declared record fields");
}
template <class callable_type> inline auto scan_scalars(std::string_view text, callable_type emit) -> std::uint64_t {
    std::uint64_t count = 0;
    for (std::size_t i = 0; i < text.size();) {
        auto b = static_cast<unsigned char>(text[i++]);
        char32_t cp = b;
        std::uint8_t tail = 0;
        char32_t minimum = 0;
        if (b >= 0xc2 && b <= 0xdf) {
            cp = b & 31;
            tail = 1;
            minimum = 0x80;
        } else if (b >= 0xe0 && b <= 0xef) {
            cp = b & 15;
            tail = 2;
            minimum = 0x800;
        } else if (b >= 0xf0 && b <= 0xf4) {
            cp = b & 7;
            tail = 3;
            minimum = 0x10000;
        } else if (b >= 0x80)
            fail(nodes::code::invalid_record, "expected a UTF-8 lead byte");
        for (std::uint8_t j = 0; j < tail; ++j) {
            if (i == text.size())
                fail(nodes::code::invalid_record, "expected a complete UTF-8 sequence");
            auto next = static_cast<unsigned char>(text[i++]);
            if ((next & 0xc0) != 0x80)
                fail(nodes::code::invalid_record, "expected a UTF-8 continuation byte");
            cp = (cp << 6) | (next & 63);
        }
        if (cp < minimum || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
            fail(nodes::code::invalid_record, "expected a Unicode scalar value");
        emit(cp);
        ++count;
    }
    return count;
}
inline auto scalar_count(std::string_view text) -> std::uint64_t {
    return scan_scalars(text, [](char32_t) {});
}
inline void append_scalar(std::string& out, char32_t c) {
    if (c < 0x80)
        out += static_cast<char>(c);
    else if (c < 0x800) {
        out += static_cast<char>(0xc0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 63));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xe0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 63));
        out += static_cast<char>(0x80 | (c & 63));
    } else {
        out += static_cast<char>(0xf0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 63));
        out += static_cast<char>(0x80 | ((c >> 6) & 63));
        out += static_cast<char>(0x80 | (c & 63));
    }
}

namespace codec {
inline constexpr std::size_t record_limit = 128 * 1024 * 1024;
inline constexpr std::size_t collection_limit = 1'000'000;
inline constexpr std::uint32_t nesting_limit = 64;
[[noreturn]] inline void oversized() { fail(nodes::code::resource_limit, std::format("expected a record of at most {} bytes", record_limit)); }
[[noreturn]] inline void overfull() { fail(nodes::code::resource_limit, std::format("expected a record collection of at most {} entries", collection_limit)); }
[[noreturn]] inline void overnested() { fail(nodes::code::resource_limit, std::format("expected a record nested at most {} levels deep", nesting_limit)); }
inline void integer(std::string& out, std::uint64_t n) {
    for (int i = 0; i < 8; ++i) {
        out += static_cast<char>(n & 255);
        n >>= 8;
    }
}
inline void text(std::string& out, std::string_view data) {
    if (data.size() > record_limit)
        oversized();
    for (unsigned char c : data)
        if (c >= 128) {
            (void)scalar_count(data);
            break;
        }
    out += '\5';
    integer(out, data.size());
    out.append(data);
}
inline void encode_value(std::string& out, const value& v, std::uint32_t depth) {
    if (depth > nesting_limit)
        overnested();
    if (std::holds_alternative<std::monostate>(v.data)) {
        out += '\0';
        return;
    }
    if (std::holds_alternative<bool>(v.data)) {
        const auto& p = std::get<bool>(v.data);
        out += static_cast<char>(p ? 2 : 1);
        return;
    }
    if (std::holds_alternative<std::uint64_t>(v.data)) {
        const auto& p = std::get<std::uint64_t>(v.data);
        out += '\3';
        integer(out, p);
        return;
    }
    if (std::holds_alternative<bytes>(v.data)) {
        const auto& p = std::get<bytes>(v.data);
        if (p.data.size() > record_limit)
            oversized();
        out += '\4';
        integer(out, p.data.size());
        out += p.data;
        return;
    }
    if (std::holds_alternative<std::string>(v.data)) {
        const auto& p = std::get<std::string>(v.data);
        text(out, p);
        return;
    }
    if (std::holds_alternative<value::array>(v.data)) {
        const auto& p = std::get<value::array>(v.data);
        if (p.size() > collection_limit)
            overfull();
        out += '\6';
        integer(out, p.size());
        for (auto& x : p)
            encode_value(out, x, depth + 1);
        return;
    }
    auto& m = v.object();
    out += '\7';
    integer(out, m.size());
    if (m.size() > collection_limit)
        overfull();
    std::string_view prior;
    for (auto& [k, x] : m) {
        if (k.empty() || std::ranges::any_of(k, [](unsigned char c) { return c < 0x21 || c > 0x7e; }))
            fail(nodes::code::invalid_record, "expected a map key of printable ASCII characters");
        if (!prior.empty() && k <= prior)
            fail(nodes::code::invalid_record, "expected map keys in ascending order");
        prior = k;
        text(out, k);
        encode_value(out, x, depth + 1);
    }
}
inline auto encode(const value& v) -> std::string {
    (void)v.object();
    std::string out{"DCN1"};
    encode_value(out, v, 0);
    if (out.size() > record_limit)
        oversized();
    return out;
}
struct decoder {
    std::string_view input;
    std::size_t offset = 4;
    auto take(std::size_t n) -> std::string_view {
        if (n > input.size() - offset)
            fail(nodes::code::invalid_record, "expected the record to hold every announced byte");
        auto out = input.substr(offset, n);
        offset += n;
        return out;
    }
    auto integer() -> std::uint64_t {
        return std::ranges::fold_left(take(8) | std::views::reverse, std::uint64_t{0},
                                      [](std::uint64_t sum, char byte) { return (sum << 8) | static_cast<unsigned char>(byte); });
    }
    auto read(std::uint32_t depth = 0) -> value {
        if (depth > nesting_limit)
            overnested();
        auto tag = static_cast<unsigned char>(take(1)[0]);
        if (tag == 0)
            return {};
        if (tag == 1 || tag == 2)
            return tag == 2;
        if (tag == 3)
            return integer();
        if (tag == 4 || tag == 5) {
            auto n = integer();
            auto data = std::string(take(n));
            if (tag == 4)
                return bytes{std::move(data)};
            for (unsigned char c : data)
                if (c >= 128) {
                    (void)scalar_count(data);
                    break;
                }
            return data;
        }
        if (tag != 6 && tag != 7)
            fail(nodes::code::invalid_record, "expected a known record value tag");
        auto n = integer();
        if (n > input.size() - offset)
            fail(nodes::code::invalid_record, "expected a collection length that fits in the record");
        if (n > collection_limit)
            overfull();
        if (tag == 6) {
            value::array out;
            out.reserve(n);
            for (std::uint64_t i = 0; i < n; ++i)
                out.push_back(read(depth + 1));
            return out;
        }
        value::map out;
        out.reserve(n);
        std::string_view prior;
        for (std::uint64_t i = 0; i < n; ++i) {
            auto key = read(depth + 1).text();
            if (key.empty() || (i && key <= prior) || std::ranges::any_of(key, [](unsigned char c) { return c < 0x21 || c > 0x7e; }))
                fail(nodes::code::invalid_record, "expected ascending map keys of printable ASCII characters");
            out.emplace_back(std::move(key), read(depth + 1));
            prior = out.back().first;
        }
        return out;
    }
};
inline auto decode(std::string_view input) -> value {
    if (input.size() > record_limit)
        oversized();
    if (!input.starts_with("DCN1"))
        fail(nodes::code::invalid_record, "expected a record that starts with DCN1");
    decoder d{input};
    auto out = d.read();
    (void)out.object();
    if (d.offset != input.size())
        fail(nodes::code::invalid_record, "expected the record to end after its root value");
    return out;
}
}

auto random_bytes(std::size_t n) -> std::string;
inline auto object_id(const value& object) -> std::string { return digest_of(codec::encode(object)); }
inline auto hex(std::string_view bytes) -> std::string { return content::hex_encode(util::bytes_as<unsigned char>(bytes)); }
inline auto unhex(std::string_view text) -> std::string {
    if (text.size() % 2)
        fail(nodes::code::invalid_record, "expected an even number of hex digits");
    std::string out(text.size() / 2, '\0');
    if (text.find_first_of("ABCDEF") != std::string_view::npos ||
        sodium_hex2bin(util::bytes_as<unsigned char>(out).data(), out.size(), text.data(), text.size(), nullptr, nullptr, nullptr) != 0)
        fail(nodes::code::invalid_record, "expected lowercase hex digits");
    return out;
}
}
