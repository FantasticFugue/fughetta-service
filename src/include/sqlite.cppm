module;
#include <sqlite3.h>
export module sqlite;

export using ::sqlite3;
export using ::sqlite3_stmt;
export using ::sqlite3_int64;
export using ::sqlite3_bind_blob;
export using ::sqlite3_bind_double;
export using ::sqlite3_bind_int64;
export using ::sqlite3_bind_null;
export using ::sqlite3_bind_text;
export using ::sqlite3_bind_text64;
export using ::sqlite3_busy_timeout;
export using ::sqlite3_changes;
export using ::sqlite3_clear_bindings;
export using ::sqlite3_close;
export using ::sqlite3_close_v2;
export using ::sqlite3_column_blob;
export using ::sqlite3_column_bytes;
export using ::sqlite3_column_count;
export using ::sqlite3_column_double;
export using ::sqlite3_column_int64;
export using ::sqlite3_column_text;
export using ::sqlite3_column_type;
export using ::sqlite3_db_config;
export using ::sqlite3_errmsg;
export using ::sqlite3_exec;
export using ::sqlite3_finalize;
export using ::sqlite3_free;
export using ::sqlite3_get_autocommit;
export using ::sqlite3_last_insert_rowid;
export using ::sqlite3_open;
export using ::sqlite3_open_v2;
export using ::sqlite3_prepare_v2;
export using ::sqlite3_prepare_v3;
export using ::sqlite3_reset;
export using ::sqlite3_step;

export namespace sqlite {
inline constexpr int ok = SQLITE_OK;
inline constexpr int row = SQLITE_ROW;
inline constexpr int done = SQLITE_DONE;
inline constexpr int null = SQLITE_NULL;
inline constexpr int open_readonly = SQLITE_OPEN_READONLY;
inline constexpr int open_readwrite = SQLITE_OPEN_READWRITE;
inline constexpr int open_create = SQLITE_OPEN_CREATE;
inline constexpr int open_nomutex = SQLITE_OPEN_NOMUTEX;
inline constexpr unsigned char utf8 = SQLITE_UTF8;
inline constexpr unsigned int prepare_persistent = SQLITE_PREPARE_PERSISTENT;
inline constexpr int dbconfig_lookaside = SQLITE_DBCONFIG_LOOKASIDE;
inline const sqlite3_destructor_type transient = SQLITE_TRANSIENT;
}
