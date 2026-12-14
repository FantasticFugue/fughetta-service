export module bearer;
import sodium;
import std;
import content;

export namespace bearer {
inline auto hash(std::string_view token) -> std::string { return content::hash_of(token).str(); }

inline auto mint() -> std::string {
    content::initialize_sodium();
    std::array<unsigned char, 32> bytes{};
    randombytes_buf(bytes.data(), bytes.size());
    std::string out;
    out.reserve(64);
    for (unsigned char b : bytes)
        out += std::format("{:02x}", static_cast<unsigned>(b));
    sodium_memzero(bytes.data(), bytes.size());
    return out;
}

inline auto read(std::string_view value) -> std::optional<std::string_view> {
    if (value.size() <= 7 || !std::ranges::equal(value.substr(0, 7), std::string_view{"bearer "}, {},
                                                 [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }))
        return std::nullopt;
    return value.substr(7);
}
}
