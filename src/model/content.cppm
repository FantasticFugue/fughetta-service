export module content;
import sodium;
import canonical;
import std;
import utility;

export namespace content {
enum class kind : std::uint8_t { text, binary };
inline auto hex_encode(std::span<const unsigned char> bytes) -> std::string {
    std::string out(bytes.size() * 2 + 1, '\0');
    sodium_bin2hex(out.data(), out.size(), bytes.data(), bytes.size());
    out.pop_back();
    return out;
}

inline void initialize_sodium() {
    static const auto initialized = sodium_init();
    if (initialized < 0)
        throw std::runtime_error("expected libsodium to initialize");
}

inline auto hmac_sha256(std::string_view key, std::string_view text) -> std::array<unsigned char, 32> {
    initialize_sodium();
    crypto_auth_hmacsha256_state state{};
    crypto_auth_hmacsha256_init(&state, util::bytes_as<unsigned char>(key).data(), key.size());
    crypto_auth_hmacsha256_update(&state, util::bytes_as<unsigned char>(text).data(), text.size());
    std::array<unsigned char, 32> out{};
    crypto_auth_hmacsha256_final(&state, out.data());
    sodium_memzero(&state, sizeof(state));
    return out;
}

class sha256 {
public:
    using digest = std::array<std::uint8_t, 32>;
    sha256() {
        initialize_sodium();
        crypto_hash_sha256_init(&state_);
    }
    void update(std::span<const std::byte> data) {
        if (!data.empty())
            crypto_hash_sha256_update(&state_, util::bytes_as<unsigned char>(data).data(), data.size());
    }
    void update(std::string_view s) { update(std::as_bytes(std::span{s})); }
    auto finish() -> digest {
        digest out;
        crypto_hash_sha256_final(&state_, out.data());
        return out;
    }

private:
    crypto_hash_sha256_state state_{};
};

class hash {
public:
    using wire_type = std::string;
    hash() = default;
    hash(std::string_view text) : text_(text) {}
    template <std::size_t size> hash(const char (&text)[size]) : text_(std::string_view{text}) {}
    hash(std::string text) : text_(std::move(text)) {}

    auto view() const noexcept -> std::string_view { return text_; }
    operator std::string_view() const noexcept { return text_; }
    auto str() const -> const std::string& { return text_; }
    auto empty() const noexcept -> bool { return text_.empty(); }
    auto size() const noexcept -> std::size_t { return text_.size(); }
    auto data() noexcept -> char* { return text_.data(); }
    auto data() const noexcept -> const char* { return text_.data(); }
    void resize(std::size_t n) { text_.resize(n); }

    friend auto operator==(const hash&, const hash&) -> bool = default;
    auto operator<=>(const hash&) const -> std::strong_ordering = default;

private:
    std::string text_;
};

inline auto to_hex(const sha256::digest& d) -> hash { return hash{hex_encode(d)}; }

inline auto hash_of(std::span<const std::byte> data) -> hash {
    sha256 h;
    h.update(data);
    return to_hex(h.finish());
}
inline auto hash_of(std::string_view data) -> hash { return hash_of(std::as_bytes(std::span{data})); }

inline auto secure_equal(std::string_view a, std::string_view b) -> bool {
    if (a.size() != b.size())
        return false;
    if (a.empty())
        return true;
    return sodium_memcmp(a.data(), b.data(), a.size()) == 0;
}

inline auto is_hash(std::string_view h) -> bool {
    return h.size() == 64 && std::ranges::all_of(h, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

inline auto checked_path(std::string_view p) -> std::string_view {
    auto bad = [&](std::string_view why) -> std::string_view { throw std::invalid_argument(std::format("expected path '{}' to be {}", p, why)); };
    if (p.empty())
        return bad("non-empty");
    if (p.front() == '/' || p.find('\\') != std::string_view::npos)
        return bad("relative and '/' separated");
    for (auto part : std::views::split(p, '/')) {
        std::string_view s{part.begin(), part.end()};
        if (s.empty() || s == "." || s == "..")
            return bad("free of empty, '.' and '..' segments");
    }
    if (std::ranges::any_of(p, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; }))
        return bad("free of control characters");
    return p;
}

inline auto checked_name(std::string_view n) -> std::string_view {
    checked_path(n);
    if (n.find('/') != std::string_view::npos)
        throw std::invalid_argument(std::format("expected name '{}' to be one path segment", n));
    return n;
}

namespace detail {
constexpr auto match_segment(std::string_view p, std::string_view s) -> bool {
    std::size_t pi = 0, si = 0, star = std::string_view::npos, mark = 0;
    while (si < s.size())
        if (pi < p.size() && (p[pi] == '?' || p[pi] == s[si])) {
            ++pi;
            ++si;
        } else if (pi < p.size() && p[pi] == '*') {
            star = pi++;
            mark = si;
        } else if (star != std::string_view::npos) {
            pi = star + 1;
            si = ++mark;
        } else
            return false;
    while (pi < p.size() && p[pi] == '*')
        ++pi;
    return pi == p.size();
}

constexpr auto split(std::string_view path) -> std::vector<std::string_view> {
    std::vector<std::string_view> out;
    for (auto part : std::views::split(path, '/'))
        out.emplace_back(part.begin(), part.end());
    return out;
}

constexpr auto match_segments(std::span<const std::string_view> p, std::span<const std::string_view> s) -> bool {
    std::size_t pattern = 0, segment = 0, star = std::string_view::npos, mark = 0;
    while (segment < s.size())
        if (pattern < p.size() && p[pattern] == "**") {
            star = pattern++;
            mark = segment;
        } else if (pattern < p.size() && match_segment(p[pattern], s[segment])) {
            ++pattern;
            ++segment;
        } else if (star != std::string_view::npos) {
            pattern = star + 1;
            segment = ++mark;
        } else
            return false;
    while (pattern < p.size() && p[pattern] == "**")
        ++pattern;
    return pattern == p.size();
}
}

constexpr auto glob(std::string_view pattern, std::string_view path) -> bool {
    auto p = detail::split(pattern);
    auto s = detail::split(path);
    return detail::match_segments(p, s);
}

constexpr auto ignored(std::string_view pattern, std::string_view path) -> bool {
    bool dir_only = pattern.ends_with('/');
    if (dir_only)
        pattern.remove_suffix(1);
    bool anchored = pattern.starts_with('/');
    if (anchored)
        pattern.remove_prefix(1);
    if (pattern.empty())
        return false;
    auto segs = detail::split(path);
    if (segs.empty())
        return false;
    if (!anchored && pattern.find('/') == std::string_view::npos) {
        auto upto = dir_only ? segs.size() - 1 : segs.size();
        return std::ranges::any_of(std::span{segs}.first(upto), [&](std::string_view segment) { return detail::match_segment(pattern, segment); });
    }
    auto pats = detail::split(pattern);
    auto upto = dir_only ? segs.size() - 1 : segs.size();
    return std::ranges::any_of(std::views::iota(std::size_t{1}, upto + 1),
                               [&](std::size_t length) { return detail::match_segments(pats, std::span{segs}.first(length)); });
}

inline auto ignored(std::span<const std::string> patterns, std::string_view path) -> bool {
    return std::ranges::any_of(patterns, [&](const std::string& p) { return ignored(p, path); });
}

template <class element_type> class ref {
public:
    using wire_type = std::string;
    ref() = default;
    explicit ref(hash digest) : digest_(std::move(digest)) {}
    explicit ref(std::string digest) : digest_(std::move(digest)) {}

    auto blob() const noexcept -> const hash& { return digest_; }
    auto view() const noexcept -> std::string_view { return digest_.view(); }
    operator std::string_view() const noexcept { return digest_.view(); }
    auto empty() const noexcept -> bool { return digest_.empty(); }

    friend auto operator==(const ref&, const ref&) -> bool = default;
    auto operator<=>(const ref&) const -> std::strong_ordering = default;

private:
    hash digest_;
};

template <class element_type> auto representative(const element_type& value) -> std::string {
    if constexpr (requires {
                      { value.representative() } -> std::convertible_to<std::string>;
                  })
        return value.representative();
    else if constexpr (std::convertible_to<const element_type&, std::string_view> && !requires { typename element_type::wire_type; })
        return std::string{std::string_view{value}};
    else
        return canonical::write(value);
}

template <class element_type> auto refer(const element_type& value) -> ref<element_type> { return ref<element_type>{hash_of(representative(value))}; }
}

template <> struct std::formatter<content::hash, char> : std::formatter<std::string_view, char> {
    template <class format_context_type> auto format(const content::hash& h, format_context_type& ctx) const {
        return std::formatter<std::string_view, char>::format(h.view(), ctx);
    }
};

template <> struct std::hash<content::hash> {
    auto operator()(const content::hash& h) const noexcept -> std::size_t { return std::hash<std::string_view>{}(h.view()); }
};

template <class element_type> struct std::formatter<content::ref<element_type>, char> : std::formatter<std::string_view, char> {
    template <class format_context_type> auto format(const content::ref<element_type>& r, format_context_type& ctx) const {
        return std::formatter<std::string_view, char>::format(r.view(), ctx);
    }
};

template <class element_type> struct std::hash<content::ref<element_type>> {
    auto operator()(const content::ref<element_type>& r) const noexcept -> std::size_t { return std::hash<std::string_view>{}(r.view()); }
};
