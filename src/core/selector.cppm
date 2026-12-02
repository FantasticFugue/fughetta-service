export module selector;
import std;
import number;
import mnemonic;

// The contributions a version tool acts on. There are three forms: revisions (@12 or @8..@12), a handle name, or a direction name.
// Handle names are three listed words joined by hyphens (see mnemonic), and a direction may not be named that way. So a name
// that reads as three listed words always means the handle, and any other name means the direction.
export namespace selector {
struct revisions {
    std::uint64_t first = 0, last = 0;
    friend auto operator==(const revisions&, const revisions&) -> bool = default;
};
struct handle {
    std::string name;
    friend auto operator==(const handle&, const handle&) -> bool = default;
};
struct direction {
    std::string name;
    friend auto operator==(const direction&, const direction&) -> bool = default;
};
using parsed = std::variant<revisions, handle, direction>;

inline constexpr std::size_t direction_limit = 64;

// Why a name cannot be given to a new direction; nothing when it can.
inline auto direction_refusal(std::string_view name) -> std::optional<std::string_view> {
    const auto plain = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.'; };
    if (name.empty() || name.size() > direction_limit || name == "main" || name.starts_with('@') || name.starts_with('#') || !std::ranges::all_of(name, plain))
        return "A direction name is 1 through 64 letters, digits, '-', '_' or '.', and not main.";
    if (mnemonic::seed(name))
        return "Three listed words joined by hyphens name a handle; choose another direction name.";
    return std::nullopt;
}

namespace detail {
inline auto revision(std::string_view label) -> std::uint64_t {
    if (!label.starts_with('@'))
        throw std::invalid_argument("A revision range runs from @N to @M, such as @8..@12.");
    const auto number = util::parse_number<std::uint64_t>(label.substr(1));
    if (!number || !*number || *number > std::numeric_limits<std::int64_t>::max())
        throw std::invalid_argument("A revision is @ and a positive number, such as @12.");
    return *number;
}
} // namespace detail

// Reads a selection, throwing std::invalid_argument with a sentence for the caller when it is malformed.
inline auto parse(std::string_view text) -> parsed {
    if (text.empty())
        throw std::invalid_argument("Select contributions with @N, @a..@b, a direction name or a handle name.");
    if (text.starts_with('@')) {
        const auto dots = text.find("..");
        const auto first = detail::revision(text.substr(0, dots));
        const auto last = dots == std::string_view::npos ? first : detail::revision(text.substr(dots + 2));
        if (last < first)
            throw std::invalid_argument("The last revision of a range must follow the first.");
        return revisions{first, last};
    }
    if (mnemonic::seed(text))
        return handle{std::string{text}};
    if (const auto refusal = direction_refusal(text))
        throw std::invalid_argument(std::string{*refusal});
    return direction{std::string{text}};
}
} // namespace selector
