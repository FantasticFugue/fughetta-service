export module meta;
import std;

export namespace meta {
template <std::size_t extent> struct fixed_string {
    char chars[extent]{};

    consteval fixed_string(const char (&s)[extent]) { std::ranges::copy(s, chars); }

    constexpr auto view() const noexcept -> std::string_view { return {chars, extent - 1}; }
    constexpr operator std::string_view() const noexcept { return view(); }

    template <std::size_t width> constexpr auto operator==(const fixed_string<width>& o) const noexcept -> bool { return view() == o.view(); }
};

constexpr auto fnv1a(std::string_view s) noexcept -> std::uint32_t {
    std::uint32_t h = 2166136261u;
    for (char c : s) {
        h ^= static_cast<std::uint8_t>(c);
        h *= 16777619u;
    }
    return h;
}

template <class... element_type> struct list {
    static constexpr std::size_t size = sizeof...(element_type);
};

template <class element_type, std::size_t extent> constexpr auto distinct(const std::array<element_type, extent>& values) -> bool {
    for (const auto& [position, value] : std::views::enumerate(values))
        if (std::ranges::contains(values | std::views::drop(position + 1), value))
            return false;
    return true;
}

template <class operand_type, class... element_type> inline constexpr std::size_t count = (std::size_t{std::same_as<operand_type, element_type>} + ... + 0);

template <class... element_type> inline constexpr bool unique = ((count<element_type, element_type...> == 1) && ...);

template <template <class> class predicate, class type_list> struct find;
template <template <class> class predicate, class first_type, class... remaining> struct find<predicate, list<first_type, remaining...>> {
    using type = std::conditional_t<predicate<first_type>::value, first_type, typename find<predicate, list<remaining...>>::type>;
};
template <template <class> class predicate> struct find<predicate, list<>> {
    using type = void;
};
template <template <class> class predicate, class type_list> using find_t = typename find<predicate, type_list>::type;

template <auto enumerator> consteval auto enum_name() -> std::string_view {
    constexpr std::string_view signature = __PRETTY_FUNCTION__;
    constexpr auto begin = signature.rfind(" = ") + 3;
    constexpr auto value = signature.substr(begin, signature.rfind(']') - begin);
    if constexpr (value.contains('('))
        return {};
    else
        return value.substr(value.rfind("::") + 2);
}
template <class enum_type, std::size_t... position_index> consteval auto enumerators(std::index_sequence<position_index...>) {
    return std::array{enum_name<static_cast<enum_type>(position_index)>()...};
}
template <class enum_type>
    requires std::is_enum_v<enum_type>
inline constexpr auto enum_names = enumerators<enum_type>(std::make_index_sequence<32>{});
template <class enum_type>
    requires std::is_enum_v<enum_type>
constexpr auto name(enum_type item) -> std::string_view {
    const auto index = static_cast<std::size_t>(item);
    if (index >= enum_names<enum_type>.size() || enum_names<enum_type>[index].empty())
        throw std::invalid_argument("expected a declared enumerator");
    return enum_names<enum_type>[index];
}
template <class enum_type>
    requires std::is_enum_v<enum_type>
constexpr auto parse(std::string_view text) -> std::optional<enum_type> {
    const auto match = std::ranges::find(enum_names<enum_type>, text);
    if (text.empty() || match == enum_names<enum_type>.end())
        return std::nullopt;
    return static_cast<enum_type>(match - enum_names<enum_type>.begin());
}
}
