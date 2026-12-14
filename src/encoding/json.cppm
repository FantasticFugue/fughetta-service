export module json;
import yyjson;
import httpant.memory;
import std;
import fields;
import meta;
export import :value;

namespace json::detail {
constexpr std::string_view object_expected = "expected a JSON object";
constexpr std::string_view array_expected = "expected a JSON array";
inline auto mismatched_scalar() -> std::unexpected<json::error> { return json::unexpected("expected a JSON scalar of the requested type"); }
inline auto stray_field(std::string_view name) -> std::unexpected<json::error> { return json::unexpected("expected no JSON field " + std::string{name}); }
template <class data_type> using bare = std::remove_cvref_t<data_type>;
template <class data_type>
concept annotation = requires(const data_type& value) {
    typename data_type::underlying_type;
    value.get();
};
template <class data_type>
concept is_literal = requires(const data_type& value) {
    data_type::names;
    value.view();
};
template <class data_type>
concept is_tagged = requires(const data_type& value) {
    data_type::discriminator;
    typename data_type::alternatives;
    value.variant();
};
template <class data_type> inline constexpr bool several = false;
template <class data_type> inline constexpr bool several<json::some<data_type>> = true;
template <class data_type>
concept mapping = requires {
    typename data_type::key_type;
    typename data_type::mapped_type;
};
template <class data_type>
concept tuple = requires { std::tuple_size<data_type>::value; };
template <class data_type>
concept sequence = std::ranges::range<data_type> && !std::convertible_to<const data_type&, std::string_view> && !mapping<data_type> && !tuple<data_type>;
template <class data_type> inline constexpr bool optional = false;
template <class data_type> inline constexpr bool optional<std::optional<data_type>> = true;
template <class data_type> inline constexpr bool variant = false;
template <class... data_type> inline constexpr bool variant<std::variant<data_type...>> = true;
template <class data_type> inline constexpr bool skipped = requires { data_type::skipped; };
template <class data_type> inline constexpr bool flattened = requires { data_type::flattened; };
template <class data_type> inline constexpr bool unique = false;
template <class data_type, class descriptor_type> inline constexpr bool unique<std::unique_ptr<data_type, descriptor_type>> = true;
template <class data_type> inline constexpr bool shared = false;
template <class data_type> inline constexpr bool shared<std::shared_ptr<data_type>> = true;
template <class data_type> inline constexpr bool nullable = optional<data_type> || unique<data_type> || shared<data_type>;
template <class data_type> consteval auto required() -> bool {
    if constexpr (annotation<data_type>)
        return required<typename data_type::underlying_type>();
    else
        return !nullable<data_type>;
}
template <class data_type> auto present(const data_type& item) -> bool {
    if constexpr (annotation<data_type>)
        return present(item.get());
    else if constexpr (nullable<data_type>)
        return static_cast<bool>(item);
    else
        return true;
}

template <class... options_type> struct policy {
    static constexpr bool defaults = (std::same_as<options_type, json::defaults> || ...);
    static constexpr bool strict = (std::same_as<options_type, json::strict> || ...);
    static constexpr bool camel = (std::same_as<options_type, camel_case> || ...);
    static constexpr bool compact = (std::same_as<options_type, json::compact> || ...);
};

template <std::size_t extent> struct field_key {
    std::array<char, extent> bytes{};
    std::size_t length{};
    constexpr auto view() const -> std::string_view { return {bytes.data(), length}; }
    constexpr operator std::string_view() const { return view(); }
};

template <class record_type, std::size_t position_index, class member_type, class policy_type> consteval auto key() {
    constexpr auto name = [] {
        if constexpr (requires { member_type::name.view(); })
            return member_type::name.view();
        else
            return meta::member_name<record_type, position_index>();
    }();
    field_key<name.size()> out;
    bool upper = false;
    for (const auto ch : name) {
        if (policy_type::camel && ch == '_') {
            upper = true;
            continue;
        }
        out.bytes[out.length++] = upper && ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch;
        upper = false;
    }
    return out;
}

template <class policy_type, class record_type, class callable_type> constexpr void fields(record_type& item, callable_type&& f) {
    meta::for_each_member(item, [&]<std::size_t position_index>(auto& field) {
        using field_type = bare<decltype(field)>;
        if constexpr (flattened<field_type>)
            fields<policy_type>(field.get(), f);
        else if constexpr (!skipped<field_type>) {
            static constexpr auto name = key<bare<record_type>, position_index, field_type, policy_type>();
            f(name, field);
        }
    });
}

struct document_deleter {
    void operator()(yyjson_doc* doc) const;
};
void document_deleter::operator()(yyjson_doc* doc) const { yyjson_doc_free(doc); }
using document_ptr = std::unique_ptr<yyjson_doc, document_deleter>;

struct parser {
    alignas(std::max_align_t) std::array<std::byte, 4096> storage;
    http::memory::block block;
    std::pmr::monotonic_buffer_resource arena;

    explicit parser(std::size_t size)
        : block(reserve(size)), arena(block ? block.bytes().data() : storage.data(), block ? block.bytes().size() : storage.size()) {}

    static auto reserve(std::size_t size) -> http::memory::block {
        if (size <= 1024)
            return {};
        if (size <= 16 * 1024)
            return http::memory::block_pool<16384, 1024>::acquire();
        return {};
    }

    static auto allocate(void* context, std::size_t size) noexcept -> void* {
        try {
            return static_cast<std::pmr::monotonic_buffer_resource*>(context)->allocate(size);
        } catch (...) {
            return nullptr;
        }
    }

    static auto reallocate(void* context, void* ptr, std::size_t previous, std::size_t size) noexcept -> void* {
        auto* next = allocate(context, size);
        if (next && ptr)
            std::memcpy(next, ptr, std::min(previous, size));
        return next;
    }

    auto parse(std::string_view text, bool insitu, yyjson_read_err* error = nullptr) -> document_ptr {
        const yyjson_alc allocator{allocate, reallocate, [](void*, void*) noexcept {}, &arena};
        const auto flags = yyjson::read_bignum_as_raw | (insitu ? yyjson::read_insitu : 0);
        return document_ptr{yyjson_read_opts(const_cast<char*>(text.data()), text.size(), flags, &allocator, error)};
    }
};

auto string_of(const yyjson_val* item) -> std::string_view { return {yyjson_get_str(item), yyjson_get_len(item)}; }

auto signed_integer(const yyjson_val* item) -> std::optional<std::int64_t> {
    if (yyjson_is_sint(item))
        return yyjson_get_sint(item);
    if (yyjson_is_uint(item) && std::in_range<std::int64_t>(yyjson_get_uint(item)))
        return static_cast<std::int64_t>(yyjson_get_uint(item));
    return {};
}

struct dom_input {
    yyjson_val* item;
    auto null() const -> bool;
    auto is_array() const -> bool { return yyjson_is_arr(item); }
    template <class data_type> auto scalar() const -> result<data_type> {
        if constexpr (std::same_as<data_type, std::string> || std::same_as<data_type, std::string_view>) {
            if (const auto text = string())
                return data_type{*text};
        } else if constexpr (std::same_as<data_type, bool>) {
            if (const auto flag = boolean())
                return *flag;
        } else if constexpr (std::floating_point<data_type>) {
            if (const auto value = number())
                return static_cast<data_type>(*value);
        } else if constexpr (std::unsigned_integral<data_type>) {
            if (const auto value = unsigned_integer(); value && std::in_range<data_type>(*value))
                return static_cast<data_type>(*value);
        } else {
            if (auto number = signed_integer(item); number && std::in_range<data_type>(*number))
                return static_cast<data_type>(*number);
        }
        return mismatched_scalar();
    }
    auto at(std::string_view key) const -> std::optional<dom_input>;
    template <class callable_type> auto object(callable_type&& f) const -> result<void> {
        yyjson_obj_iter iter;
        if (!begin(iter))
            return json::unexpected(std::string{object_expected});
        std::string_view name;
        while (auto* child = next(iter, name))
            if (auto status = f(name, dom_input{child}); !status)
                return status;
        return {};
    }
    template <class callable_type> auto array(callable_type&& f) const -> result<void> {
        yyjson_arr_iter iter;
        std::size_t size = 0;
        if (!begin(iter, size))
            return json::unexpected(std::string{array_expected});
        return f(size, [&](auto&& visit) -> result<void> {
            while (auto* child = next(iter))
                if (auto status = visit(dom_input{child}); !status)
                    return status;
            return {};
        });
    }
    auto dynamic() const -> result<value>;

private:
    auto string() const -> std::optional<std::string_view>;
    auto boolean() const -> std::optional<bool>;
    auto number() const -> std::optional<double>;
    auto unsigned_integer() const -> std::optional<std::uint64_t>;
    auto begin(yyjson_obj_iter& iter) const -> bool;
    auto begin(yyjson_arr_iter& iter, std::size_t& size) const -> bool;
    static auto next(yyjson_obj_iter& iter, std::string_view& name) -> yyjson_val*;
    static auto next(yyjson_arr_iter& iter) -> yyjson_val*;
};

auto dom_input::null() const -> bool { return yyjson_is_null(item); }
auto dom_input::string() const -> std::optional<std::string_view> {
    if (yyjson_is_str(item))
        return string_of(item);
    return {};
}
auto dom_input::boolean() const -> std::optional<bool> {
    if (yyjson_is_bool(item))
        return yyjson_get_bool(item);
    return {};
}
auto dom_input::number() const -> std::optional<double> {
    if (yyjson_is_num(item))
        return yyjson_get_num(item);
    return {};
}
auto dom_input::unsigned_integer() const -> std::optional<std::uint64_t> {
    if (yyjson_is_uint(item))
        return yyjson_get_uint(item);
    if (yyjson_is_sint(item)) {
        const auto value = yyjson_get_sint(item);
        if (value >= 0)
            return static_cast<std::uint64_t>(value);
    }
    return {};
}
auto dom_input::at(std::string_view key) const -> std::optional<dom_input> {
    if (auto* child = yyjson_obj_getn(item, key.data(), key.size()))
        return dom_input{child};
    return {};
}
auto dom_input::begin(yyjson_obj_iter& iter) const -> bool { return yyjson_obj_iter_init(item, &iter); }
auto dom_input::begin(yyjson_arr_iter& iter, std::size_t& size) const -> bool {
    if (!yyjson_arr_iter_init(item, &iter))
        return false;
    size = yyjson_arr_size(item);
    return true;
}
auto dom_input::next(yyjson_obj_iter& iter, std::string_view& name) -> yyjson_val* {
    if (auto* key = yyjson_obj_iter_next(&iter)) {
        name = string_of(key);
        return yyjson_obj_iter_get_val(key);
    }
    return nullptr;
}
auto dom_input::next(yyjson_arr_iter& iter) -> yyjson_val* { return yyjson_arr_iter_next(&iter); }

auto dom_input::dynamic() const -> result<value> {
    switch (yyjson_get_type(item)) {
    case yyjson::type_null:
        return value{};
    case yyjson::type_bool:
        return value{yyjson_get_bool(item)};
    case yyjson::type_num:
        if (yyjson_is_real(item))
            return value{yyjson_get_real(item)};
        if (auto number = signed_integer(item))
            return *number;
        return value{yyjson_get_uint(item)};
    case yyjson::type_str:
        return value{std::string{string_of(item)}};
    case yyjson::type_raw:
        return json::unexpected("expected a JSON number within the supported range");
    case yyjson::type_arr: {
        json::array out;
        auto status = array([&](auto size, auto visit) {
            out.reserve(size);
            return visit([&](auto child) -> result<void> {
                auto decoded = child.dynamic();
                if (!decoded)
                    return std::unexpected(std::move(decoded.error()));
                out.push_back(std::move(*decoded));
                return {};
            });
        });
        if (!status)
            return std::unexpected(std::move(status.error()));
        return value{std::move(out)};
    }
    case yyjson::type_obj: {
        json::object out;
        auto status = object([&](auto name, auto child) -> result<void> {
            auto decoded = child.dynamic();
            if (!decoded)
                return std::unexpected(std::move(decoded.error()));
            out.insert(std::string{name}, std::move(*decoded));
            return {};
        });
        if (!status)
            return std::unexpected(std::move(status.error()));
        return value{std::move(out)};
    }
    default:
        std::unreachable();
    }
}

struct value_input {
    const value& item;
    auto null() const -> bool { return std::holds_alternative<std::monostate>(item.data); }
    auto is_array() const -> bool { return std::holds_alternative<json::array>(item.data); }
    template <class data_type> auto scalar() const -> result<data_type> {
        if constexpr (std::same_as<data_type, std::string> || std::same_as<data_type, std::string_view>) {
            if (std::holds_alternative<std::string>(item.data))
                return data_type{std::get<std::string>(item.data)};
        } else if constexpr (std::same_as<data_type, bool>) {
            if (std::holds_alternative<bool>(item.data))
                return std::get<bool>(item.data);
        } else {
            const auto integer = [](auto number) -> result<data_type> {
                if constexpr (std::floating_point<data_type>)
                    return static_cast<data_type>(number);
                else if (std::in_range<data_type>(number))
                    return static_cast<data_type>(number);
                return mismatched_scalar();
            };
            if (std::holds_alternative<std::int64_t>(item.data))
                return integer(std::get<std::int64_t>(item.data));
            if (std::holds_alternative<std::uint64_t>(item.data))
                return integer(std::get<std::uint64_t>(item.data));
            if constexpr (std::floating_point<data_type>)
                if (std::holds_alternative<double>(item.data))
                    return static_cast<data_type>(std::get<double>(item.data));
        }
        return mismatched_scalar();
    }
    auto at(std::string_view key) const -> std::optional<value_input> {
        if (std::holds_alternative<json::object>(item.data)) {
            const auto& object = std::get<json::object>(item.data);
            if (auto field = object.find(key); field != object.end())
                return value_input{field->second};
        }
        return {};
    }
    template <class callable_type> auto object(callable_type&& f) const -> result<void> {
        if (!std::holds_alternative<json::object>(item.data))
            return json::unexpected(std::string{object_expected});
        for (const auto& [name, child] : std::get<json::object>(item.data))
            if (auto status = f(name, value_input{child}); !status)
                return status;
        return {};
    }
    template <class callable_type> auto array(callable_type&& f) const -> result<void> {
        if (!std::holds_alternative<json::array>(item.data))
            return json::unexpected(std::string{array_expected});
        const auto& array = std::get<json::array>(item.data);
        return f(array.size(), [&](auto&& visit) -> result<void> {
            for (const auto& child : array)
                if (auto status = visit(value_input{child}); !status)
                    return status;
            return {};
        });
    }
    auto dynamic() const -> result<value> { return item; }
};

template <class data_type, class policy_type, class input_type> auto decode(input_type input) -> result<data_type>;

template <class policy_type, class data_type, class input_type> auto decode_into(data_type& target, input_type input) -> result<void> {
    auto decoded = decode<data_type, policy_type>(input);
    if (!decoded)
        return std::unexpected(std::move(decoded.error()));
    target = std::move(*decoded);
    return {};
}

template <class data_type> using member_tuple = decltype(meta::members(std::declval<data_type&>()));
template <class data_type, std::size_t position_index> using member_type = bare<std::tuple_element_t<position_index, member_tuple<data_type>>>;
template <class data_type, std::size_t... position_index> consteval auto flat(std::index_sequence<position_index...>) -> bool {
    return (!flattened<member_type<data_type, position_index>> && ...);
}

template <class data_type, class policy_type, class input_type> struct member_setter {
    std::string_view name;
    std::uint32_t hash;
    std::optional<std::reference_wrapper<result<void>(data_type&, input_type)>> assign;
    bool mandatory;

    template <std::size_t position_index> static consteval auto make() -> member_setter {
        using field = member_type<data_type, position_index>;
        if constexpr (skipped<field>) {
            return {};
        } else {
            const std::string_view name = spelling<position_index>.view();
            return {name, meta::fnv1a(name),
                    *+[](data_type& record, input_type child) { return decode_into<policy_type>(std::get<position_index>(meta::members(record)), child); },
                    required<field>()};
        }
    }

    template <std::size_t position_index>
    static constexpr auto spelling = key<data_type, position_index, member_type<data_type, position_index>, policy_type>();
};

template <class data_type, class policy_type, class input_type, std::size_t... position_index>
auto read_record(input_type input, std::index_sequence<position_index...>) -> result<data_type> {
    using setter = member_setter<data_type, policy_type, input_type>;
    static constexpr std::array<setter, sizeof...(position_index)> setters{setter::template make<position_index>()...};
    static constexpr auto mandatory = ((setter::template make<position_index>().mandatory ? (std::uint64_t{1} << position_index) : 0) | ... | 0);
    data_type out{};
    std::uint64_t seen = 0;
    std::size_t next = 0;
    auto status = input.object([&](std::string_view name, input_type child) -> result<void> {
        auto match = setters.begin() + next;
        if (match == setters.end() || match->name != name || !match->assign) {
            if constexpr (sizeof...(position_index) > 8) {
                static constexpr auto by_hash = [] {
                    std::array<std::size_t, sizeof...(position_index)> indices{position_index...};
                    std::ranges::sort(indices, [](std::size_t a, std::size_t b) { return std::pair{setters[a].hash, a} < std::pair{setters[b].hash, b}; });
                    return indices;
                }();
                const auto hash = meta::fnv1a(name);
                const auto first = std::ranges::lower_bound(by_hash, hash, {}, [](std::size_t i) { return setters[i].hash; });
                match = setters.end();
                for (auto candidate = first; candidate != by_hash.end(); ++candidate) {
                    const auto& field = setters[*candidate];
                    if (field.hash != hash)
                        break;
                    if (field.name == name && field.assign) {
                        match = setters.begin() + *candidate;
                        break;
                    }
                }
            } else {
                match = std::ranges::find_if(setters, [&](const setter& field) { return field.name == name && field.assign; });
            }
        }
        if (match != setters.end()) {
            const auto index = static_cast<std::size_t>(match - setters.begin());
            const auto bit = std::uint64_t{1} << index;
            if ((seen & bit) == 0) {
                if (auto assigned = match->assign->get()(out, child); !assigned)
                    return assigned;
                seen |= bit;
                next = index + 1;
            }
        } else if constexpr (policy_type::strict) {
            return stray_field(name);
        }
        return {};
    });
    if (!status)
        return std::unexpected(std::move(status.error()));
    if constexpr (!policy_type::defaults && mandatory != 0) {
        if (const auto missing = mandatory & ~seen)
            return json::absent_field(setters[std::countr_zero(missing)].name);
    }
    return out;
}

template <class data_type, class policy_type, class input_type> auto record(input_type input) -> result<data_type> {
    using indices = std::make_index_sequence<std::tuple_size_v<member_tuple<data_type>>>;
    if constexpr (flat<data_type>(indices{})) {
        return read_record<data_type, policy_type>(input, indices{});
    } else {
        data_type out{};
        std::bitset<128> seen;
        auto status = input.object([&](std::string_view name, input_type child) -> result<void> {
            std::size_t index = 0;
            bool found = false;
            result<void> assigned;
            fields<policy_type>(out, [&](std::string_view key, auto& field) {
                if (!found && name == key) {
                    found = true;
                    if (!seen[index]) {
                        assigned = decode_into<policy_type>(field, child);
                        seen.set(index);
                    }
                }
                ++index;
            });
            if (policy_type::strict && !found)
                return stray_field(name);
            return assigned;
        });
        if (!status)
            return std::unexpected(std::move(status.error()));
        if constexpr (!policy_type::defaults) {
            std::size_t index = 0;
            std::optional<std::string_view> missing;
            fields<policy_type>(out, [&](std::string_view name, auto& field) {
                if constexpr (required<bare<decltype(field)>>())
                    if (!seen[index] && !missing)
                        missing = name;
                ++index;
            });
            if (missing)
                return json::absent_field(*missing);
        }
        return out;
    }
}

template <class enum_type> inline constexpr auto& names = meta::enum_names<enum_type>;
template <class enum_type> auto enum_text(enum_type item) -> std::string_view { return meta::name(item); }

template <class data_type, class policy_type, class input_type> auto union_value(input_type input) -> result<data_type> {
    std::optional<data_type> chosen;
    std::string reasons;
    const auto attempt = [&]<std::size_t position_index>(std::integral_constant<std::size_t, position_index>) {
        auto decoded = decode<std::variant_alternative_t<position_index, data_type>, policy_type>(input);
        if (decoded)
            chosen.emplace(std::in_place_index<position_index>, std::move(*decoded));
        else
            reasons += (reasons.empty() ? "" : "; ") + std::string{decoded.error().what()};
        return chosen.has_value();
    };
    [&]<std::size_t... position_index>(std::index_sequence<position_index...>) {
        (attempt(std::integral_constant<std::size_t, position_index>{}) || ...);
    }(std::make_index_sequence<std::variant_size_v<data_type>>{});
    if (chosen)
        return std::move(*chosen);
    return json::unexpected("expected a JSON value matching one alternative: " + reasons);
}

template <class record_type, class policy_type, class callable_type, std::size_t... position_index>
constexpr void describe_members(callable_type&& visit, std::index_sequence<position_index...>) {
    (
        [&] {
            using field = member_type<record_type, position_index>;
            if constexpr (flattened<field>) {
                using nested = typename field::underlying_type;
                describe_members<nested, policy_type>(visit, std::make_index_sequence<std::tuple_size_v<member_tuple<nested>>>{});
            } else if constexpr (!skipped<field>) {
                static constexpr auto name = key<record_type, position_index, field, policy_type>();
                visit.template operator()<field>(name.view());
            }
        }(),
        ...);
}

template <class choice_type, class policy_type, auto tag_parameter> consteval auto discriminator_names() -> std::span<const std::string_view> {
    std::span<const std::string_view> result;
    describe_members<choice_type, policy_type>(
        [&]<class member_type>(std::string_view key) {
            if constexpr (is_literal<member_type>)
                if (key == tag_parameter.view())
                    result = member_type::names;
        },
        std::make_index_sequence<std::tuple_size_v<member_tuple<choice_type>>>{});
    return result;
}

template <class data_type, class policy_type, std::size_t position_index = 0, class input_type>
auto tagged_value(std::string_view tag, input_type input) -> result<data_type> {
    if constexpr (position_index == std::tuple_size_v<typename data_type::alternatives>) {
        return json::unexpected("expected a known JSON discriminator, not " + std::string{tag});
    } else {
        using choice = std::tuple_element_t<position_index, typename data_type::alternatives>;
        constexpr auto names = discriminator_names<choice, policy_type, data_type::discriminator>();
        if (std::ranges::find(names, tag) != names.end())
            return decode<choice, policy_type>(input).transform([](choice&& decoded) { return data_type{std::move(decoded)}; });
        return tagged_value<data_type, policy_type, position_index + 1>(tag, input);
    }
}

template <class data_type, class policy_type, class input_type> auto decode(input_type input) -> result<data_type> {
    if constexpr (std::same_as<data_type, value>) {
        return input.dynamic();
    } else if constexpr (std::same_as<data_type, json::object> || std::same_as<data_type, json::array>) {
        auto data = input.dynamic();
        if (!data)
            return std::unexpected(std::move(data.error()));
        if (std::holds_alternative<data_type>(data->data))
            return std::get<data_type>(std::move(data->data));
        return json::unexpected("expected a JSON container of the requested type");
    } else if constexpr (annotation<data_type>) {
        using underlying = typename data_type::underlying_type;
        if constexpr (requires { data_type::reject_null; })
            return decode<typename underlying::value_type, policy_type>(input).transform([](auto&& decoded) { return data_type{std::move(decoded)}; });
        else
            return decode<underlying, policy_type>(input).transform([](auto&& decoded) { return data_type{std::move(decoded)}; });
    } else if constexpr (std::same_as<data_type, std::string> || std::same_as<data_type, std::string_view> || std::integral<data_type> ||
                         std::floating_point<data_type>) {
        static_assert(!std::same_as<input_type, dom_input> || !std::same_as<data_type, std::string_view>, "borrow through json::document");
        return input.template scalar<data_type>();
    } else if constexpr (requires { typename data_type::wire_type; }) {
        return decode<typename data_type::wire_type, policy_type>(input).transform([](auto&& decoded) { return data_type{std::move(decoded)}; });
    } else if constexpr (std::same_as<data_type, std::monostate> || std::same_as<data_type, std::nullptr_t>) {
        if (!input.null())
            return json::unexpected("expected a JSON null");
        return {};
    } else if constexpr (optional<data_type>) {
        if (input.null())
            return data_type{};
        return decode<typename data_type::value_type, policy_type>(input).transform([](auto&& decoded) { return data_type{std::move(decoded)}; });
    } else if constexpr (unique<data_type> || shared<data_type>) {
        if (input.null())
            return data_type{};
        using item = typename data_type::element_type;
        return decode<item, policy_type>(input).transform([](item&& decoded) -> data_type {
            if constexpr (unique<data_type>)
                return std::make_unique<item>(std::move(decoded));
            else
                return std::make_shared<item>(std::move(decoded));
        });
    } else if constexpr (is_literal<data_type>) {
        const auto name = input.template scalar<std::string_view>();
        if (!name)
            return std::unexpected(name.error());
        if (const auto decoded = data_type::from_name(*name))
            return *decoded;
        return json::unexpected(json::unknown_literal(*name));
    } else if constexpr (several<data_type>) {
        using item = typename data_type::element_type;
        if (input.is_array())
            return decode<std::vector<item>, policy_type>(input).transform([](std::vector<item>&& decoded) { return data_type{std::move(decoded)}; });
        return decode<item, policy_type>(input).transform([](item&& decoded) { return data_type{std::move(decoded)}; });
    } else if constexpr (is_tagged<data_type>) {
        const auto tag = input.at(data_type::discriminator.view());
        if (!tag)
            return json::unexpected("expected JSON discriminator " + std::string{data_type::discriminator.view()});
        return tag->template scalar<std::string_view>().and_then([&](std::string_view name) { return tagged_value<data_type, policy_type>(name, input); });
    } else if constexpr (variant<data_type>) {
        return union_value<data_type, policy_type>(input);
    } else if constexpr (std::is_enum_v<data_type>) {
        const auto name = input.template scalar<std::string_view>();
        if (!name)
            return std::unexpected(name.error());
        const auto match = std::ranges::find(names<data_type>, *name);
        if (name->empty() || match == names<data_type>.end())
            return json::unexpected("expected a known JSON enum, not " + std::string{*name});
        return static_cast<data_type>(match - names<data_type>.begin());
    } else if constexpr (mapping<data_type>) {
        data_type out;
        result<void> status;
        if constexpr (std::constructible_from<typename data_type::key_type, std::string_view>) {
            static_assert(!std::same_as<input_type, dom_input> || !std::same_as<typename data_type::key_type, std::string_view>,
                          "borrow through json::document");
            status = input.object([&](auto name, auto child) -> result<void> {
                auto decoded = decode<typename data_type::mapped_type, policy_type>(child);
                if (!decoded)
                    return std::unexpected(std::move(decoded.error()));
                out.emplace(typename data_type::key_type{name}, std::move(*decoded));
                return {};
            });
        } else {
            status = input.array([&](auto, auto visit) {
                return visit([&](auto child) -> result<void> {
                    auto pair = decode<std::pair<typename data_type::key_type, typename data_type::mapped_type>, policy_type>(child);
                    if (!pair)
                        return std::unexpected(std::move(pair.error()));
                    out.emplace(std::move(pair->first), std::move(pair->second));
                    return {};
                });
            });
        }
        if (!status)
            return std::unexpected(std::move(status.error()));
        return out;
    } else if constexpr (tuple<data_type>) {
        data_type out{};
        auto status = input.array([&](std::size_t size, auto visit) -> result<void> {
            if (size != std::tuple_size_v<data_type>)
                return json::unexpected(std::format("expected a JSON array of {} items, not {}", std::tuple_size_v<data_type>, size));
            std::size_t index = 0;
            return visit([&](auto child) {
                std::size_t position = 0;
                result<void> assigned;
                std::apply([&](auto&... item) { ((index == position++ ? static_cast<void>(assigned = decode_into<policy_type>(item, child)) : void()), ...); },
                           out);
                ++index;
                return assigned;
            });
        });
        if (!status)
            return std::unexpected(std::move(status.error()));
        return out;
    } else if constexpr (sequence<data_type>) {
        data_type out;
        auto status = input.array([&](std::size_t size, auto visit) {
            if constexpr (requires { out.reserve(size); })
                out.reserve(size);
            return visit([&](auto child) -> result<void> {
                auto item = decode<typename data_type::value_type, policy_type>(child);
                if (!item)
                    return std::unexpected(std::move(item.error()));
                if constexpr (requires { out.push_back(std::move(*item)); })
                    out.push_back(std::move(*item));
                else
                    out.insert(std::move(*item));
                return {};
            });
        });
        if (!status)
            return std::unexpected(std::move(status.error()));
        return out;
    } else {
        return record<data_type, policy_type>(input);
    }
}

struct value_writer {
    template <class data_type> auto scalar(const data_type& item) -> value { return value{item}; }
    template <class callable_type> auto object(callable_type&& members) -> value {
        json::object out;
        members([&](std::string_view name, auto&& write) { out.insert(std::string{name}, write()); });
        return out;
    }
    template <class callable_type> auto array(callable_type&& members) -> value {
        json::array out;
        members([&](auto&& write) { out.push_back(write()); });
        return out;
    }
};

struct buffer_output {
    std::span<char> buffer;
    std::string& overflow;
    std::size_t size{};

    void append(std::string_view part) {
        if (part.empty())
            return;
        if (size <= buffer.size() && part.size() <= buffer.size() - size) {
            std::memcpy(buffer.data() + size, part.data(), part.size());
        } else {
            if (size <= buffer.size()) {
                overflow.clear();
                overflow.reserve(size + part.size() + 64);
                if (size)
                    overflow.append(buffer.data(), size);
            }
            overflow.append(part);
        }
        size += part.size();
    }

    auto view() const -> std::string_view {
        if (size <= buffer.size())
            return {buffer.data(), size};
        return overflow;
    }
};

auto plain_ascii(const char* data, std::size_t size) -> std::size_t {
    constexpr auto ones = std::uint64_t{0x0101010101010101};
    constexpr auto high = ones * 0x80;
    std::size_t i = 0;
    while (size - i >= sizeof(std::uint64_t)) {
        std::uint64_t word;
        std::memcpy(&word, data + i, sizeof(word));
        const auto quote = word ^ (ones * '"');
        const auto slash = word ^ (ones * '\\');
        if ((word | (word - ones * ' ') | (quote - ones) | (slash - ones)) & high)
            break;
        i += sizeof(word);
    }
    return i;
}

[[noreturn]] void not_utf8() { throw std::runtime_error("expected a UTF-8 JSON string"); }
[[noreturn]] void not_finite() { throw std::runtime_error("expected a finite JSON number"); }

auto utf8_width(std::string_view text) -> std::size_t {
    const auto lead = static_cast<unsigned char>(text[0]);
    const auto width = static_cast<std::size_t>(std::countl_one(lead));
    if (lead < 0xc2 || lead > 0xf4 || text.size() < width)
        not_utf8();
    const auto second = static_cast<unsigned char>(text[1]);
    if ((lead == 0xe0 && second < 0xa0) || (lead == 0xed && second >= 0xa0) || (lead == 0xf0 && second < 0x90) || (lead == 0xf4 && second >= 0x90))
        not_utf8();
    if (!std::ranges::all_of(text.substr(1, width - 1), [](char unit) { return (unit & 0xc0) == 0x80; }))
        not_utf8();
    return width;
}

template <class sink_type> struct json_writer {
    sink_type& sink;

    void scalar(std::nullptr_t) { sink.append("null"); }
    void scalar(bool flag) { sink.append(flag ? "true" : "false"); }

    template <std::integral integer_type> void scalar(integer_type number) {
        char digits[32];
        auto end = std::to_chars(digits, digits + sizeof(digits), number).ptr;
        sink.append(std::string_view{digits, end});
    }

    template <std::floating_point real_type> void scalar(real_type number) {
        if (!std::isfinite(static_cast<double>(number)))
            not_finite();
        yyjson_val value{};
        yyjson_set_real(&value, static_cast<double>(number));
        char digits[40];
        auto* end = yyjson_write_number(&value, digits);
        if (!end)
            not_finite();
        sink.append(std::string_view{digits, end});
    }

    template <class text_type>
        requires std::convertible_to<const text_type&, std::string_view>
    void scalar(const text_type& text) {
        quoted(text);
    }

    void quoted(std::string_view text) {
        sink.append("\"");
        std::size_t start = 0;
        const auto size = text.size();
        const auto* data = text.data();
        for (std::size_t i = 0; i < size;) {
            if (size - i >= sizeof(std::uint64_t)) {
                i += plain_ascii(data + i, size - i);
                if (i == size)
                    break;
            }
            const auto ch = static_cast<unsigned char>(data[i]);
            if (ch >= 0x80) {
                i += utf8_width(text.substr(i));
                continue;
            }
            if (ch >= ' ' && ch != '"' && ch != '\\') {
                ++i;
                continue;
            }
            if (start != i)
                sink.append(text.substr(start, i - start));
            switch (ch) {
            case '"':
                sink.append("\\\"");
                break;
            case '\\':
                sink.append("\\\\");
                break;
            case '\b':
                sink.append("\\b");
                break;
            case '\f':
                sink.append("\\f");
                break;
            case '\n':
                sink.append("\\n");
                break;
            case '\r':
                sink.append("\\r");
                break;
            case '\t':
                sink.append("\\t");
                break;
            default: {
                constexpr std::string_view hex = "0123456789ABCDEF";
                const char escaped[] = {'\\', 'u', '0', '0', hex[ch >> 4], hex[ch & 15]};
                sink.append(std::string_view{escaped, sizeof(escaped)});
            }
            }
            start = ++i;
        }
        if (start != text.size())
            sink.append(text.substr(start));
        sink.append("\"");
    }

    template <class callable_type> void object(callable_type&& members) {
        sink.append("{");
        bool first = true;
        members([&](std::string_view name, auto&& write) {
            if (!std::exchange(first, false))
                sink.append(",");
            quoted(name);
            sink.append(":");
            write();
        });
        sink.append("}");
    }

    template <class callable_type> void array(callable_type&& members) {
        sink.append("[");
        bool first = true;
        members([&](auto&& write) {
            if (!std::exchange(first, false))
                sink.append(",");
            write();
        });
        sink.append("]");
    }
};

template <class policy_type, class sink_type, class data_type> auto encode(sink_type& sink, const data_type& item) -> decltype(sink.scalar(nullptr)) {
    if constexpr (std::same_as<data_type, value>) {
        return std::visit([&](const auto& child) { return encode<policy_type>(sink, child); }, item.data);
    } else if constexpr (annotation<data_type>) {
        return encode<policy_type>(sink, item.get());
    } else if constexpr (std::same_as<data_type, std::monostate> || std::same_as<data_type, std::nullptr_t>) {
        return sink.scalar(nullptr);
    } else if constexpr (std::convertible_to<const data_type&, std::string_view> || std::integral<data_type> || std::floating_point<data_type>) {
        return sink.scalar(item);
    } else if constexpr (std::is_enum_v<data_type>) {
        return sink.scalar(enum_text(item));
    } else if constexpr (is_literal<data_type>) {
        return sink.scalar(item.view());
    } else if constexpr (nullable<data_type>) {
        if (item)
            return encode<policy_type>(sink, *item);
        return sink.scalar(nullptr);
    } else if constexpr (several<data_type>) {
        if (item.size() == 1)
            return encode<policy_type>(sink, item.front());
        return encode<policy_type>(sink, static_cast<const std::vector<typename data_type::element_type>&>(item));
    } else if constexpr (is_tagged<data_type>) {
        return item.visit([&](const auto& child) { return encode<policy_type>(sink, child); });
    } else if constexpr (variant<data_type>) {
        return std::visit([&](const auto& child) { return encode<policy_type>(sink, child); }, item);
    } else if constexpr (std::same_as<data_type, json::object> ||
                         (mapping<data_type> && requires { requires std::convertible_to<typename data_type::key_type, std::string_view>; })) {
        return sink.object([&](auto append) {
            for (const auto& [name, child] : item)
                append(name, [&] { return encode<policy_type>(sink, child); });
        });
    } else if constexpr (tuple<data_type>) {
        return sink.array(
            [&](auto append) { std::apply([&](const auto&... child) { (append([&] { return encode<policy_type>(sink, child); }), ...); }, item); });
    } else if constexpr (sequence<data_type> || mapping<data_type>) {
        return sink.array([&](auto append) {
            for (const auto& child : item)
                append([&] { return encode<policy_type>(sink, child); });
        });
    } else {
        return sink.object([&](auto append) {
            fields<policy_type>(item, [&](const auto& name, const auto& field) {
                if (present(field))
                    append(name, [&] { return encode<policy_type>(sink, field); });
            });
        });
    }
}

template <class data_type, class... options_type> auto read_input(std::string_view text, bool insitu) -> result<data_type> {
    parser input{text.size()};
    yyjson_read_err error{};
    auto doc = input.parse(text, insitu, &error);
    if (!doc)
        return json::unexpected(std::string{"expected valid JSON: "} + error.msg);
    return decode<data_type, policy<options_type...>>(dom_input{yyjson_doc_get_root(doc.get())});
}
}

export namespace json {
template <class enum_type>
    requires std::is_enum_v<enum_type>
auto enum_spelling(enum_type item) -> std::string_view {
    return detail::enum_text(item);
}

template <class data_type, class... options_type> auto read(std::string_view text) -> result<data_type> {
    return detail::read_input<data_type, options_type...>(text, false);
}

template <class data_type, class... options_type> auto read_padded(std::span<char> storage) -> result<data_type> {
    if (storage.size() < yyjson::padding)
        return json::unexpected(std::format("expected {} bytes of JSON padding", yyjson::padding));
    std::ranges::fill(storage.last(yyjson::padding), '\0');
    return detail::read_input<data_type, options_type...>({storage.data(), storage.size() - yyjson::padding}, true);
}

template <class data_type, class... options_type> auto from_value(const value& input) -> result<data_type> {
    return detail::decode<data_type, detail::policy<options_type...>>(detail::value_input{input});
}

template <class... options_type, class sink_type, class data_type>
    requires requires(sink_type& sink, std::string_view text) { sink.append(text); }
void write_to(sink_type& sink, const data_type& item) {
    detail::json_writer output{sink};
    detail::encode<detail::policy<options_type...>>(output, item);
}

template <class... options_type, class data_type> auto write_to(std::span<char> buffer, std::string& overflow, const data_type& item) -> std::string_view {
    detail::buffer_output output{buffer, overflow};
    write_to<options_type...>(output, item);
    return output.view();
}

template <class... options_type, class data_type> auto write(const data_type& item) -> std::string {
    std::array<char, 512> buffer;
    std::string overflow;
    auto text = write_to<options_type...>(buffer, overflow, item);
    if (!overflow.empty())
        return overflow;
    return std::string{text};
}

template <class... options_type, class data_type> auto to_value(const data_type& item) -> value {
    detail::value_writer output;
    return detail::encode<detail::policy<options_type...>>(output, item);
}
}

namespace json::detail {
template <class data_type> consteval auto schema_key() -> std::string_view { return std::source_location::current().function_name(); }

struct definitions {
    json::object entries;
    std::map<std::string_view, std::string> names;
    std::set<std::string_view> active;
    std::optional<std::string_view> root{};
};

inline auto typed(std::string_view type) -> json::object { return {{"type", type}}; }
template <class data_type, class policy_type> auto describe(definitions& out, bool root = false) -> json::object;

template <class data_type, class policy_type> auto describe_object(definitions& out) -> json::object {
    json::object properties;
    json::array mandatory;
    describe_members<data_type, policy_type>(
        [&]<class member_type>(std::string_view name) {
            properties.insert(std::string{name}, describe<member_type, policy_type>(out));
            if constexpr (!policy_type::defaults && required<member_type>())
                mandatory.emplace_back(name);
        },
        std::make_index_sequence<std::tuple_size_v<member_tuple<data_type>>>{});
    json::object described{{"type", "object"}, {"properties", std::move(properties)}};
    if (!policy_type::compact || !mandatory.empty())
        described.insert("required", std::move(mandatory));
    described.insert("additionalProperties", !policy_type::strict);
    return described;
}

template <class data_type, class policy_type, std::size_t... position_index>
auto describe_tuple(definitions& out, std::index_sequence<position_index...>) -> json::array {
    return {describe<std::tuple_element_t<position_index, data_type>, policy_type>(out)...};
}
template <class data_type, class policy_type, std::size_t... position_index>
auto describe_variant(definitions& out, std::index_sequence<position_index...>) -> json::array {
    return {describe<std::variant_alternative_t<position_index, data_type>, policy_type>(out)...};
}

template <class data_type, class policy_type> auto describe(definitions& out, bool root) -> json::object {
    if constexpr (annotation<data_type>) {
        using underlying = typename data_type::underlying_type;
        auto content = [&] {
            if constexpr (requires { data_type::reject_null; })
                return describe<typename underlying::value_type, policy_type>(out, root);
            else
                return describe<underlying, policy_type>(out, root);
        }();
        if constexpr (requires { data_type::description; })
            content["description"] = data_type::description.view();
        return content;
    } else if constexpr (std::same_as<data_type, value>) {
        return {};
    } else if constexpr (std::same_as<data_type, bool>) {
        return typed("boolean");
    } else if constexpr (std::same_as<data_type, std::monostate> || std::same_as<data_type, std::nullptr_t>) {
        return typed("null");
    } else if constexpr (std::is_enum_v<data_type>) {
        json::array choices;
        for (const auto name : names<data_type>)
            if (!name.empty())
                choices.emplace_back(name);
        return {{"type", "string"}, {"enum", std::move(choices)}};
    } else if constexpr (std::integral<data_type>) {
        return typed("integer");
    } else if constexpr (std::floating_point<data_type>) {
        return typed("number");
    } else if constexpr (std::convertible_to<const data_type&, std::string_view>) {
        return typed("string");
    } else if constexpr (is_literal<data_type>) {
        json::array choices;
        for (const auto name : data_type::names)
            choices.emplace_back(name);
        return {{"type", "string"}, {"enum", std::move(choices)}};
    } else if constexpr (nullable<data_type>) {
        using type = bare<decltype(*std::declval<const data_type&>())>;
        if constexpr (policy_type::compact)
            return describe<type, policy_type>(out);
        else
            return {{"anyOf", json::array{describe<type, policy_type>(out), typed("null")}}};
    } else if constexpr (several<data_type>) {
        using item = typename data_type::element_type;
        return {{"anyOf", json::array{describe<item, policy_type>(out), describe<std::vector<item>, policy_type>(out)}}};
    } else if constexpr (is_tagged<data_type>) {
        using choices = typename data_type::alternatives;
        return {{"anyOf", describe_tuple<choices, policy_type>(out, std::make_index_sequence<std::tuple_size_v<choices>>{})}};
    } else if constexpr (variant<data_type>) {
        return {{"anyOf", describe_variant<data_type, policy_type>(out, std::make_index_sequence<std::variant_size_v<data_type>>{})}};
    } else if constexpr (std::same_as<data_type, json::object>) {
        return typed("object");
    } else if constexpr (mapping<data_type>) {
        if constexpr (std::constructible_from<typename data_type::key_type, std::string_view>)
            return {{"type", "object"}, {"additionalProperties", describe<typename data_type::mapped_type, policy_type>(out)}};
        else
            return {{"type", "array"}, {"items", describe<std::pair<typename data_type::key_type, typename data_type::mapped_type>, policy_type>(out)}};
    } else if constexpr (tuple<data_type>) {
        return {{"type", "array"},
                {"prefixItems", describe_tuple<data_type, policy_type>(out, std::make_index_sequence<std::tuple_size_v<data_type>>{})},
                {"minItems", std::tuple_size_v<data_type>},
                {"maxItems", std::tuple_size_v<data_type>}};
    } else if constexpr (sequence<data_type>) {
        return {{"type", "array"}, {"items", describe<typename data_type::value_type, policy_type>(out)}};
    } else {
        constexpr auto key = schema_key<data_type>();
        if (root)
            out.root = key;
        if (out.active.contains(key)) {
            if (key == out.root)
                return {{"$ref", "#"}};
            auto found = out.names.try_emplace(key, "def." + std::to_string(out.names.size() + 1)).first;
            return {{"$ref", "#/$defs/" + found->second}};
        }
        if (auto found = out.names.find(key); found != out.names.end())
            return {{"$ref", "#/$defs/" + found->second}};
        out.active.insert(key);
        auto described = describe_object<data_type, policy_type>(out);
        out.active.erase(key);
        if (root)
            return described;
        if (auto found = out.names.find(key); found != out.names.end()) {
            out.entries.insert(found->second, std::move(described));
            return {{"$ref", "#/$defs/" + found->second}};
        }
        return described;
    }
}
}

export namespace json {
template <class data_type, class... options_type> auto schema() -> value {
    detail::definitions defs;
    json::object document;
    if constexpr (!detail::policy<options_type...>::compact)
        document.insert("$schema", "https://json-schema.org/draft/2020-12/schema");
    auto root = detail::describe<data_type, detail::policy<options_type...>>(defs, true);
    for (auto& [name, entry] : root)
        document.insert(std::move(name), std::move(entry));
    if (!defs.entries.empty())
        document.insert("$defs", std::move(defs.entries));
    return document;
}
}

export namespace json {
class view {
public:
    view() = default;
    auto member(std::string_view name) const -> view;
    auto is_object() const -> bool;
    auto is_null() const -> bool;
    auto boolean() const -> std::optional<bool>;
    auto integer() const -> std::optional<std::int64_t>;
    auto string() const -> std::optional<std::string_view>;

private:
    friend class document;
    explicit view(yyjson_val* raw) : raw_(raw) {}
    yyjson_val* raw_ = nullptr;
};

class document {
public:
    explicit document(std::string_view text);
    document(const document&) = delete;
    auto root() const -> view;

private:
    detail::parser parser_;
    detail::document_ptr doc_;
};

namespace detail {
template <class data_type> struct reader;
template <> struct reader<view> {
    static auto read(view input) -> std::optional<view> { return input; }
};
template <> struct reader<bool> {
    static auto read(view input) -> std::optional<bool> { return input.boolean(); }
};
template <> struct reader<std::int64_t> {
    static auto read(view input) -> std::optional<std::int64_t> { return input.integer(); }
};
template <> struct reader<std::string_view> {
    static auto read(view input) -> std::optional<std::string_view> { return input.string(); }
};
template <class... data_type> struct reader<std::variant<data_type...>> {
    static auto read(view input) -> std::optional<std::variant<data_type...>> {
        std::optional<std::variant<data_type...>> out;
        auto visit = [&]<class other_type> {
            if (auto item = reader<other_type>::read(input)) {
                out.emplace(std::in_place_type<other_type>, *item);
                return true;
            }
            return false;
        };
        (void)(visit.template operator()<data_type>() || ...);
        return out;
    }
};

template <class member_type> auto read_field(view object, member_type& field) -> bool {
    const auto input = object.member(member_type::name.view());
    using type = typename member_type::underlying_type;
    if constexpr (optional<type>) {
        if (input.is_null())
            return true;
        const auto item = reader<typename type::value_type>::read(input);
        if (!item)
            return false;
        field.value = *item;
        return true;
    } else {
        if (input.is_null())
            return false;
        const auto item = reader<type>::read(input);
        if (!item)
            return false;
        field.value = *item;
        return true;
    }
}

}

template <class data_type> auto read(view object) -> std::optional<data_type> {
    if (!object.is_object())
        return {};
    data_type out{};
    if (!std::apply([&](auto&... field) { return (detail::read_field(object, field) && ...); }, meta::members(out)))
        return {};
    return out;
}

}
namespace json {
document::document(std::string_view text) : parser_(text.size()), doc_(parser_.parse(text, false)) {}
auto document::root() const -> view { return view{yyjson_doc_get_root(doc_.get())}; }

auto view::member(std::string_view name) const -> view { return view{yyjson_obj_getn(raw_, name.data(), name.size())}; }
auto view::is_object() const -> bool { return yyjson_is_obj(raw_); }
auto view::is_null() const -> bool { return !raw_ || yyjson_is_null(raw_); }
auto view::boolean() const -> std::optional<bool> {
    if (yyjson_is_bool(raw_))
        return yyjson_get_bool(raw_);
    return {};
}
auto view::integer() const -> std::optional<std::int64_t> { return detail::signed_integer(raw_); }
auto view::string() const -> std::optional<std::string_view> {
    if (yyjson_is_str(raw_))
        return detail::string_of(raw_);
    return {};
}
}
