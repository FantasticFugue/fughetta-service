export module canonical;
import std;
import fields;
import meta;

namespace canonical::detail {
template <class data_type> using bare = std::remove_cvref_t<data_type>;
template <class data_type>
concept annotation = requires(const data_type& value) {
    typename data_type::underlying_type;
    value.get();
};
template <class data_type>
concept literal = requires(const data_type& value) {
    data_type::names;
    value.view();
};
template <class data_type>
concept tagged = requires(const data_type& value) {
    data_type::discriminator;
    typename data_type::alternatives;
    value.variant();
};
template <class data_type>
concept text = std::convertible_to<const data_type&, std::string_view>;
template <class data_type>
concept wired = requires { typename data_type::wire_type; };
template <class data_type>
concept mapping = requires {
    typename data_type::key_type;
    typename data_type::mapped_type;
};
template <class data_type>
concept unordered = requires { typename data_type::hasher; };
template <class data_type>
concept tuple = requires { std::tuple_size<data_type>::value; };
template <class data_type>
concept sequence = std::ranges::range<data_type> && !text<data_type> && !mapping<data_type> && !tuple<data_type>;
template <class data_type> inline constexpr bool optional = false;
template <class data_type> inline constexpr bool optional<std::optional<data_type>> = true;
template <class data_type> inline constexpr bool variant = false;
template <class... data_type> inline constexpr bool variant<std::variant<data_type...>> = true;
template <class data_type> inline constexpr bool pointer = false;
template <class data_type, class deleter_type> inline constexpr bool pointer<std::unique_ptr<data_type, deleter_type>> = true;
template <class data_type> inline constexpr bool pointer<std::shared_ptr<data_type>> = true;
template <class data_type> inline constexpr bool empty = std::same_as<data_type, std::monostate> || std::same_as<data_type, std::nullptr_t>;

template <class record_type, class callable_type> constexpr void fields(record_type& item, callable_type&& visit) {
    meta::for_each_member(item, [&]<std::size_t position_index>(auto& field) {
        using field_type = bare<decltype(field)>;
        if constexpr (requires { field_type::flattened; })
            fields(field.get(), visit);
        else if constexpr (!requires { field_type::skipped; })
            visit(field);
    });
}

inline void natural(std::string& out, std::uint64_t number) {
    for (; number >= 0x80; number >>= 7)
        out.push_back(static_cast<char>(number | 0x80));
    out.push_back(static_cast<char>(number));
}

template <std::integral data_type> constexpr auto folded(data_type number) -> std::uint64_t {
    if constexpr (std::signed_integral<data_type>) {
        const auto wide = static_cast<std::int64_t>(number);
        return (static_cast<std::uint64_t>(wide) << 1) ^ static_cast<std::uint64_t>(wide >> 63);
    } else
        return static_cast<std::uint64_t>(number);
}

template <std::integral data_type> constexpr auto unfolded(std::uint64_t number) -> data_type {
    if constexpr (std::signed_integral<data_type>)
        return static_cast<data_type>(static_cast<std::int64_t>(number >> 1) ^ -static_cast<std::int64_t>(number & 1));
    else
        return static_cast<data_type>(number);
}

inline void spell(std::string& out, std::string_view bytes) {
    natural(out, bytes.size());
    out.append(bytes);
}

template <class container_type> auto ordered(const container_type& items) {
    using element_type = std::ranges::range_value_t<container_type>;
    std::vector<std::reference_wrapper<const element_type>> order{items.begin(), items.end()};
    if constexpr (mapping<container_type>)
        std::ranges::sort(order, {}, [](const element_type& entry) -> const auto& { return entry.first; });
    else
        std::ranges::sort(order, {}, [](const element_type& entry) -> const auto& { return entry; });
    return order;
}

template <class data_type> void encode(std::string& out, const data_type& item) {
    if constexpr (annotation<data_type>)
        encode(out, item.get());
    else if constexpr (empty<data_type>)
        return;
    else if constexpr (std::same_as<data_type, bool>)
        out.push_back(item ? '\1' : '\0');
    else if constexpr (std::integral<data_type>)
        natural(out, folded(item));
    else if constexpr (std::floating_point<data_type>) {
        auto bits = std::bit_cast<std::uint64_t>(static_cast<double>(item));
        for (auto remaining = 8; remaining > 0; --remaining, bits >>= 8)
            out.push_back(static_cast<char>(bits));
    } else if constexpr (std::is_enum_v<data_type>)
        natural(out, folded(std::to_underlying(item)));
    else if constexpr (std::same_as<data_type, std::filesystem::path>)
        spell(out, item.generic_string());
    else if constexpr (literal<data_type>)
        spell(out, item.view());
    else if constexpr (text<data_type>)
        spell(out, std::string_view{item});
    else if constexpr (wired<data_type>)
        encode(out, static_cast<typename data_type::wire_type>(item));
    else if constexpr (optional<data_type> || pointer<data_type>) {
        out.push_back(item ? '\1' : '\0');
        if (item)
            encode(out, *item);
    } else if constexpr (tagged<data_type>)
        encode(out, item.variant());
    else if constexpr (variant<data_type>) {
        natural(out, item.index());
        std::visit([&](const auto& choice) { encode(out, choice); }, item);
    } else if constexpr (mapping<data_type>) {
        natural(out, item.size());
        const auto entry = [&](const auto& pair) {
            encode(out, pair.first);
            encode(out, pair.second);
        };
        if constexpr (unordered<data_type>)
            std::ranges::for_each(ordered(item), entry);
        else
            std::ranges::for_each(item, entry);
    } else if constexpr (tuple<data_type>)
        std::apply([&](const auto&... element) { (encode(out, element), ...); }, item);
    else if constexpr (sequence<data_type>) {
        using element_type = std::ranges::range_value_t<data_type>;
        natural(out, static_cast<std::uint64_t>(std::ranges::distance(item)));
        if constexpr (unordered<data_type>)
            for (const element_type& element : ordered(item))
                encode(out, element);
        else
            for (auto&& element : item)
                encode(out, static_cast<const element_type&>(element));
    } else
        fields(item, [&](const auto& field) { encode(out, field); });
}

struct cursor {
    std::string_view rest;

    auto natural() -> std::optional<std::uint64_t> {
        std::uint64_t number = 0;
        for (auto shift = 0; shift < 64 && !rest.empty(); shift += 7) {
            const auto byte = static_cast<std::uint8_t>(rest.front());
            rest.remove_prefix(1);
            number |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
            if (byte < 0x80)
                return number;
        }
        return {};
    }
    auto take(std::uint64_t size) -> std::optional<std::string_view> {
        if (size > rest.size())
            return {};
        const auto bytes = rest.substr(0, size);
        rest.remove_prefix(size);
        return bytes;
    }
    auto spelled() -> std::optional<std::string_view> {
        const auto size = natural();
        return size ? take(*size) : std::nullopt;
    }
    auto flag() -> std::optional<bool> {
        const auto byte = take(1);
        if (!byte || static_cast<std::uint8_t>(byte->front()) > 1)
            return {};
        return byte->front() != '\0';
    }
};

template <class data_type> auto decode(cursor& in, data_type& out) -> bool;

template <class data_type, std::size_t... position_index>
auto choose(cursor& in, data_type& out, std::size_t index, std::index_sequence<position_index...>) -> bool {
    return ((index == position_index && decode(in, out.template emplace<position_index>())) || ...);
}

template <class data_type> auto decode(cursor& in, data_type& out) -> bool {
    if constexpr (annotation<data_type>) {
        typename data_type::underlying_type inner{};
        if (!decode(in, inner))
            return false;
        out = data_type{std::move(inner)};
        return true;
    } else if constexpr (empty<data_type>)
        return true;
    else if constexpr (std::same_as<data_type, bool>) {
        const auto flag = in.flag();
        out = flag.value_or(false);
        return flag.has_value();
    } else if constexpr (std::integral<data_type>) {
        const auto number = in.natural();
        out = unfolded<data_type>(number.value_or(0));
        return number.has_value();
    } else if constexpr (std::floating_point<data_type>) {
        const auto bytes = in.take(8);
        if (!bytes)
            return false;
        std::uint64_t bits = 0;
        for (const auto byte : *bytes | std::views::reverse)
            bits = bits << 8 | static_cast<std::uint8_t>(byte);
        out = static_cast<data_type>(std::bit_cast<double>(bits));
        return true;
    } else if constexpr (std::is_enum_v<data_type>) {
        const auto number = in.natural();
        out = static_cast<data_type>(unfolded<std::underlying_type_t<data_type>>(number.value_or(0)));
        return number.has_value();
    } else if constexpr (literal<data_type>) {
        const auto bytes = in.spelled();
        const auto known = bytes ? data_type::from_name(*bytes) : std::nullopt;
        if (known)
            out = *known;
        return known.has_value();
    } else if constexpr (std::same_as<data_type, std::filesystem::path> || std::same_as<data_type, std::string>) {
        const auto bytes = in.spelled();
        if (bytes)
            out = data_type{std::string{*bytes}};
        return bytes.has_value();
    } else if constexpr (wired<data_type>) {
        typename data_type::wire_type wire{};
        if (!decode(in, wire))
            return false;
        out = data_type{std::move(wire)};
        return true;
    } else if constexpr (text<data_type>) {
        static_assert(std::constructible_from<data_type, std::string>, "a canonical text value must own its bytes");
        const auto bytes = in.spelled();
        if (bytes)
            out = data_type{std::string{*bytes}};
        return bytes.has_value();
    } else if constexpr (optional<data_type>) {
        const auto present = in.flag();
        if (!present)
            return false;
        out.reset();
        return !*present || decode(in, out.emplace());
    } else if constexpr (pointer<data_type>) {
        const auto present = in.flag();
        if (!present)
            return false;
        out.reset();
        if (!*present)
            return true;
        using element_type = std::remove_const_t<typename data_type::element_type>;
        auto made = std::make_unique<element_type>();
        if (!decode(in, *made))
            return false;
        out = data_type{std::move(made)};
        return true;
    } else if constexpr (tagged<data_type>)
        return decode(in, out.variant());
    else if constexpr (variant<data_type>) {
        const auto index = in.natural();
        return index && choose(in, out, *index, std::make_index_sequence<std::variant_size_v<data_type>>{});
    } else if constexpr (mapping<data_type>) {
        const auto count = in.natural();
        if (!count)
            return false;
        out.clear();
        for (std::uint64_t position = 0; position < *count; ++position) {
            typename data_type::key_type key{};
            typename data_type::mapped_type value{};
            if (!decode(in, key) || !decode(in, value))
                return false;
            out.emplace(std::move(key), std::move(value));
        }
        return true;
    } else if constexpr (tuple<data_type>)
        return std::apply([&](auto&... element) { return (decode(in, element) && ...); }, out);
    else if constexpr (sequence<data_type>) {
        const auto count = in.natural();
        if (!count)
            return false;
        out.clear();
        for (std::uint64_t position = 0; position < *count; ++position) {
            std::ranges::range_value_t<data_type> element{};
            if (!decode(in, element))
                return false;
            if constexpr (requires { out.push_back(std::move(element)); })
                out.push_back(std::move(element));
            else
                out.insert(std::move(element));
        }
        return true;
    } else {
        bool valid = true;
        fields(out, [&](auto& field) { valid = valid && decode(in, field); });
        return valid;
    }
}
}

export namespace canonical {
template <class data_type> void append(std::string& out, const data_type& item) { detail::encode(out, item); }

template <class data_type> auto write(const data_type& item) -> std::string {
    std::string out;
    detail::encode(out, item);
    return out;
}

template <class data_type> auto read(std::string_view bytes) -> std::optional<data_type> {
    detail::cursor in{bytes};
    std::optional<data_type> out{std::in_place};
    if (!detail::decode(in, *out) || !in.rest.empty())
        out.reset();
    return out;
}
}
