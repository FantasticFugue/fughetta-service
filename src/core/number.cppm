export module number;

import std;

namespace util::detail {
template <class element_type, class... options_type> auto parse_chars(std::string_view text, options_type... options) -> std::optional<element_type> {
    if (text.empty())
        return std::nullopt;
    element_type value{};
    const auto last = text.data() + text.size();
    const auto [end, error] = std::from_chars(text.data(), last, value, options...);
    if (end == last && !std::make_error_code(error))
        return value;
    return std::nullopt;
}
}

export namespace util {
template <std::integral element_type> auto parse_number(std::string_view text, std::int32_t base = 10) -> std::optional<element_type> {
    if (base < 2 || base > 36)
        return std::nullopt;
    using value_type = std::remove_cv_t<element_type>;
    if constexpr (std::same_as<value_type, bool>) {
        const auto value = detail::parse_chars<std::uint32_t>(text, base);
        if (value && *value <= 1)
            return *value != 0;
        return std::nullopt;
    } else {
        using integer_type = std::conditional_t<std::is_signed_v<value_type>, std::make_signed_t<value_type>, std::make_unsigned_t<value_type>>;
        return detail::parse_chars<integer_type>(text, base);
    }
}

template <std::floating_point element_type> auto parse_number(std::string_view text) -> std::optional<element_type> {
    return detail::parse_chars<element_type>(text);
}
}
