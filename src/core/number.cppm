export module number;

import std;

namespace util::detail {
template <class T, class... Options> auto parse_chars(std::string_view text, Options... options) -> std::optional<T> {
    if (text.empty())
        return std::nullopt;
    T value{};
    const auto last = text.data() + text.size();
    const auto [end, error] = std::from_chars(text.data(), last, value, options...);
    if (end == last && !std::make_error_code(error))
        return value;
    return std::nullopt;
}
} // namespace util::detail

export namespace util {
template <std::integral T> auto parse_number(std::string_view text, int base = 10) -> std::optional<T> {
    if (base < 2 || base > 36)
        return std::nullopt;
    using value_type = std::remove_cv_t<T>;
    if constexpr (std::same_as<value_type, bool>) {
        const auto value = detail::parse_chars<unsigned>(text, base);
        if (value && *value <= 1)
            return *value != 0;
        return std::nullopt;
    } else {
        using integer_type = std::conditional_t<std::is_signed_v<value_type>, std::make_signed_t<value_type>, std::make_unsigned_t<value_type>>;
        return detail::parse_chars<integer_type>(text, base);
    }
}

template <std::floating_point T> auto parse_number(std::string_view text) -> std::optional<T> { return detail::parse_chars<T>(text); }
} // namespace util
