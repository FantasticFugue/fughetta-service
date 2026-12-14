export module sql;
import std;
import meta;
import fields;
import canonical;

export namespace sql {

enum class dialect : std::uint8_t { sqlite, postgres };
enum class sort_dir : std::uint8_t { asc, desc };
enum class on_delete : std::uint8_t { no_action, cascade, restrict_, set_null };

struct bytes {
    std::string data{};
    friend auto operator==(const bytes&, const bytes&) -> bool = default;
};

template <class element_type> struct encoded {
    using underlying_type = element_type;
    static constexpr bool is_encoded = true;
    element_type item{};

    constexpr encoded() = default;
    constexpr encoded(element_type v) : item(std::move(v)) {}
    constexpr auto get() & noexcept -> element_type& { return item; }
    constexpr auto get() const& noexcept -> const element_type& { return item; }
    constexpr operator const element_type&() const noexcept { return item; }
    friend constexpr auto operator==(const encoded&, const encoded&) -> bool = default;
};

namespace detail {
template <class element_type> using bare = std::remove_cvref_t<element_type>;

template <class sink_type, std::ranges::input_range items_type, class each_type>
constexpr void join(sink_type& out, items_type&& items, std::string_view separator, each_type each) {
    for (auto&& [position, item] : std::views::enumerate(items)) {
        if (position > 0)
            out.append(separator);
        each(static_cast<std::size_t>(position), item);
    }
}
template <class sink_type, std::ranges::input_range items_type> constexpr void join(sink_type& out, items_type&& items, std::string_view separator) {
    join(out, std::forward<items_type>(items), separator, [&](std::size_t, std::string_view item) { out.append(item); });
}

template <class element_type> inline constexpr bool is_encoded = requires { requires bare<element_type>::is_encoded; };
template <class element_type>
concept annotated = !is_encoded<element_type> && requires(const element_type& v) {
    typename element_type::underlying_type;
    v.get();
};

template <class element_type> inline constexpr bool is_optional = false;
template <class element_type> inline constexpr bool is_optional<std::optional<element_type>> = true;

template <class element_type> struct unwrap_type {
    using type = bare<element_type>;
};
template <annotated element_type> struct unwrap_type<element_type> {
    using type = typename unwrap_type<typename bare<element_type>::underlying_type>::type;
};
template <class element_type> using unwrapped = typename unwrap_type<element_type>::type;

template <class element_type> consteval auto is_nullable() -> bool {
    if constexpr (annotated<element_type>)
        return is_nullable<typename bare<element_type>::underlying_type>();
    else
        return is_optional<bare<element_type>>;
}

template <class member_pointer> struct member_traits;
template <class owner_type, class member_type> struct member_traits<member_type owner_type::*> {
    using record_type = owner_type;
    using field_type = member_type;
};

template <auto member_pointer> using record_of = typename member_traits<decltype(member_pointer)>::record_type;
template <auto member_pointer> using field_of = typename member_traits<decltype(member_pointer)>::field_type;
template <auto member_pointer> using value_of = unwrapped<field_of<member_pointer>>;

template <auto member_pointer> consteval auto member_ptr_name() -> std::string_view {
    constexpr std::string_view sig = __PRETTY_FUNCTION__;
    constexpr auto end = sig.rfind(']');
    constexpr auto sep = sig.rfind("::", end);
    static_assert(sep != std::string_view::npos && end != std::string_view::npos, "cannot deduce member name from pointer-to-member");
    return sig.substr(sep + 2, end - sep - 2);
}

template <std::size_t capacity_limit> struct const_buf {
    char data[capacity_limit]{};
    std::size_t len = 0;

    constexpr void append(char c) { data[len++] = c; }
    constexpr void append(std::string_view sv) {
        for (char c : sv)
            data[len++] = c;
    }
    constexpr void append_uint(std::size_t n) {
        char tmp[24]{};
        std::size_t k = 0;
        do {
            tmp[k++] = static_cast<char>('0' + (n % 10));
            n /= 10;
        } while (n > 0);
        while (k > 0)
            append(tmp[--k]);
    }
    constexpr void append_placeholder(dialect d, std::size_t one_based) {
        append(d == dialect::postgres ? '$' : '?');
        append_uint(one_based);
    }
    constexpr auto view() const noexcept -> std::string_view { return {data, len}; }
};

template <auto build_text> consteval auto freeze() {
    constexpr auto buf = build_text();
    meta::fixed_string<buf.len + 1> out = [&] {
        char arr[buf.len + 1]{};
        std::ranges::copy_n(buf.data, buf.len, arr);
        arr[buf.len] = '\0';
        return meta::fixed_string<buf.len + 1>{arr};
    }();
    return out;
}

template <class element_type> constexpr auto sql_type(dialect d) -> std::string_view {
    if constexpr (is_encoded<element_type> || std::same_as<bare<element_type>, bytes>)
        return d == dialect::postgres ? "BYTEA" : "BLOB";
    else if constexpr (annotated<element_type>)
        return sql_type<typename bare<element_type>::underlying_type>(d);
    else if constexpr (is_optional<bare<element_type>>)
        return sql_type<typename bare<element_type>::value_type>(d);
    else if constexpr (std::same_as<bare<element_type>, bool>)
        return d == dialect::postgres ? "BOOLEAN" : "INTEGER";
    else if constexpr (std::integral<bare<element_type>>)
        return d == dialect::postgres ? "BIGINT" : "INTEGER";
    else if constexpr (std::floating_point<bare<element_type>>)
        return d == dialect::postgres ? "DOUBLE PRECISION" : "REAL";
    else
        return "TEXT";
}

constexpr auto on_delete_sql(on_delete a) -> std::string_view {
    switch (a) {
    case on_delete::cascade:
        return " ON DELETE CASCADE";
    case on_delete::restrict_:
        return " ON DELETE RESTRICT";
    case on_delete::set_null:
        return " ON DELETE SET NULL";
    default:
        return "";
    }
}

inline void append_placeholder_rt(std::string& out, dialect d, std::size_t one_based) {
    out.push_back(d == dialect::postgres ? '$' : '?');
    out += std::to_string(one_based);
}
}

template <class table_type, auto... cols_type>
using selected_row = std::conditional_t<sizeof...(cols_type) == 0, typename table_type::record_type, std::tuple<detail::field_of<cols_type>...>>;

template <auto... cols_type> struct primary_key {
    static_assert(sizeof...(cols_type) >= 1, "primary_key requires at least one column");
    static constexpr bool is_pk_constraint = true;
    static constexpr std::size_t size = sizeof...(cols_type);
    static constexpr std::array<std::string_view, size> names{detail::member_ptr_name<cols_type>()...};
    using value_tuple = std::tuple<detail::value_of<cols_type>...>;
    template <class row_type> static auto of(const row_type& row) -> value_tuple { return {row.*cols_type...}; }

    template <class row_type> static consteval void verify() {
        static_assert((std::same_as<detail::record_of<cols_type>, row_type> && ...), "primary_key column must belong to table record");
    }
};

template <auto... cols_type> struct unique {
    static_assert(sizeof...(cols_type) >= 1, "unique constraint requires at least one column");
    static constexpr bool is_unique_constraint = true;
    static constexpr std::size_t size = sizeof...(cols_type);
    static constexpr std::array<std::string_view, size> names{detail::member_ptr_name<cols_type>()...};

    template <class row_type> static consteval void verify() {
        static_assert((std::same_as<detail::record_of<cols_type>, row_type> && ...), "unique column must belong to table record");
    }
};

template <auto column_pointer, class ref_table_type, auto ref_column_pointer, on_delete delete_action = on_delete::no_action> struct foreign_key {
    static constexpr bool is_fk_constraint = true;
    static constexpr std::string_view col_name = detail::member_ptr_name<column_pointer>();
    static constexpr std::string_view ref_table = ref_table_type::name;
    static constexpr std::string_view ref_col = detail::member_ptr_name<ref_column_pointer>();
    static constexpr on_delete action = delete_action;

    template <class row_type> static consteval void verify() {
        static_assert(std::same_as<detail::record_of<column_pointer>, row_type>, "foreign_key column must belong to table record");
        static_assert(std::same_as<detail::record_of<ref_column_pointer>, typename ref_table_type::record_type>,
                      "foreign_key target column must belong to RefTable");
        static_assert(std::same_as<detail::value_of<column_pointer>, detail::value_of<ref_column_pointer>>, "foreign_key column types must match");
    }
};

template <auto column_pointer> struct asc {
    static constexpr auto column = column_pointer;
    static constexpr std::string_view name = detail::member_ptr_name<column_pointer>();
    static constexpr sort_dir dir = sort_dir::asc;
};

template <auto column_pointer> struct desc {
    static constexpr auto column = column_pointer;
    static constexpr std::string_view name = detail::member_ptr_name<column_pointer>();
    static constexpr sort_dir dir = sort_dir::desc;
};

template <class... order_cols_type> struct index {
    static_assert(sizeof...(order_cols_type) >= 1, "index requires at least one column");
    static constexpr bool is_index_constraint = true;
    static constexpr std::size_t size = sizeof...(order_cols_type);
    static constexpr std::array<std::string_view, size> names{order_cols_type::name...};
    static constexpr std::array<sort_dir, size> dirs{order_cols_type::dir...};

    template <class row_type> static consteval void verify() {
        static_assert((std::same_as<detail::record_of<order_cols_type::column>, row_type> && ...), "index column must belong to table record");
    }
};

namespace detail {
template <class element_type> inline constexpr bool is_pk_c = requires { requires element_type::is_pk_constraint; };
template <class element_type> inline constexpr bool is_unique_c = requires { requires element_type::is_unique_constraint; };
template <class element_type> inline constexpr bool is_fk_c = requires { requires element_type::is_fk_constraint; };
template <class element_type> inline constexpr bool is_index_c = requires { requires element_type::is_index_constraint; };

template <class... component_types> struct find_pk_constraint;
template <> struct find_pk_constraint<> {
    using type = void;
};
template <class first_parameter, class... rest_type> struct find_pk_constraint<first_parameter, rest_type...> {
    using type = std::conditional_t<is_pk_c<first_parameter>, first_parameter, typename find_pk_constraint<rest_type...>::type>;
};
}

template <meta::fixed_string declared_name, class row_type, class... constraints_type> struct table {
    using record_type = row_type;
    using pk_constraint = typename detail::find_pk_constraint<constraints_type...>::type;
    static_assert(!std::is_void_v<pk_constraint>, "sql::table requires a sql::primary_key<...> constraint");

    static constexpr std::string_view name = declared_name.view();
    static constexpr std::size_t arity = std::tuple_size_v<decltype(meta::members(std::declval<row_type&>()))>;
    static constexpr auto columns = []<std::size_t... position_index>(std::index_sequence<position_index...>) {
        return std::array<std::string_view, arity>{meta::member_name<row_type, position_index>()...};
    }(std::make_index_sequence<arity>{});

    static consteval auto verify_all() -> bool {
        (constraints_type::template verify<row_type>(), ...);
        return true;
    }
    static_assert(verify_all());

    static constexpr auto is_pk_col(std::string_view col) -> bool { return std::ranges::contains(pk_constraint::names, col); }

    template <dialect descriptor_type>
    static constexpr auto ddl_fixed = detail::freeze<[] {
        detail::const_buf<4096> q{};
        q.append("CREATE TABLE IF NOT EXISTS ");
        q.append(name);
        q.append(" (");
        using tuple_t = decltype(meta::members(std::declval<row_type&>()));
        [&]<std::size_t... position_index>(std::index_sequence<position_index...>) {
            auto add_col = [&]<std::size_t idx_type>() {
                using callable_type = detail::bare<std::tuple_element_t<idx_type, tuple_t>>;
                if constexpr (idx_type > 0)
                    q.append(", ");
                q.append(columns[idx_type]);
                q.append(' ');
                q.append(detail::sql_type<callable_type>(descriptor_type));
                if constexpr (!detail::is_nullable<callable_type>())
                    q.append(" NOT NULL");
            };
            (add_col.template operator()<position_index>(), ...);
        }(std::make_index_sequence<arity>{});

        q.append(", PRIMARY KEY (");
        detail::join(q, pk_constraint::names, ", ");
        q.append(')');

        auto add_constraint = [&]<class component_type>() {
            if constexpr (detail::is_unique_c<component_type>) {
                q.append(", UNIQUE (");
                detail::join(q, component_type::names, ", ");
                q.append(')');
            } else if constexpr (detail::is_fk_c<component_type>) {
                q.append(", FOREIGN KEY (");
                q.append(component_type::col_name);
                q.append(") REFERENCES ");
                q.append(component_type::ref_table);
                q.append('(');
                q.append(component_type::ref_col);
                q.append(')');
                q.append(detail::on_delete_sql(component_type::action));
            }
        };
        (add_constraint.template operator()<constraints_type>(), ...);

        q.append(')');
        return q;
    }>();

    template <class idx_type>
    static constexpr auto index_ddl_fixed = detail::freeze<[] {
        detail::const_buf<1024> q{};
        q.append("CREATE INDEX IF NOT EXISTS idx_");
        q.append(name);
        for (const auto column : idx_type::names) {
            q.append('_');
            q.append(column);
        }
        q.append(" ON ");
        q.append(name);
        q.append(" (");
        detail::join(q, std::views::zip(idx_type::names, idx_type::dirs), ", ", [&](std::size_t, const auto& entry) {
            const auto& [column, direction] = entry;
            q.append(column);
            if (direction == sort_dir::desc)
                q.append(" DESC");
        });
        q.append(')');
        return q;
    }>();

    static constexpr auto select_all_fixed = detail::freeze<[] {
        detail::const_buf<2048> q{};
        q.append("SELECT ");
        detail::join(q, columns, ", ");
        q.append(" FROM ");
        q.append(name);
        return q;
    }>();

    template <dialect descriptor_type>
    static constexpr auto select_by_pk_fixed = detail::freeze<[] {
        detail::const_buf<2048> q{};
        q.append(select_all_fixed.view());
        q.append(" WHERE ");
        detail::join(q, pk_constraint::names, " AND ", [&](std::size_t position, std::string_view column) {
            q.append(column);
            q.append(" = ");
            q.append_placeholder(descriptor_type, position + 1);
        });
        return q;
    }>();

    template <dialect descriptor_type>
    static constexpr auto upsert_fixed = detail::freeze<[] {
        detail::const_buf<4096> q{};
        q.append("INSERT INTO ");
        q.append(name);
        q.append(" (");
        detail::join(q, columns, ", ");
        q.append(") VALUES (");
        using tuple_t = decltype(meta::members(std::declval<row_type&>()));
        [&]<std::size_t... position_index>(std::index_sequence<position_index...>) {
            auto add_val = [&]<std::size_t idx_type>() {
                using callable_type = detail::bare<std::tuple_element_t<idx_type, tuple_t>>;
                if constexpr (idx_type > 0)
                    q.append(", ");
                q.append_placeholder(descriptor_type, idx_type + 1);
            };
            (add_val.template operator()<position_index>(), ...);
        }(std::make_index_sequence<arity>{});
        q.append(") ON CONFLICT(");
        detail::join(q, pk_constraint::names, ", ");
        if (std::ranges::all_of(columns, [](std::string_view column) { return is_pk_col(column); })) {
            q.append(") DO NOTHING");
            return q;
        }
        q.append(") DO UPDATE SET ");
        detail::join(q, columns | std::views::filter([](std::string_view column) { return !is_pk_col(column); }), ", ",
                     [&](std::size_t, std::string_view column) {
                         q.append(column);
                         q.append(" = EXCLUDED.");
                         q.append(column);
                     });
        return q;
    }>();

    template <dialect descriptor_type>
    static constexpr auto delete_by_pk_fixed = detail::freeze<[] {
        detail::const_buf<1024> q{};
        q.append("DELETE FROM ");
        q.append(name);
        q.append(" WHERE ");
        detail::join(q, pk_constraint::names, " AND ", [&](std::size_t position, std::string_view column) {
            q.append(column);
            q.append(" = ");
            q.append_placeholder(descriptor_type, position + 1);
        });
        return q;
    }>();

    template <dialect descriptor_type> static constexpr auto ddl() noexcept -> std::string_view { return ddl_fixed<descriptor_type>.view(); }
    static constexpr auto select_all_sql() noexcept -> std::string_view { return select_all_fixed.view(); }
    template <dialect descriptor_type> static constexpr auto select_by_pk_sql() noexcept -> std::string_view {
        return select_by_pk_fixed<descriptor_type>.view();
    }
    template <dialect descriptor_type> static constexpr auto upsert_sql() noexcept -> std::string_view { return upsert_fixed<descriptor_type>.view(); }
    template <dialect descriptor_type> static constexpr auto delete_by_pk_sql() noexcept -> std::string_view {
        return delete_by_pk_fixed<descriptor_type>.view();
    }

    template <class callable_type> static void for_each_index_ddl(callable_type&& fn) {
        auto visit = [&]<class component_type>() {
            if constexpr (detail::is_index_c<component_type>)
                fn(index_ddl_fixed<component_type>.view());
        };
        (visit.template operator()<constraints_type>(), ...);
    }
};

template <class second_type>
concept param_binder = requires(second_type& b, std::size_t i, std::int64_t iv, double dv, bool bv, std::string_view sv) {
    b.bind_null(i);
    b.bind_int64(i, iv);
    b.bind_double(i, dv);
    b.bind_bool(i, bv);
    b.bind_text(i, sv);
    b.bind_bytes(i, sv);
};

template <class result_type>
concept row_reader = requires(const result_type& r, std::size_t i) {
    { r.is_null(i) } -> std::convertible_to<bool>;
    { r.int64(i) } -> std::convertible_to<std::int64_t>;
    { r.real(i) } -> std::convertible_to<double>;
    { r.boolean(i) } -> std::convertible_to<bool>;
    { r.text(i) } -> std::convertible_to<std::string_view>;
    { r.bytes(i) } -> std::convertible_to<std::string>;
};

template <param_binder binder_type, class element_type> void bind_value(binder_type& b, std::size_t index, const element_type& value) {
    using bare_type = detail::bare<element_type>;
    if constexpr (std::same_as<bare_type, bytes>)
        b.bind_bytes(index, value.data);
    else if constexpr (detail::is_encoded<bare_type>)
        b.bind_bytes(index, canonical::write(value.get()));
    else if constexpr (detail::annotated<bare_type>)
        bind_value(b, index, value.get());
    else if constexpr (detail::is_optional<bare_type>)
        if (!value)
            b.bind_null(index);
        else
            bind_value(b, index, *value);
    else if constexpr (std::same_as<bare_type, bool>)
        b.bind_bool(index, value);
    else if constexpr (std::is_enum_v<bare_type>)
        b.bind_text(index, meta::name(value));
    else if constexpr (std::integral<bare_type>)
        b.bind_int64(index, static_cast<std::int64_t>(value));
    else if constexpr (std::floating_point<bare_type>)
        b.bind_double(index, static_cast<double>(value));
    else if constexpr (std::convertible_to<const bare_type&, std::string_view>)
        b.bind_text(index, std::string_view{value});
    else
        static_assert(sizeof(bare_type) == 0, "unsupported SQL parameter type");
}

template <param_binder binder_type, class row_type> void bind_record(binder_type& b, const row_type& rec) {
    meta::for_each_member(rec, [&]<std::size_t position_index>(const auto& field) { bind_value(b, position_index, field); });
}

template <class element_type, row_reader reader_type> void decode_value(const reader_type& r, std::size_t index, element_type& out) {
    using bare_type = detail::bare<element_type>;
    if constexpr (std::same_as<bare_type, bytes>) {
        out.data = r.bytes(index);
    } else if constexpr (detail::is_encoded<bare_type>) {
        auto parsed = canonical::read<typename bare_type::underlying_type>(r.bytes(index));
        if (!parsed)
            throw std::runtime_error("expected an encoded column to hold its declared value");
        out.get() = std::move(*parsed);
    } else if constexpr (detail::annotated<bare_type>) {
        decode_value(r, index, out.get());
    } else if constexpr (detail::is_optional<bare_type>) {
        if (r.is_null(index)) {
            out.reset();
        } else {
            typename bare_type::value_type inner{};
            decode_value(r, index, inner);
            out = std::move(inner);
        }
    } else if constexpr (std::same_as<bare_type, bool>) {
        out = r.boolean(index);
    } else if constexpr (std::is_enum_v<bare_type>) {
        auto parsed = meta::parse<bare_type>(r.text(index));
        if (!parsed)
            throw std::runtime_error("expected an enum column to name a known enumerator");
        out = *parsed;
    } else if constexpr (std::integral<bare_type>) {
        out = static_cast<bare_type>(r.int64(index));
    } else if constexpr (std::floating_point<bare_type>) {
        out = static_cast<bare_type>(r.real(index));
    } else if constexpr (std::same_as<bare_type, std::string>) {
        auto sv = r.text(index);
        out.assign(sv.data(), sv.size());
    } else {
        static_assert(sizeof(bare_type) == 0, "unsupported SQL column type");
    }
}

template <class row_type, row_reader reader_type> auto decode_row(const reader_type& r) -> row_type {
    row_type out{};
    meta::for_each_member(out, [&]<std::size_t position_index>(auto& field) { decode_value(r, position_index, field); });
    return out;
}

template <auto... cols_type, row_reader reader_type> auto decode_projection(const reader_type& r) -> std::tuple<detail::field_of<cols_type>...> {
    std::tuple<detail::field_of<cols_type>...> out{};
    [&]<std::size_t... position_index>(std::index_sequence<position_index...>) {
        (decode_value(r, position_index, std::get<position_index>(out)), ...);
    }(std::make_index_sequence<sizeof...(cols_type)>{});
    return out;
}

template <auto column_pointer, meta::fixed_string op_type, class mapped_type> struct comparison_expr {
    static constexpr std::string_view col = detail::member_ptr_name<column_pointer>();
    static constexpr std::string_view op = op_type.view();
    mapped_type value;

    auto param_count() const noexcept -> std::size_t { return 1; }
    void render(std::string& out, dialect d, std::size_t& idx) const {
        out += col;
        out += op;
        detail::append_placeholder_rt(out, d, ++idx);
    }
    template <param_binder second_type> void bind(second_type& b, std::size_t& idx) const { bind_value(b, idx++, value); }
};

template <auto column_pointer, class element_type> struct in_expr {
    static constexpr std::string_view col = detail::member_ptr_name<column_pointer>();
    std::span<const element_type> values;

    auto param_count() const noexcept -> std::size_t { return values.size(); }
    void render(std::string& out, dialect d, std::size_t& idx) const {
        if (values.empty()) {
            out += "1 = 0";
            return;
        }
        out += col;
        out += " IN (";
        detail::join(out, values, ", ", [&](std::size_t, const element_type&) { detail::append_placeholder_rt(out, d, ++idx); });
        out += ')';
    }
    template <param_binder second_type> void bind(second_type& b, std::size_t& idx) const {
        for (const auto& v : values)
            bind_value(b, idx++, v);
    }
};

template <meta::fixed_string sep_type, class... exprs_type> struct logical_expr {
    std::tuple<exprs_type...> items;

    auto param_count() const noexcept -> std::size_t {
        return std::apply([](const auto&... e) { return (e.param_count() + ... + 0); }, items);
    }
    void render(std::string& out, dialect d, std::size_t& idx) const {
        out += '(';
        std::size_t k = 0;
        std::apply(
            [&](const auto&... e) {
                auto emit = [&](const auto& item) {
                    if (k++ > 0)
                        out += sep_type.view();
                    item.render(out, d, idx);
                };
                (emit(e), ...);
            },
            items);
        out += ')';
    }
    template <param_binder second_type> void bind(second_type& b, std::size_t& idx) const {
        std::apply([&](const auto&... e) { (e.bind(b, idx), ...); }, items);
    }
};

struct always_true {
    auto param_count() const noexcept -> std::size_t { return 0; }
    void render(std::string&, dialect, std::size_t&) const {}
    template <param_binder second_type> void bind(second_type&, std::size_t&) const {}
};

template <auto column_pointer, class mapped_type> auto eq(mapped_type&& v) {
    return comparison_expr<column_pointer, " = ", std::decay_t<mapped_type>>{std::forward<mapped_type>(v)};
}
template <auto column_pointer, class mapped_type> auto ne(mapped_type&& v) {
    return comparison_expr<column_pointer, " <> ", std::decay_t<mapped_type>>{std::forward<mapped_type>(v)};
}
template <auto column_pointer, class mapped_type> auto lt(mapped_type&& v) {
    return comparison_expr<column_pointer, " < ", std::decay_t<mapped_type>>{std::forward<mapped_type>(v)};
}
template <auto column_pointer, class mapped_type> auto le(mapped_type&& v) {
    return comparison_expr<column_pointer, " <= ", std::decay_t<mapped_type>>{std::forward<mapped_type>(v)};
}
template <auto column_pointer, class mapped_type> auto gt(mapped_type&& v) {
    return comparison_expr<column_pointer, " > ", std::decay_t<mapped_type>>{std::forward<mapped_type>(v)};
}
template <auto column_pointer, class mapped_type> auto ge(mapped_type&& v) {
    return comparison_expr<column_pointer, " >= ", std::decay_t<mapped_type>>{std::forward<mapped_type>(v)};
}
template <auto column_pointer, class element_type> auto in(std::span<const element_type> values) { return in_expr<column_pointer, element_type>{values}; }
template <auto column_pointer, class element_type> auto in(const std::vector<element_type>& values) {
    return in_expr<column_pointer, element_type>{std::span<const element_type>{values}};
}
template <class... exprs_type> auto and_(exprs_type&&... e) { return logical_expr<" AND ", std::decay_t<exprs_type>...>{{std::forward<exprs_type>(e)...}}; }
template <class... exprs_type> auto or_(exprs_type&&... e) { return logical_expr<" OR ", std::decay_t<exprs_type>...>{{std::forward<exprs_type>(e)...}}; }

template <auto column_pointer, class mapped_type> struct assignment {
    static constexpr auto column = column_pointer;
    static constexpr std::string_view col = detail::member_ptr_name<column_pointer>();
    mapped_type value;

    void render(std::string& out, dialect d, std::size_t& idx) const {
        out += col;
        out += " = ";
        detail::append_placeholder_rt(out, d, ++idx);
    }
    template <param_binder second_type> void bind(second_type& b, std::size_t& idx) const { bind_value(b, idx++, value); }
};

template <auto column_pointer, class mapped_type> auto set(mapped_type&& v) {
    return assignment<column_pointer, std::decay_t<mapped_type>>{std::forward<mapped_type>(v)};
}

template <class... order_cols_type> struct order_by {
    static void render(std::string& out) {
        if constexpr (sizeof...(order_cols_type) > 0) {
            out += " ORDER BY ";
            std::size_t i = 0;
            auto emit = [&]<class option_type>() {
                if (i++ > 0)
                    out += ", ";
                out += option_type::name;
                if constexpr (option_type::dir == sort_dir::desc)
                    out += " DESC";
            };
            (emit.template operator()<order_cols_type>(), ...);
        }
    }
};

struct query_options {
    std::optional<std::size_t> limit{};
    std::optional<std::size_t> offset{};
};

template <class table_type> struct delta {
    std::span<const typename table_type::record_type> put{};
    std::span<const typename table_type::pk_constraint::value_tuple> drop{};
};

}
