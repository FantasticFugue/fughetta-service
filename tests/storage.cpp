import boost.ut;
import std;
import json;
import storage;
import host;

#include "storage_fixture.hpp"

namespace {
struct kv_pair {
    std::string ns{};
    std::string key{};
    std::int64_t val = 0;
    friend auto operator==(const kv_pair&, const kv_pair&) -> bool = default;
};
using kv_table = sql::table<"kv_pairs", kv_pair, sql::primary_key<&kv_pair::ns, &kv_pair::key>>;

struct metric_row {
    std::string name{};
    std::optional<double> score{};
    friend auto operator==(const metric_row&, const metric_row&) -> bool = default;
};
using metrics_table = sql::table<"metrics", metric_row, sql::primary_key<&metric_row::name>>;
}

auto main() -> int {
    using namespace boost::ut;

    "consteval SQL generation for both SQLite and PostgreSQL dialects"_test = [] {
        constexpr auto pg_ddl = fixture::jobs_table::ddl<sql::dialect::postgres>();
        constexpr auto sq_ddl = fixture::jobs_table::ddl<sql::dialect::sqlite>();
        expect(pg_ddl.find("CREATE TABLE IF NOT EXISTS jobs") != std::string_view::npos);
        expect(pg_ddl.find("BYTEA") != std::string_view::npos);
        expect(sq_ddl.find("BLOB") != std::string_view::npos);
        expect(pg_ddl.find("BIGINT") != std::string_view::npos);
        expect(pg_ddl.find("FOREIGN KEY (project) REFERENCES projects(name) ON DELETE CASCADE") != std::string_view::npos);
        expect(sq_ddl.find("INTEGER") != std::string_view::npos);

        constexpr auto pg_upsert = fixture::jobs_table::upsert_sql<sql::dialect::postgres>();
        constexpr auto sq_upsert = fixture::jobs_table::upsert_sql<sql::dialect::sqlite>();
        expect(pg_upsert.find("$1") != std::string_view::npos);
        expect(sq_upsert.find("?1") != std::string_view::npos);

        constexpr auto compound_pk_sel = kv_table::select_by_pk_sql<sql::dialect::postgres>();
        expect(compound_pk_sel.find("WHERE ns = $1 AND key = $2") != std::string_view::npos);
    };

    "SQLite end-to-end typed CRUD, foreign key cascade, projection, partial update, and batch_upsert"_test = [] {
        const auto tmp = std::filesystem::temp_directory_path() / "fughetta-storage-test.sqlite";
        std::error_code ec;
        std::filesystem::remove(tmp, ec);

        storage::basic_database<storage::sqlite_backend> db{storage::options{.path = tmp.string()}};
        fixture::migrate_core_schema(db);
        db.migrate<kv_table>();

        fixture::project_row proj{
            .name = "alpha",
            .root = "/tmp/alpha",
            .settings = sql::encoded{fixture::project_settings{}},
            .revision = 1,
            .updated_at_ms = 1000,
        };
        db.upsert<fixture::projects_table>(proj);
        auto found_proj = db.find<fixture::projects_table>("alpha");
        expect(found_proj.has_value());
        expect(found_proj->name == "alpha");
        expect(found_proj->root == "/tmp/alpha");
        expect(found_proj->revision == 1);

        std::vector<fixture::job_row> batch;
        for (int i = 1; i <= 5; ++i) {
            batch.push_back({.id = std::format("run-{}", i),
                             .project = "alpha",
                             .target = "build",
                             .status = fixture::job_status::queued,
                             .result = std::nullopt,
                             .started_at_ms = 1000 + i * 10,
                             .finished_at_ms = std::nullopt});
        }
        db.batch_upsert<fixture::jobs_table>(batch);

        fixture::mark_job_finished(db, "run-3", fixture::job_status::passed, 2000, {true});
        auto j3 = db.find<fixture::jobs_table>("run-3");
        expect(j3.has_value());
        expect(j3->status == fixture::job_status::passed);
        expect(j3->finished_at_ms == 2000);
        expect(j3->result.has_value());
        expect(j3->result->get().ok);

        auto summaries = fixture::recent_job_summaries(db, "alpha", 3);
        expect(summaries.size() == 3u);
        expect(std::get<0>(summaries[0]) == "run-5");
        expect(std::get<0>(summaries[1]) == "run-4");
        expect(std::get<0>(summaries[2]) == "run-3");
        expect(std::get<2>(summaries[2]) == fixture::job_status::passed);

        std::vector<std::string> ids{"run-1", "run-3"};
        auto subset = db.select<fixture::jobs_table, &fixture::job_row::id>(sql::in<&fixture::job_row::id>(ids));
        expect(subset.size() == 2u);

        db.upsert<kv_table>({.ns = "s", .key = "k1", .val = 99});
        auto kv = db.find<kv_table>("s", "k1");
        expect(kv.has_value());
        expect(kv->val == 99);
        db.erase<kv_table>("s", "k1");
        expect(!db.find<kv_table>("s", "k1").has_value());

        db.erase_where<fixture::jobs_table>(sql::in<&fixture::job_row::id>(ids));
        expect(!db.find<fixture::jobs_table>("run-1").has_value());
        expect(!db.find<fixture::jobs_table>("run-3").has_value());
        expect(db.find<fixture::jobs_table>("run-2").has_value());

        db.erase<fixture::projects_table>("alpha");
        expect(db.list<fixture::jobs_table>().empty());

        db.migrate<metrics_table>();
        db.upsert<metrics_table>({.name = "pi", .score = 3.141592653589793});
        db.upsert<metrics_table>({.name = "empty", .score = std::nullopt});
        auto pi = db.find<metrics_table>("pi");
        auto empty = db.find<metrics_table>("empty");
        expect(pi.has_value() && pi->score.has_value() && std::abs(*pi->score - 3.141592653589793) < 1e-12);
        expect(empty.has_value() && !empty->score.has_value());

        const std::vector<kv_table::record_type> together{{.ns = "s", .key = "k2", .val = 7}};
        const std::vector<fixture::job_row> orphan{{.id = "orphan", .project = "missing", .target = "build"}};
        expect(throws([&] { db.batch_upsert<kv_table, fixture::jobs_table>(together, orphan); }));
        expect(!db.find<kv_table>("s", "k2").has_value());
        db.batch_upsert<kv_table, fixture::jobs_table>(together, {});
        expect(db.find<kv_table>("s", "k2").has_value());

        using change = storage::change<kv_table, fixture::jobs_table>;
        const auto stored = [&]<class table_type>(std::type_identity<table_type>) { return db.list<table_type>(); };
        const std::vector<change> failing{kv_table::record_type{.ns = "s", .key = "k3", .val = 1}, storage::key<kv_table>{{"s", "k2"}}, orphan.front()};
        expect(throws([&] { db.apply<kv_table, fixture::jobs_table>(failing, stored); }));
        expect(db.find<kv_table>("s", "k2").has_value() && !db.find<kv_table>("s", "k3").has_value());
        const std::vector<change> mirrored{kv_table::record_type{.ns = "s", .key = "gone", .val = 1}, storage::reset{},
                                           kv_table::record_type{.ns = "s", .key = "k3", .val = 1},   kv_table::record_type{.ns = "s", .key = "k3", .val = 2},
                                           kv_table::record_type{.ns = "s", .key = "k4", .val = 4},   storage::key<kv_table>{{"s", "k4"}}};
        db.apply<kv_table, fixture::jobs_table>(mirrored, stored);
        const auto left = db.list<kv_table>();
        expect(left.size() == 1u && left.front().key == "k3" && left.front().val == 2 && db.list<fixture::jobs_table>().empty());

        std::filesystem::remove(tmp, ec);
    };

    if (const auto dsn = host::environment_value("FUGHETTA_TEST_POSTGRES_DSN")) {
        "PostgreSQL batch commits through sync and rolls back a failed batch before connection reuse"_test = [&dsn] {
            storage::basic_database<storage::postgres_backend> db{{.dsn = *dsn, .pool_size = 1}};
            fixture::migrate_core_schema(db);
            const auto project = std::format("test-{}", std::random_device{}());
            db.upsert<fixture::projects_table>({.name = project, .settings = sql::encoded{fixture::project_settings{}}});
            std::vector<fixture::job_row> batch{{.id = project + "-a", .project = project, .target = "test"},
                                                {.id = project + "-b", .project = project, .target = "test"}};
            db.batch_upsert<fixture::jobs_table>(batch);
            expect(db.find<fixture::jobs_table>(batch.back().id).has_value());
            batch.front().id += "-rollback";
            batch.back().project += "-missing";
            expect(throws([&] { db.batch_upsert<fixture::jobs_table>(batch); }));
            expect(!db.find<fixture::jobs_table>(batch.front().id).has_value());
            const std::vector<fixture::project_row> sibling{{.name = project + "-sibling", .settings = sql::encoded{fixture::project_settings{}}}};
            expect(throws([&] { db.batch_upsert<fixture::projects_table, fixture::jobs_table>(sibling, batch); }));
            expect(!db.find<fixture::projects_table>(sibling.front().name).has_value());
            db.erase<fixture::projects_table>(project);
        };
    }

    "SQLite RAII destruction checkpoints WAL and preserves committed rows and blocks across reopen"_test = [] {
        const auto tmp = std::filesystem::temp_directory_path() / "fughetta-storage-reopen.sqlite";
        const auto wal = std::filesystem::path{tmp.string() + "-wal"};
        const auto blocks_path = std::filesystem::temp_directory_path() / "fughetta-blocks-reopen.sqlite";
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        std::filesystem::remove(wal, ec);
        std::filesystem::remove(blocks_path, ec);
        {
            storage::basic_database<storage::sqlite_backend> db{storage::options{.path = tmp.string()}};
            db.migrate<kv_table>();
            db.upsert<kv_table>({.ns = "persist", .key = "k1", .val = 42});
            expect(db.find<kv_table>("persist", "k1").has_value());
        }
        expect(!std::filesystem::exists(wal) || std::filesystem::file_size(wal, ec) == 0u);
        {
            storage::basic_database<storage::sqlite_backend> reopened{storage::options{.path = tmp.string()}};
            reopened.migrate<kv_table>();
            const auto found = reopened.find<kv_table>("persist", "k1");
            expect(found.has_value() && found->val == 42);
        }
        {
            storage::sqlite_blocks blocks{blocks_path};
            std::vector<storage::sqlite_blocks::block> items{{.digest = "abc", .bytes = std::make_shared<const std::string>("payload")}};
            blocks.insert(items);
            expect(items.front().inserted);
        }
        {
            storage::sqlite_blocks reopened{blocks_path};
            const auto found = reopened.find("abc");
            expect(found && *found == "payload");
        }
        std::filesystem::remove(tmp, ec);
        std::filesystem::remove(wal, ec);
        std::filesystem::remove(blocks_path, ec);
    };

    "the driver is a type parameter and a build names one"_test = [] {
        static_assert(storage::basic_database<storage::sqlite_backend>::dialect() == sql::dialect::sqlite);
        static_assert(storage::basic_database<storage::postgres_backend>::dialect() == sql::dialect::postgres);
        static_assert(std::same_as<storage::database, storage::basic_database<storage::selected_backend>>);
        expect(throws([] { storage::basic_database<storage::postgres_backend> missing{storage::options{}}; }));
    };

    return 0;
}
