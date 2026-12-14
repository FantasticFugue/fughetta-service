#pragma once

namespace fixture {
enum class job_status : std::uint8_t { queued, running, passed, failed, cancelled };

struct project_settings {
    std::vector<std::string> disabled_tools{};
    auto operator==(const project_settings&) const -> bool = default;
};

struct job_result {
    bool ok{};
    auto operator==(const job_result&) const -> bool = default;
};

struct project_row {
    std::string name{};
    std::optional<std::string> root{};
    sql::encoded<project_settings> settings{};
    std::int64_t revision = 0;
    std::int64_t updated_at_ms = 0;
};
using projects_table = sql::table<"projects", project_row, sql::primary_key<&project_row::name>>;

struct job_row {
    std::string id{};
    std::string project{};
    std::string target{};
    job_status status = job_status::queued;
    std::optional<sql::encoded<job_result>> result{};
    std::int64_t started_at_ms = 0;
    std::optional<std::int64_t> finished_at_ms{};
};
using jobs_table = sql::table<"jobs", job_row, sql::primary_key<&job_row::id>,
                              sql::foreign_key<&job_row::project, projects_table, &project_row::name, sql::on_delete::cascade>,
                              sql::index<sql::asc<&job_row::project>, sql::desc<&job_row::started_at_ms>>>;

template <class backend_type> void migrate_core_schema(storage::basic_database<backend_type>& db) { db.template migrate<projects_table, jobs_table>(); }

template <class backend_type> auto recent_job_summaries(storage::basic_database<backend_type>& db, std::string_view project, std::size_t limit = 50) {
    return db.template select<jobs_table, &job_row::id, &job_row::target, &job_row::status, &job_row::started_at_ms>(
        sql::eq<&job_row::project>(project), sql::order_by<sql::desc<&job_row::started_at_ms>>{}, {.limit = limit});
}

template <class backend_type>
void mark_job_finished(storage::basic_database<backend_type>& db, std::string_view job_id, job_status status, std::int64_t finished_at_ms, job_result result) {
    db.template update<jobs_table>(sql::eq<&job_row::id>(job_id), sql::set<&job_row::status>(status), sql::set<&job_row::finished_at_ms>(finished_at_ms),
                                   sql::set<&job_row::result>(sql::encoded{result}));
}
}
