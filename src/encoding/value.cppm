export module json:value;
import std;
import meta;

export namespace json {
struct error {
    std::string message;
    auto what() const -> const std::string& { return message; }
};
template <class data_type> using result = std::expected<data_type, error>;
inline auto unexpected(std::string message) -> std::unexpected<error> { return std::unexpected(error{std::move(message)}); }
inline auto absent_field(std::string_view name) -> std::unexpected<error> { return unexpected("expected JSON field " + std::string{name}); }
constexpr auto unknown_literal(std::string_view name) -> std::string { return "expected a known JSON literal, not " + std::string{name}; }

struct value;
using array = std::vector<value>;

struct object : std::vector<std::pair<std::string, value>> {
    using base = std::vector<std::pair<std::string, value>>;
    using base::base;
    using base::operator[];

    auto get(std::string_view key) const -> result<value>;
    auto find(this auto& fields, std::string_view key) -> decltype(std::ranges::begin(fields));
    auto operator[](std::string_view key) -> value&;
    void insert(std::string key, value item);
};

struct value {
    std::variant<std::monostate, bool, std::int64_t, std::uint64_t, double, std::string, array, object> data;

    value() = default;
    value(std::nullptr_t) {}
    value(std::nullopt_t) {}
    template <std::same_as<bool> flag_type> value(flag_type flag) : data(flag) {}
    template <std::signed_integral data_type> value(data_type number) : data(static_cast<std::int64_t>(number)) {}
    template <std::unsigned_integral data_type>
        requires(!std::same_as<data_type, bool>)
    value(data_type number) : data(static_cast<std::uint64_t>(number)) {}
    template <std::floating_point data_type> value(data_type number) : data(static_cast<double>(number)) {}
    template <std::size_t size> value(const char (&text)[size]) : data(std::string{std::string_view{text}}) {}
    value(std::string_view text) : data(std::string{text}) {}
    value(std::string text) : data(std::move(text)) {}
    value(array items) : data(std::move(items)) {}
    value(object fields) : data(std::move(fields)) {}

    auto get() const& -> const auto& { return data; }
    auto get() & -> auto& { return data; }

    template <class data_type> auto as() const -> result<data_type> {
        if (std::holds_alternative<data_type>(data))
            return std::get<data_type>(data);
        return unexpected("expected a JSON value of the requested type");
    }
    auto to_object() const -> result<object> { return as<object>(); }
    auto to_array() const -> result<array> { return as<array>(); }
    auto to_string() const -> result<std::string> { return as<std::string>(); }
    auto to_bool() const -> result<bool> { return as<bool>(); }
    auto to_int64() const -> result<std::int64_t> {
        if (std::holds_alternative<std::uint64_t>(data) && std::in_range<std::int64_t>(std::get<std::uint64_t>(data)))
            return static_cast<std::int64_t>(std::get<std::uint64_t>(data));
        return as<std::int64_t>();
    }
    auto to_int32() const -> result<std::int32_t> {
        if (const auto number = to_int64(); number && std::in_range<std::int32_t>(*number))
            return static_cast<std::int32_t>(*number);
        return unexpected("expected a 32-bit JSON integer");
    }
    auto operator==(const value&) const -> bool = default;
};

inline auto object::find(this auto& fields, std::string_view key) -> decltype(std::ranges::begin(fields)) {
    return std::ranges::find(fields, key, &base::value_type::first);
}
inline auto object::get(std::string_view key) const -> result<value> {
    if (auto item = find(key); item != end())
        return item->second;
    return absent_field(key);
}
inline auto object::operator[](std::string_view key) -> value& {
    if (auto item = find(key); item != end())
        return item->second;
    return emplace_back(std::string{key}, value{}).second;
}
inline void object::insert(std::string key, value item) { emplace_back(std::move(key), std::move(item)); }

template <class data_type, meta::fixed_string declared_name> struct member {
    using underlying_type = data_type;
    static constexpr auto name = declared_name;
    data_type value;
    auto get() const -> const data_type& { return value; }
};

template <class data_type, meta::fixed_string declared_name> using required = member<data_type, declared_name>;
template <class data_type, meta::fixed_string declared_name> using optional = member<std::optional<data_type>, declared_name>;

struct defaults {};
struct strict {};
struct compact {};
struct camel_case {};

template <class data_type> struct annotated {
    using underlying_type = data_type;
    data_type item{};

    annotated() = default;
    template <class other_type>
        requires(!std::same_as<std::remove_cvref_t<other_type>, annotated> && std::constructible_from<data_type, other_type>)
    annotated(other_type&& input) : item(std::forward<other_type>(input)) {}
    annotated(data_type input) : item(std::move(input)) {}
    auto get() & -> data_type& { return item; }
    auto get() const& -> const data_type& { return item; }
    auto get() && -> data_type&& { return std::move(item); }
    auto value() & -> data_type& { return item; }
    auto value() const& -> const data_type& { return item; }
    auto value() && -> data_type&& { return std::move(item); }
    template <class other_type>
        requires(!std::derived_from<std::remove_cvref_t<other_type>, annotated> &&
                 requires(data_type& storage, other_type&& input) { storage = std::forward<other_type>(input); })
    auto operator=(other_type&& input) -> annotated& {
        item = std::forward<other_type>(input);
        return *this;
    }
    auto operator==(const annotated&) const -> bool = default;
};

template <meta::fixed_string text_type, class data_type> struct described : annotated<data_type> {
    using annotated<data_type>::annotated;
    using annotated<data_type>::operator=;
    static constexpr auto description = text_type;
};
template <meta::fixed_string text_type, class data_type> struct described_non_null : described<text_type, std::optional<data_type>> {
    using described<text_type, std::optional<data_type>>::described;
    using described<text_type, std::optional<data_type>>::operator=;
    static constexpr bool reject_null = true;
};
template <meta::fixed_string declared_name, class data_type> struct named : annotated<data_type> {
    using annotated<data_type>::annotated;
    using annotated<data_type>::operator=;
    static constexpr auto name = declared_name;
};
template <class data_type> struct flatten : annotated<data_type> {
    using annotated<data_type>::annotated;
    using annotated<data_type>::operator=;
    static constexpr bool flattened = true;
};

template <class data_type> struct some : std::vector<data_type> {
    using element_type = data_type;
    using std::vector<data_type>::vector;
    some(data_type item) { this->push_back(std::move(item)); }
    some(std::vector<data_type> items) : std::vector<data_type>(std::move(items)) {}
};

template <meta::fixed_string... declared_names> class literal {
    std::size_t index_{};

public:
    static constexpr std::array names{declared_names.view()...};
    constexpr literal() = default;
    template <meta::fixed_string declared_name> static consteval auto index_of() -> std::size_t {
        static_assert(((declared_name == declared_names) || ...), "unknown literal");
        return static_cast<std::size_t>(std::ranges::find(names, declared_name.view()) - names.begin());
    }
    template <meta::fixed_string declared_name> static consteval auto make() -> literal {
        literal result;
        result.index_ = index_of<declared_name>();
        return result;
    }
    template <meta::fixed_string declared_name> constexpr auto is() const noexcept -> bool { return index_ == index_of<declared_name>(); }
    template <meta::fixed_string... query_type> constexpr auto is_any() const noexcept -> bool { return (is<query_type>() || ...); }
    static constexpr auto from_name(std::string_view text) -> std::optional<literal> {
        const auto found = std::ranges::find(names, text);
        if (found == names.end())
            return std::nullopt;
        literal value;
        value.index_ = static_cast<std::size_t>(found - names.begin());
        return value;
    }
    constexpr literal(std::string_view text) {
        if (const auto value = from_name(text))
            index_ = value->index_;
        else
            throw std::invalid_argument(unknown_literal(text));
    }
    constexpr literal(const std::string& text) : literal(std::string_view{text}) {}
    template <std::size_t size> constexpr literal(const char (&text)[size]) : literal(std::string_view{text}) {}
    constexpr auto view() const -> std::string_view { return names[index_]; }
    auto str() const -> std::string { return std::string{view()}; }
    auto name() const -> std::string { return str(); }
    constexpr auto value() const -> std::size_t { return index_; }
    auto operator<=>(const literal&) const -> std::strong_ordering = default;
    auto operator==(const literal&) const -> bool = default;
    auto operator==(std::string_view text) const -> bool { return view() == text; }
    auto operator==(const std::string& text) const -> bool { return view() == text; }
};

template <meta::fixed_string tag_parameter, class... choices_type> class tagged {
    std::variant<choices_type...> data_;

public:
    static constexpr auto discriminator = tag_parameter;
    using alternatives = std::tuple<choices_type...>;
    tagged() = default;
    template <class data_type>
        requires(!std::same_as<std::remove_cvref_t<data_type>, tagged> && std::constructible_from<decltype(data_), data_type>)
    tagged(data_type&& item) : data_(std::forward<data_type>(item)) {}
    auto variant() & -> auto& { return data_; }
    auto variant() const& -> const auto& { return data_; }
    template <class callable_type> decltype(auto) visit(callable_type&& f) & { return std::visit(std::forward<callable_type>(f), data_); }
    template <class callable_type> decltype(auto) visit(callable_type&& f) const& { return std::visit(std::forward<callable_type>(f), data_); }
    auto operator==(const tagged&) const -> bool = default;
};
}
