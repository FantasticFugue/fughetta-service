import std;
import sql;
import engine;
import workspace;
import tools;

namespace {
template <sql::dialect dialect, class... tables_type> void write_schema(std::ostream& out) {
    const auto emit = [&]<class table_type>() {
        out << table_type::template ddl<dialect>() << ";\n";
        table_type::for_each_index_ddl([&](std::string_view idx_sql) { out << idx_sql << ";\n"; });
    };
    (emit.template operator()<tables_type>(), ...);
}

template <sql::dialect dialect> void emit_file(const std::filesystem::path& path) {
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    if (!out)
        throw std::runtime_error("expected schema output file to open: " + path.string());
    write_schema<dialect, workspaces::lineages, workspaces::changes, workspaces::base_blobs, workspaces::receipts, workspaces::operation_results,
                 workspaces::buffer_snapshots, engine::evaluations, engine::dependency_edges, engine::stored_interests, tools::stored_agents>(out);
    if constexpr (dialect == sql::dialect::sqlite)
        out << "CREATE TABLE IF NOT EXISTS blocks (digest TEXT PRIMARY KEY, data BLOB NOT NULL);\n";
}
}

auto main(int argc, char** argv) -> int {
    if (argc != 2)
        return 1;
    const std::filesystem::path out_dir{argv[1]};
    std::filesystem::create_directories(out_dir);
    emit_file<sql::dialect::sqlite>(out_dir / "schema.sqlite.sql");
    emit_file<sql::dialect::postgres>(out_dir / "schema.postgres.sql");
    return 0;
}
