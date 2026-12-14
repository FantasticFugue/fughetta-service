export module storage:sqlite;
import std;
import sqlite;
import sql;

namespace storage {

[[noreturn]] void refuse(std::string_view expected, sqlite3* db) { throw std::runtime_error(std::format("expected {}: {}", expected, sqlite3_errmsg(db))); }

}

export namespace storage {

class sqlite_backend {
    friend class sqlite_blocks;

public:
    static constexpr sql::dialect dialect = sql::dialect::sqlite;

    explicit sqlite_backend(const std::filesystem::path& path, std::size_t readers = std::thread::hardware_concurrency())
        : path_(path), capacity_(path.empty() || path == ":memory:" ? 0 : std::max<std::size_t>(1, readers)) {
        if (path.has_parent_path())
            std::filesystem::create_directories(path.parent_path());
        const auto flags = sqlite::open_readwrite | sqlite::open_create | sqlite::open_nomutex;
        sqlite3* opened = nullptr;
        const auto status = sqlite3_open_v2(path.string().c_str(), &opened, flags, nullptr);
        db_.reset(opened);
        if (status != sqlite::ok)
            refuse("the sqlite database to open", db_.get());
        sqlite3_busy_timeout(db_.get(), 5000);
        exec_ddl("PRAGMA journal_mode=WAL;");
        exec_ddl("PRAGMA synchronous=NORMAL;");
        exec_ddl("PRAGMA foreign_keys=ON;");
        exec_ddl("PRAGMA mmap_size=268435456;");
    }

    sqlite_backend(const sqlite_backend&) = delete;
    auto operator=(const sqlite_backend&) -> sqlite_backend& = delete;

    ~sqlite_backend() { checkpoint_and_close(); }

    sqlite_backend(sqlite_backend&& other) noexcept {
        std::lock_guard lock(other.mutex_);
        path_ = std::move(other.path_);
        capacity_ = other.capacity_;
        writer_ = std::exchange(other.writer_, false);
        idle_ = std::move(other.idle_);
        opened_ = other.opened_;
        db_ = std::move(other.db_);
        stmts_ = std::move(other.stmts_);
    }
    auto operator=(sqlite_backend&& other) noexcept -> sqlite_backend& {
        if (this != &other) {
            checkpoint_and_close();
            std::scoped_lock lock(mutex_, other.mutex_);
            stmts_.clear();
            path_ = std::move(other.path_);
            capacity_ = other.capacity_;
            writer_ = std::exchange(other.writer_, false);
            idle_ = std::move(other.idle_);
            opened_ = other.opened_;
            db_ = std::move(other.db_);
            stmts_ = std::move(other.stmts_);
        }
        return *this;
    }

    void exec_ddl(std::string_view query) {
        std::lock_guard lock(mutex_);
        exec_locked(query);
    }

    template <class table_type> void migrate() {
        std::lock_guard lock(mutex_);
        exec_locked(table_type::template ddl<dialect>());
        table_type::for_each_index_ddl([&](std::string_view idx_sql) { exec_locked(idx_sql); });
    }

    template <class table_type> void upsert(const typename table_type::record_type& rec) {
        std::lock_guard lock(mutex_);
        auto& stmt = prepare_static(table_type::template upsert_sql<dialect>());
        stmt_guard guard{stmt};
        binder b{stmt};
        sql::bind_record(b, rec);
        if (sqlite3_step(&stmt) != sqlite::done)
            refuse("an sqlite upsert to succeed", db_.get());
    }

    template <class... tables_type> void batch_upsert(std::span<const typename tables_type::record_type>... records) {
        write(sql::delta<tables_type>{.put = records}...);
    }

    template <class... tables_type> void write(const sql::delta<tables_type>&... deltas) {
        if (((deltas.put.empty() && deltas.drop.empty()) && ...))
            return;
        transaction([&] {
            const auto step = [&](auto& stmt, const auto& bind) {
                stmt_guard guard{stmt};
                binder b{stmt};
                bind(b);
                if (sqlite3_step(&stmt) != sqlite::done)
                    refuse("an sqlite batch write to succeed", db_.get());
            };
            const auto apply = [&]<class table_type>(const sql::delta<table_type>& delta) {
                if (!delta.put.empty()) {
                    auto& stmt = prepare_static(table_type::template upsert_sql<dialect>());
                    for (const auto& rec : delta.put)
                        step(stmt, [&](binder& b) { sql::bind_record(b, rec); });
                }
                if (!delta.drop.empty()) {
                    auto& stmt = prepare_static(table_type::template delete_by_pk_sql<dialect>());
                    for (const auto& key : delta.drop)
                        step(stmt, [&](binder& b) {
                            std::apply(
                                [&](const auto&... columns) {
                                    std::size_t idx = 0;
                                    (sql::bind_value(b, idx++, columns), ...);
                                },
                                key);
                        });
                }
            };
            (apply(deltas), ...);
        });
    }

    template <class table_type, class... keys_type> auto find(const keys_type&... keys) -> std::optional<typename table_type::record_type> {
        static_assert(sizeof...(keys_type) == table_type::pk_constraint::size, "find key count must match table primary_key arity");
        read_lease lease{*this};
        auto& stmt = lease.connection.prepare_static(table_type::template select_by_pk_sql<dialect>());
        stmt_guard guard{stmt};
        binder b{stmt};
        std::size_t idx = 0;
        (sql::bind_value(b, idx++, keys), ...);
        const auto rc = sqlite3_step(&stmt);
        if (rc == sqlite::row) {
            reader r{stmt};
            return sql::decode_row<typename table_type::record_type>(r);
        }
        if (rc == sqlite::done)
            return std::nullopt;
        refuse("an sqlite lookup to succeed", lease.connection.db_.get());
    }

    template <class table_type> auto list() -> std::vector<typename table_type::record_type> {
        read_lease lease{*this};
        auto& stmt = lease.connection.prepare_static(table_type::select_all_sql());
        stmt_guard guard{stmt};
        std::vector<typename table_type::record_type> out;
        for (;;) {
            const auto rc = sqlite3_step(&stmt);
            if (rc == sqlite::row) {
                reader r{stmt};
                out.push_back(sql::decode_row<typename table_type::record_type>(r));
            } else if (rc == sqlite::done) {
                break;
            } else {
                refuse("an sqlite listing to succeed", lease.connection.db_.get());
            }
        }
        return out;
    }

    template <class table_type, class... keys_type> void erase(const keys_type&... keys) {
        static_assert(sizeof...(keys_type) == table_type::pk_constraint::size, "erase key count must match table primary_key arity");
        std::lock_guard lock(mutex_);
        auto& stmt = prepare_static(table_type::template delete_by_pk_sql<dialect>());
        stmt_guard guard{stmt};
        binder b{stmt};
        std::size_t idx = 0;
        (sql::bind_value(b, idx++, keys), ...);
        if (sqlite3_step(&stmt) != sqlite::done)
            refuse("an sqlite delete to succeed", db_.get());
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

        read_lease lease{*this};
        auto& stmt = lease.connection.prepare_static(q);
        stmt_guard guard{stmt};
        binder b{stmt};
        std::size_t bind_idx = 0;
        where.bind(b, bind_idx);

        std::vector<row_t> out;
        for (;;) {
            const auto rc = sqlite3_step(&stmt);
            if (rc == sqlite::row) {
                reader r{stmt};
                if constexpr (sizeof...(cols_type) == 0)
                    out.push_back(sql::decode_row<typename table_type::record_type>(r));
                else
                    out.push_back(sql::decode_projection<cols_type...>(r));
            } else if (rc == sqlite::done) {
                break;
            } else {
                refuse("an sqlite select to succeed", lease.connection.db_.get());
            }
        }
        return out;
    }

    template <class table_type, class where_type> void erase_where(const where_type& where) {
        std::string q = "DELETE FROM ";
        q += table_type::name;
        q += " WHERE ";
        std::size_t placeholder = 0;
        where.render(q, dialect, placeholder);

        std::lock_guard lock(mutex_);
        const auto owned = prepare(q, "delete prepare");
        auto& stmt = *owned;
        binder b{stmt};
        std::size_t bind_idx = 0;
        where.bind(b, bind_idx);
        if (sqlite3_step(&stmt) != sqlite::done)
            refuse("an sqlite delete to succeed", db_.get());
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

        std::lock_guard lock(mutex_);
        const auto owned = prepare(q, "update prepare");
        auto& stmt = *owned;
        binder b{stmt};
        std::size_t bind_idx = 0;
        (sets.bind(b, bind_idx), ...);
        where.bind(b, bind_idx);
        if (sqlite3_step(&stmt) != sqlite::done)
            refuse("an sqlite update to succeed", db_.get());
    }

private:
    auto acquire_reader() -> std::unique_ptr<sqlite_backend> {
        if (!capacity_) {
            mutex_.lock();
            return {};
        }
        std::unique_lock lock(readers_mutex_);
        available_.wait(lock, [&] { return !idle_.empty() || opened_ < capacity_; });
        if (!idle_.empty()) {
            auto db = std::move(idle_.back());
            idle_.pop_back();
            return db;
        }
        idle_.reserve(opened_ + 1);
        ++opened_;
        lock.unlock();
        try {
            auto db = std::make_unique<sqlite_backend>(path_, 1);
            db->writer_ = false;
            db->exec_ddl("PRAGMA query_only=ON;");
            return db;
        } catch (...) {
            lock.lock();
            --opened_;
            available_.notify_one();
            throw;
        }
    }

    struct read_lease {
        sqlite_backend& owner;
        std::unique_ptr<sqlite_backend> acquired = owner.acquire_reader();
        sqlite_backend& connection = acquired ? *acquired : owner;
        ~read_lease() {
            if (&owner == &connection) {
                owner.mutex_.unlock();
                return;
            }
            {
                std::lock_guard held(owner.readers_mutex_);
                owner.idle_.push_back(std::move(acquired));
            }
            owner.available_.notify_one();
        }
    };

    template <class operation_type> void transaction(operation_type write) {
        std::lock_guard lock(mutex_);
        exec_locked("BEGIN IMMEDIATE;");
        try {
            write();
            exec_locked("COMMIT;");
        } catch (...) {
            try {
                exec_locked("ROLLBACK;");
            } catch (...) {
            }
            throw;
        }
    }

    struct closer {
        void operator()(sqlite3* db) const noexcept { sqlite3_close_v2(db); }
    };

    struct finalizer {
        void operator()(sqlite3_stmt* stmt) const noexcept { sqlite3_finalize(stmt); }
    };

    using statement = std::unique_ptr<sqlite3_stmt, finalizer>;

    struct stmt_guard {
        sqlite3_stmt& stmt;
        ~stmt_guard() {
            sqlite3_reset(&stmt);
            sqlite3_clear_bindings(&stmt);
        }
    };

    struct binder {
        sqlite3_stmt& stmt;

        void bind_null(std::size_t i) { sqlite3_bind_null(&stmt, static_cast<int>(i + 1)); }
        void bind_int64(std::size_t i, std::int64_t v) { sqlite3_bind_int64(&stmt, static_cast<int>(i + 1), static_cast<sqlite3_int64>(v)); }
        void bind_double(std::size_t i, double v) { sqlite3_bind_double(&stmt, static_cast<int>(i + 1), v); }
        void bind_bool(std::size_t i, bool v) { sqlite3_bind_int64(&stmt, static_cast<int>(i + 1), v ? 1 : 0); }
        void bind_text(std::size_t i, std::string_view sv) {
            sqlite3_bind_text64(&stmt, static_cast<int>(i + 1), sv.data() ? sv.data() : "", sv.size(), sqlite::transient, sqlite::utf8);
        }
        void bind_bytes(std::size_t i, std::string_view bytes) {
            sqlite3_bind_blob(&stmt, static_cast<int>(i + 1), bytes.data() ? bytes.data() : "", static_cast<int>(bytes.size()), sqlite::transient);
        }
    };

    struct reader {
        sqlite3_stmt& stmt;

        auto is_null(std::size_t i) const -> bool { return sqlite3_column_type(&stmt, static_cast<int>(i)) == sqlite::null; }
        auto int64(std::size_t i) const -> std::int64_t { return static_cast<std::int64_t>(sqlite3_column_int64(&stmt, static_cast<int>(i))); }
        auto real(std::size_t i) const -> double { return sqlite3_column_double(&stmt, static_cast<int>(i)); }
        auto boolean(std::size_t i) const -> bool { return sqlite3_column_int64(&stmt, static_cast<int>(i)) != 0; }
        auto text(std::size_t i) const -> std::string_view {
            const auto bytes = sqlite3_column_text(&stmt, static_cast<int>(i));
            const auto n = sqlite3_column_bytes(&stmt, static_cast<int>(i));
            return bytes ? std::string_view{reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(n)} : std::string_view{};
        }
        auto bytes(std::size_t i) const -> std::string {
            const auto data = sqlite3_column_blob(&stmt, static_cast<int>(i));
            const auto size = sqlite3_column_bytes(&stmt, static_cast<int>(i));
            return data ? std::string{static_cast<const char*>(data), static_cast<std::size_t>(size)} : std::string{};
        }
    };

    void exec_locked(std::string_view query) {
        std::string nul{query};
        if (sqlite3_exec(db_.get(), nul.c_str(), nullptr, nullptr, nullptr) != sqlite::ok)
            refuse("an sqlite statement to run", db_.get());
    }

    auto prepare(std::string_view query, std::string_view action, std::uint32_t flags = 0) -> statement {
        sqlite3_stmt* prepared = nullptr;
        const auto status = sqlite3_prepare_v3(db_.get(), query.data(), static_cast<int>(query.size()), flags, &prepared, nullptr);
        statement result{prepared};
        if (status != sqlite::ok)
            refuse(std::format("an sqlite {} to succeed", action), db_.get());
        return result;
    }

    auto prepare_static(std::string_view static_sql) -> sqlite3_stmt& {
        if (auto it = stmts_.find(static_sql); it != stmts_.end())
            return *it->second;
        if (stmts_.size() >= 128)
            stmts_.clear();
        return *stmts_.emplace(static_sql, prepare(static_sql, "prepare", sqlite::prepare_persistent)).first->second;
    }

    void checkpoint_and_close() noexcept {
        idle_.clear();
        stmts_.clear();
        if (db_ && writer_ && !path_.empty() && path_ != ":memory:")
            (void)sqlite3_exec(db_.get(), "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
        db_.reset();
    }

    std::unique_ptr<sqlite3, closer> db_;
    std::mutex mutex_;
    std::map<std::string, statement, std::less<>> stmts_;
    std::filesystem::path path_;
    std::size_t capacity_{}, opened_{};
    bool writer_ = true;
    std::mutex readers_mutex_;
    std::condition_variable available_;
    std::vector<std::unique_ptr<sqlite_backend>> idle_;
};

class sqlite_blocks {
    sqlite_backend database_;

public:
    explicit sqlite_blocks(const std::filesystem::path& path) : database_(path) {
        database_.exec_ddl("PRAGMA synchronous=FULL;");
        database_.exec_ddl("CREATE TABLE IF NOT EXISTS blocks (digest TEXT PRIMARY KEY, data BLOB NOT NULL);");
    }

    struct block {
        std::string digest;
        std::shared_ptr<const std::string> bytes;
        bool inserted{};
    };

    auto contains(const std::string& digest) -> bool {
        sqlite_backend::read_lease lease{database_};
        auto& stmt = lease.connection.prepare_static("SELECT 1 FROM blocks WHERE digest = ?1");
        sqlite_backend::stmt_guard guard{stmt};
        sqlite_backend::binder{stmt}.bind_text(0, digest);
        const auto status = sqlite3_step(&stmt);
        if (status != sqlite::row && status != sqlite::done)
            refuse("an sqlite block query to succeed", lease.connection.db_.get());
        return status == sqlite::row;
    }

    void insert(std::span<block> blocks) {
        database_.transaction([&] {
            auto& statement = database_.prepare_static("INSERT INTO blocks VALUES (?1, ?2) ON CONFLICT(digest) DO NOTHING");
            for (auto& item : blocks) {
                sqlite_backend::stmt_guard reset{statement};
                if (sqlite3_bind_text(&statement, 1, item.digest.data(), static_cast<int>(item.digest.size()), nullptr) != sqlite::ok ||
                    sqlite3_bind_blob(&statement, 2, item.bytes->data(), static_cast<int>(item.bytes->size()), nullptr) != sqlite::ok ||
                    sqlite3_step(&statement) != sqlite::done)
                    refuse("an sqlite block write to succeed", database_.db_.get());
                item.inserted = sqlite3_changes(database_.db_.get()) != 0;
            }
        });
    }

    auto find(std::string_view digest) -> std::shared_ptr<const std::string> {
        sqlite_backend::read_lease lease{database_};
        auto& statement = lease.connection.prepare_static("SELECT data FROM blocks WHERE digest = ?1");
        sqlite_backend::stmt_guard reset{statement};
        if (sqlite3_bind_text(&statement, 1, digest.data(), static_cast<int>(digest.size()), nullptr) != sqlite::ok)
            refuse("an sqlite block query to succeed", lease.connection.db_.get());
        const auto status = sqlite3_step(&statement);
        if (status == sqlite::done)
            return {};
        if (status != sqlite::row)
            refuse("an sqlite block query to succeed", lease.connection.db_.get());
        const auto bytes = sqlite3_column_blob(&statement, 0);
        return std::make_shared<const std::string>(bytes ? static_cast<const char*>(bytes) : "", sqlite3_column_bytes(&statement, 0));
    }

    void erase(std::string_view digest) {
        std::lock_guard lock(database_.mutex_);
        auto& statement = database_.prepare_static("DELETE FROM blocks WHERE digest = ?1");
        sqlite_backend::stmt_guard reset{statement};
        if (sqlite3_bind_text(&statement, 1, digest.data(), static_cast<int>(digest.size()), nullptr) != sqlite::ok || sqlite3_step(&statement) != sqlite::done)
            refuse("an sqlite block write to succeed", database_.db_.get());
    }
};

}
