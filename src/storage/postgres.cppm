export module storage:postgres;
import std;
import postgres;
import sql;

namespace storage {

[[noreturn]] void refuse(std::string_view expected, std::string_view detail) { throw std::runtime_error(std::format("expected {}: {}", expected, detail)); }

}

export namespace storage {

class postgres_backend {
public:
    static constexpr sql::dialect dialect = sql::dialect::postgres;

    explicit postgres_backend(std::string dsn, std::size_t pool_size = 8)
        : state_(std::make_shared<pool_state>(std::move(dsn), std::max<std::size_t>(1, pool_size))) {}

    void exec_ddl(std::string_view query) {
        auto conn = acquire();
        exec_simple(*conn, query);
    }

    template <class table_type> void migrate() {
        auto conn = acquire();
        exec_simple(*conn, table_type::template ddl<dialect>());
        table_type::for_each_index_ddl([&](std::string_view idx_sql) { exec_simple(*conn, idx_sql); });
    }

    template <class table_type> void upsert(const typename table_type::record_type& rec) {
        auto conn = acquire();
        const auto& name = prepare_static(*conn, table_type::template upsert_sql<dialect>());
        binder b{table_type::arity};
        sql::bind_record(b, rec);
        result_ptr res{PQexecPrepared(conn->raw.get(), name.c_str(), static_cast<int>(b.values.size()), b.values.data(), b.lengths.data(), nullptr, 0)};
        const auto st = PQresultStatus(res.get());
        if (st != postgres::command_ok && st != postgres::tuples_ok)
            refuse("a postgres upsert to succeed", PQerrorMessage(conn->raw.get()));
    }

    template <class... tables_type> void batch_upsert(std::span<const typename tables_type::record_type>... records) {
        write(sql::delta<tables_type>{.put = records}...);
    }

    template <class... tables_type> void write(const sql::delta<tables_type>&... deltas) {
        const auto total = ((deltas.put.size() + deltas.drop.size()) + ...);
        if (total == 0)
            return;
        auto conn = acquire();
        const std::array puts{std::cref(prepare_static(*conn, tables_type::template upsert_sql<dialect>()))...};
        const std::array drops{std::cref(prepare_static(*conn, tables_type::template delete_by_pk_sql<dialect>()))...};
        exec_simple(*conn, "BEGIN");
        struct pipeline_guard {
            connection& conn;
            bool committed = false;
            ~pipeline_guard() {
                if (committed || !conn.raw)
                    return;
                if (PQpipelineStatus(conn.raw.get()) != postgres::pipeline_off)
                    (void)PQexitPipelineMode(conn.raw.get());
                if (PQpipelineStatus(conn.raw.get()) == postgres::pipeline_off && PQtransactionStatus(conn.raw.get()) != postgres::trans_idle)
                    result_ptr ignored{PQexec(conn.raw.get(), "ROLLBACK")};
            }
        } guard{*conn};
        if (PQenterPipelineMode(conn->raw.get()) != 1)
            throw std::runtime_error("expected the postgres connection to enter pipeline mode");
        const auto send = [&](const std::string& name, const binder& b) {
            if (PQsendQueryPrepared(conn->raw.get(), name.c_str(), static_cast<int>(b.values.size()), b.values.data(), b.lengths.data(), nullptr, 0) != 1)
                refuse("a postgres batch to be sent", PQerrorMessage(conn->raw.get()));
        };
        std::size_t table = 0;
        const auto queue = [&]<class table_type>(const sql::delta<table_type>& delta) {
            for (const auto& rec : delta.put) {
                binder b{table_type::arity};
                sql::bind_record(b, rec);
                send(puts[table], b);
            }
            for (const auto& key : delta.drop) {
                binder b{table_type::pk_constraint::size};
                std::apply(
                    [&](const auto&... columns) {
                        std::size_t idx = 0;
                        (sql::bind_value(b, idx++, columns), ...);
                    },
                    key);
                send(drops[table], b);
            }
            ++table;
        };
        (queue(deltas), ...);
        if (PQpipelineSync(conn->raw.get()) != 1)
            refuse("a postgres pipeline to synchronize", PQerrorMessage(conn->raw.get()));

        std::string err;
        for (std::size_t i = 0; i < total; ++i) {
            result_ptr row{PQgetResult(conn->raw.get())};
            if (!row)
                throw std::runtime_error("expected a postgres pipeline result for every queued row");
            if (PQresultStatus(row.get()) != postgres::command_ok && err.empty())
                err = PQresultErrorMessage(row.get());
            if (result_ptr next{PQgetResult(conn->raw.get())}; next)
                throw std::runtime_error("expected one postgres pipeline result per queued row");
        }
        result_ptr sync{PQgetResult(conn->raw.get())};
        if (!sync || PQresultStatus(sync.get()) != postgres::pipeline_sync || PQexitPipelineMode(conn->raw.get()) != 1)
            refuse("a postgres pipeline to finish", PQerrorMessage(conn->raw.get()));
        if (!err.empty())
            refuse("a postgres batch write to succeed", err);
        exec_simple(*conn, "COMMIT");
        guard.committed = true;
    }

    template <class table_type, class... keys_type> auto find(const keys_type&... keys) -> std::optional<typename table_type::record_type> {
        static_assert(sizeof...(keys_type) == table_type::pk_constraint::size, "find key count must match table primary_key arity");
        auto conn = acquire();
        const auto& name = prepare_static(*conn, table_type::template select_by_pk_sql<dialect>());
        binder b{sizeof...(keys_type)};
        std::size_t idx = 0;
        (sql::bind_value(b, idx++, keys), ...);
        result_ptr res{PQexecPrepared(conn->raw.get(), name.c_str(), static_cast<int>(sizeof...(keys_type)), b.values.data(), b.lengths.data(), nullptr, 0)};
        if (PQresultStatus(res.get()) != postgres::tuples_ok)
            refuse("a postgres lookup to succeed", PQerrorMessage(conn->raw.get()));
        if (PQntuples(res.get()) == 0)
            return std::nullopt;
        reader r{*res, 0};
        return sql::decode_row<typename table_type::record_type>(r);
    }

    template <class table_type> auto list() -> std::vector<typename table_type::record_type> {
        auto conn = acquire();
        const auto& name = prepare_static(*conn, table_type::select_all_sql());
        result_ptr res{PQexecPrepared(conn->raw.get(), name.c_str(), 0, nullptr, nullptr, nullptr, 0)};
        if (PQresultStatus(res.get()) != postgres::tuples_ok)
            refuse("a postgres listing to succeed", PQerrorMessage(conn->raw.get()));
        const auto rows = PQntuples(res.get());
        std::vector<typename table_type::record_type> out;
        out.reserve(static_cast<std::size_t>(rows));
        for (int row = 0; row < rows; ++row) {
            reader r{*res, row};
            out.push_back(sql::decode_row<typename table_type::record_type>(r));
        }
        return out;
    }

    template <class table_type, class... keys_type> void erase(const keys_type&... keys) {
        static_assert(sizeof...(keys_type) == table_type::pk_constraint::size, "erase key count must match table primary_key arity");
        auto conn = acquire();
        const auto& name = prepare_static(*conn, table_type::template delete_by_pk_sql<dialect>());
        binder b{sizeof...(keys_type)};
        std::size_t idx = 0;
        (sql::bind_value(b, idx++, keys), ...);
        result_ptr res{PQexecPrepared(conn->raw.get(), name.c_str(), static_cast<int>(sizeof...(keys_type)), b.values.data(), b.lengths.data(), nullptr, 0)};
        if (PQresultStatus(res.get()) != postgres::command_ok)
            refuse("a postgres delete to succeed", PQerrorMessage(conn->raw.get()));
    }

    template <class table_type, auto... cols_type, class where_type = sql::always_true, class order_type = sql::order_by<>>
    auto select(const where_type& where = {}, order_type = {}, sql::query_options opts = {}) -> std::vector<sql::selected_row<table_type, cols_type...>> {
        using row_t = sql::selected_row<table_type, cols_type...>;
        std::string q = "SELECT ";
        if constexpr (sizeof...(cols_type) == 0) {
            sql::detail::join(q, table_type::columns, ", ");
        } else {
            std::size_t i = 0;
            auto emit_col = [&]<auto component_type>() {
                if (i++ > 0)
                    q += ", ";
                q += sql::detail::member_ptr_name<component_type>();
            };
            (emit_col.template operator()<cols_type>(), ...);
        }
        q += " FROM ";
        q += table_type::name;

        std::size_t placeholder = 0;
        if constexpr (!std::same_as<where_type, sql::always_true>) {
            q += " WHERE ";
            where.render(q, dialect, placeholder);
        }
        order_type::render(q);
        if (opts.limit)
            q += std::format(" LIMIT {}", *opts.limit);
        if (opts.offset)
            q += std::format(" OFFSET {}", *opts.offset);

        auto conn = acquire();
        binder b{where.param_count()};
        std::size_t bind_idx = 0;
        where.bind(b, bind_idx);
        result_ptr res{PQexecParams(conn->raw.get(), q.c_str(), static_cast<int>(b.values.size()), nullptr, b.values.data(), b.lengths.data(), nullptr, 0)};
        if (PQresultStatus(res.get()) != postgres::tuples_ok)
            refuse("a postgres select to succeed", PQerrorMessage(conn->raw.get()));

        const auto rows = PQntuples(res.get());
        std::vector<row_t> out;
        out.reserve(static_cast<std::size_t>(rows));
        for (int row = 0; row < rows; ++row) {
            reader r{*res, row};
            if constexpr (sizeof...(cols_type) == 0)
                out.push_back(sql::decode_row<typename table_type::record_type>(r));
            else
                out.push_back(sql::decode_projection<cols_type...>(r));
        }
        return out;
    }

    template <class table_type, class where_type> void erase_where(const where_type& where) {
        std::string q = "DELETE FROM ";
        q += table_type::name;
        q += " WHERE ";
        std::size_t placeholder = 0;
        where.render(q, dialect, placeholder);

        auto conn = acquire();
        binder b{where.param_count()};
        std::size_t bind_idx = 0;
        where.bind(b, bind_idx);
        result_ptr res{PQexecParams(conn->raw.get(), q.c_str(), static_cast<int>(b.values.size()), nullptr, b.values.data(), b.lengths.data(), nullptr, 0)};
        if (PQresultStatus(res.get()) != postgres::command_ok)
            refuse("a postgres delete to succeed", PQerrorMessage(conn->raw.get()));
    }

    template <class table_type, class where_type, class... assignments_type> void update(const where_type& where, const assignments_type&... sets) {
        static_assert(sizeof...(assignments_type) >= 1, "update requires at least one sql::set<&col>(val)");
        std::string q = "UPDATE ";
        q += table_type::name;
        q += " SET ";
        std::size_t placeholder = 0;
        std::size_t assignment = 0;
        auto emit_set = [&](const auto& a) {
            if (assignment++ > 0)
                q += ", ";
            a.render(q, dialect, placeholder);
        };
        (emit_set(sets), ...);
        if constexpr (!std::same_as<where_type, sql::always_true>) {
            q += " WHERE ";
            where.render(q, dialect, placeholder);
        }

        auto conn = acquire();
        binder b{sizeof...(assignments_type) + where.param_count()};
        std::size_t bind_idx = 0;
        (sets.bind(b, bind_idx), ...);
        where.bind(b, bind_idx);
        result_ptr res{PQexecParams(conn->raw.get(), q.c_str(), static_cast<int>(b.values.size()), nullptr, b.values.data(), b.lengths.data(), nullptr, 0)};
        if (PQresultStatus(res.get()) != postgres::command_ok)
            refuse("a postgres update to succeed", PQerrorMessage(conn->raw.get()));
    }

private:
    struct result_deleter {
        void operator()(PGresult* r) const noexcept {
            if (r)
                PQclear(r);
        }
    };
    using result_ptr = std::unique_ptr<PGresult, result_deleter>;

    struct connection {
        struct finisher {
            void operator()(PGconn* opened) const noexcept { PQfinish(opened); }
        };
        std::unique_ptr<PGconn, finisher> raw;
        std::unordered_map<std::string_view, std::string> prepared{};
        std::uint64_t next_stmt = 0;

        explicit connection(const std::string& dsn) : raw(PQconnectdb(dsn.c_str())) {
            if (!raw || PQstatus(raw.get()) != postgres::connection_ok)
                refuse("a postgres connection to open", raw ? PQerrorMessage(raw.get()) : "out of memory");
        }
        connection(const connection&) = delete;
    };

    struct pool_state {
        std::string dsn;
        std::size_t max_size;
        std::size_t created = 0;
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::unique_ptr<connection>> idle;

        pool_state(std::string d, std::size_t n) : dsn(std::move(d)), max_size(n) {}
    };

    struct leased_connection {
        std::shared_ptr<pool_state> pool;
        std::unique_ptr<connection> conn;

        auto operator->() const noexcept -> const std::unique_ptr<connection>& { return conn; }
        auto operator*() const noexcept -> connection& { return *conn; }

        ~leased_connection() {
            if (!conn || !pool)
                return;
            std::lock_guard lock(pool->mutex);
            if (conn->raw && PQstatus(conn->raw.get()) == postgres::connection_ok && PQpipelineStatus(conn->raw.get()) == postgres::pipeline_off &&
                PQtransactionStatus(conn->raw.get()) == postgres::trans_idle) {
                pool->idle.push_back(std::move(conn));
            } else {
                conn.reset();
                if (pool->created > 0)
                    --pool->created;
            }
            pool->cv.notify_one();
        }
    };

    auto acquire() -> leased_connection {
        std::unique_ptr<connection> c;
        {
            std::unique_lock lock(state_->mutex);
            state_->cv.wait(lock, [&] { return !state_->idle.empty() || state_->created < state_->max_size; });
            if (!state_->idle.empty()) {
                c = std::move(state_->idle.front());
                state_->idle.pop_front();
            } else {
                ++state_->created;
            }
        }
        if (!c) {
            try {
                c = std::make_unique<connection>(state_->dsn);
            } catch (...) {
                std::lock_guard lock(state_->mutex);
                if (state_->created > 0)
                    --state_->created;
                state_->cv.notify_one();
                throw;
            }
        } else if (PQstatus(c->raw.get()) != postgres::connection_ok) {
            PQreset(c->raw.get());
            c->prepared.clear();
            if (PQstatus(c->raw.get()) != postgres::connection_ok) {
                const std::string err = PQerrorMessage(c->raw.get());
                c.reset();
                {
                    std::lock_guard lock(state_->mutex);
                    if (state_->created > 0)
                        --state_->created;
                    state_->cv.notify_one();
                }
                refuse("a postgres connection to reset", err);
            }
        }
        return leased_connection{state_, std::move(c)};
    }

    static void exec_simple(connection& conn, std::string_view query) {
        std::string nul{query};
        result_ptr res{PQexec(conn.raw.get(), nul.c_str())};
        const auto st = PQresultStatus(res.get());
        if (st != postgres::command_ok && st != postgres::tuples_ok)
            refuse("a postgres statement to run", PQerrorMessage(conn.raw.get()));
    }

    static auto prepare_static(connection& conn, std::string_view static_sql) -> const std::string& {
        if (auto it = conn.prepared.find(static_sql); it != conn.prepared.end())
            return it->second;
        auto name = std::format("fg_{}", ++conn.next_stmt);
        std::string nul{static_sql};
        result_ptr res{PQprepare(conn.raw.get(), name.c_str(), nul.c_str(), 0, nullptr)};
        if (PQresultStatus(res.get()) != postgres::command_ok)
            refuse("a postgres statement to prepare", PQerrorMessage(conn.raw.get()));
        return conn.prepared.emplace(static_sql, std::move(name)).first->second;
    }

    struct binder {
        std::vector<const char*> values;
        std::vector<int> lengths;
        std::deque<std::string> owned;

        explicit binder(std::size_t n) : values(n, nullptr), lengths(n, 0) {}

        void bind_null(std::size_t i) {
            values[i] = nullptr;
            lengths[i] = 0;
        }
        void bind_int64(std::size_t i, std::int64_t v) { bind_owned_text(i, std::to_string(v)); }
        void bind_double(std::size_t i, double v) { bind_owned_text(i, std::format("{:.17g}", v)); }
        void bind_bool(std::size_t i, bool v) {
            values[i] = v ? "t" : "f";
            lengths[i] = 1;
        }
        void bind_text(std::size_t i, std::string_view sv) { bind_owned_text(i, std::string{sv}); }
        void bind_bytes(std::size_t i, std::string_view bytes) {
            static constexpr std::string_view digits = "0123456789abcdef";
            std::string spelled{"\\x"};
            spelled.reserve(2 + bytes.size() * 2);
            for (const auto byte : bytes | std::views::transform([](char item) { return static_cast<std::uint8_t>(item); })) {
                spelled.push_back(digits[byte >> 4]);
                spelled.push_back(digits[byte & 15]);
            }
            bind_owned_text(i, std::move(spelled));
        }
        void bind_owned_text(std::size_t i, std::string s) {
            owned.push_back(std::move(s));
            values[i] = owned.back().c_str();
            lengths[i] = static_cast<int>(owned.back().size());
        }
    };

    struct reader {
        const PGresult& res;
        int row;

        auto is_null(std::size_t i) const -> bool { return PQgetisnull(&res, row, static_cast<int>(i)) != 0; }
        auto text(std::size_t i) const -> std::string_view {
            const std::string_view bytes{PQgetvalue(&res, row, static_cast<int>(i)), static_cast<std::size_t>(PQgetlength(&res, row, static_cast<int>(i)))};
            return bytes;
        }
        auto bytes(std::size_t i) const -> std::string {
            const auto spelled = text(i);
            if (!spelled.starts_with("\\x") || spelled.size() % 2 != 0)
                throw std::runtime_error("expected a postgres bytea column in hex format");
            std::string out;
            out.reserve(spelled.size() / 2 - 1);
            for (auto digits = spelled.substr(2); !digits.empty(); digits.remove_prefix(2)) {
                std::uint8_t byte = 0;
                if (std::from_chars(digits.data(), digits.data() + 2, byte, 16).ptr != digits.data() + 2)
                    throw std::runtime_error("expected a postgres bytea column in hex format");
                out.push_back(static_cast<char>(byte));
            }
            return out;
        }
        auto int64(std::size_t i) const -> std::int64_t {
            auto sv = text(i);
            std::int64_t out = 0;
            std::from_chars(sv.data(), sv.data() + sv.size(), out);
            return out;
        }
        auto real(std::size_t i) const -> double {
            auto sv = text(i);
            double out = 0.0;
            std::from_chars(sv.data(), sv.data() + sv.size(), out);
            return out;
        }
        auto boolean(std::size_t i) const -> bool {
            auto sv = text(i);
            return !sv.empty() && (sv[0] == 't' || sv[0] == 'T' || sv[0] == '1');
        }
    };

    std::shared_ptr<pool_state> state_;
};

}
