export module storage;
import std;
export import sql;
export import :sqlite;
export import :postgres;
export import :selected;

export namespace storage {

struct options {
    std::string path = "state/fughetta.sqlite";
    std::string dsn{};
    std::uint32_t pool_size = 8;
    friend auto operator==(const options&, const options&) -> bool = default;
};

inline auto open(std::type_identity<sqlite_backend>, const options& opts) -> sqlite_backend { return sqlite_backend{opts.path, opts.pool_size}; }
inline auto open(std::type_identity<postgres_backend>, const options& opts) -> postgres_backend {
    if (opts.dsn.empty())
        throw std::invalid_argument("storage.dsn must be set for the PostgreSQL driver");
    return postgres_backend{opts.dsn, opts.pool_size};
}

struct reset {};

template <class table_type> struct key {
    typename table_type::pk_constraint::value_tuple columns{};
    friend auto operator<=>(const key&, const key&) -> std::strong_ordering = default;
};

template <class... tables_type> using change = std::variant<reset, typename tables_type::record_type..., key<tables_type>...>;

template <class backend_type> class basic_database {
public:
    using backend = backend_type;
    explicit basic_database(const options& opts) : backend_(open(std::type_identity<backend_type>{}, opts)) {}
    static constexpr auto dialect() noexcept -> sql::dialect { return backend_type::dialect; }

    template <class... tables_type> void migrate() { (backend_.template migrate<tables_type>(), ...); }

    template <class table_type> void upsert(const typename table_type::record_type& rec) { backend_.template upsert<table_type>(rec); }

    template <class... tables_type> void batch_upsert(std::span<const typename tables_type::record_type>... records) {
        backend_.template batch_upsert<tables_type...>(records...);
    }

    template <class... tables_type, class listed_type> void apply(std::span<const change<tables_type...>> batch, const listed_type& listed) {
        std::tuple<std::map<key<tables_type>, std::optional<typename tables_type::record_type>>...> last;
        bool cleared = false;
        for (const auto& item : batch) {
            if (std::holds_alternative<reset>(item)) {
                cleared = true;
                std::apply([](auto&... rows) { (rows.clear(), ...); }, last);
                continue;
            }
            const auto fold = [&]<class table_type>(std::type_identity<table_type>) {
                using record_type = typename table_type::record_type;
                auto& rows = std::get<std::map<key<table_type>, std::optional<record_type>>>(last);
                if (std::holds_alternative<record_type>(item))
                    rows.insert_or_assign({table_type::pk_constraint::of(std::get<record_type>(item))}, std::get<record_type>(item));
                else if (std::holds_alternative<key<table_type>>(item))
                    rows.insert_or_assign(std::get<key<table_type>>(item), std::nullopt);
            };
            (fold(std::type_identity<tables_type>{}), ...);
        }
        const auto settle = [&]<class table_type>(std::type_identity<table_type>) {
            auto& rows = std::get<std::map<key<table_type>, std::optional<typename table_type::record_type>>>(last);
            if (cleared)
                for (const auto& stale : listed(std::type_identity<table_type>{}))
                    rows.try_emplace({table_type::pk_constraint::of(stale)}, std::nullopt);
            std::pair<std::vector<typename table_type::record_type>, std::vector<typename table_type::pk_constraint::value_tuple>> out;
            for (auto& [name, row] : rows)
                if (row)
                    out.first.push_back(std::move(*row));
                else
                    out.second.push_back(name.columns);
            return out;
        };
        const auto sets = std::make_tuple(settle(std::type_identity<tables_type>{})...);
        std::apply([&](const auto&... set) { backend_.write(sql::delta<tables_type>{.put = set.first, .drop = set.second}...); }, sets);
    }

    template <class table_type, class... keys_type> auto find(const keys_type&... keys) -> std::optional<typename table_type::record_type> {
        return backend_.template find<table_type>(keys...);
    }

    template <class table_type> auto list() -> std::vector<typename table_type::record_type> { return backend_.template list<table_type>(); }

    template <class table_type, class... keys_type> void erase(const keys_type&... keys) { backend_.template erase<table_type>(keys...); }

    template <class table_type, auto... cols_type, class where_type = sql::always_true, class order_type = sql::order_by<>>
    auto select(const where_type& where = {}, order_type order = {}, sql::query_options opts = {}) -> std::vector<sql::selected_row<table_type, cols_type...>> {
        return backend_.template select<table_type, cols_type...>(where, order, opts);
    }

    template <class table_type, class where_type> void erase_where(const where_type& where) { backend_.template erase_where<table_type>(where); }

    template <class table_type, class where_type, class... assignments_type> void update(const where_type& where, const assignments_type&... sets) {
        backend_.template update<table_type>(where, sets...);
    }

private:
    backend_type backend_;
};

using database = basic_database<selected_backend>;

}
