module;
#include <libpq-fe.h>
export module postgres;

export using ::ConnStatusType;
export using ::ExecStatusType;
export using ::Oid;
export using ::PGconn;
export using ::PGnotify;
export using ::PGpipelineStatus;
export using ::PGresult;
export using ::PGTransactionStatusType;
export using ::PostgresPollingStatusType;

export using ::PQconnectdb;
export using ::PQconnectPoll;
export using ::PQconnectStart;
export using ::PQerrorMessage;
export using ::PQfinish;
export using ::PQflush;
export using ::PQisnonblocking;
export using ::PQreset;
export using ::PQsetnonblocking;
export using ::PQsocket;
export using ::PQstatus;
export using ::PQtransactionStatus;

export using ::PQconsumeInput;
export using ::PQenterPipelineMode;
export using ::PQexec;
export using ::PQexecParams;
export using ::PQexecPrepared;
export using ::PQexitPipelineMode;
export using ::PQgetResult;
export using ::PQisBusy;
export using ::PQpipelineStatus;
export using ::PQpipelineSync;
export using ::PQprepare;
export using ::PQsendFlushRequest;
export using ::PQsendPrepare;
export using ::PQsendQuery;
export using ::PQsendQueryParams;
export using ::PQsendQueryPrepared;

export using ::PQclear;
export using ::PQcmdTuples;
export using ::PQfformat;
export using ::PQfname;
export using ::PQfnumber;
export using ::PQfreemem;
export using ::PQftype;
export using ::PQgetisnull;
export using ::PQgetlength;
export using ::PQgetvalue;
export using ::PQnfields;
export using ::PQnotifies;
export using ::PQntuples;
export using ::PQresultErrorField;
export using ::PQresultErrorMessage;
export using ::PQresultStatus;

export namespace postgres {
inline constexpr ConnStatusType connection_ok = CONNECTION_OK;
inline constexpr ConnStatusType connection_bad = CONNECTION_BAD;

inline constexpr ExecStatusType empty_query = PGRES_EMPTY_QUERY;
inline constexpr ExecStatusType command_ok = PGRES_COMMAND_OK;
inline constexpr ExecStatusType tuples_ok = PGRES_TUPLES_OK;
inline constexpr ExecStatusType nonfatal_error = PGRES_NONFATAL_ERROR;
inline constexpr ExecStatusType fatal_error = PGRES_FATAL_ERROR;
inline constexpr ExecStatusType pipeline_sync = PGRES_PIPELINE_SYNC;
inline constexpr ExecStatusType pipeline_aborted = PGRES_PIPELINE_ABORTED;

inline constexpr PostgresPollingStatusType polling_failed = PGRES_POLLING_FAILED;
inline constexpr PostgresPollingStatusType polling_reading = PGRES_POLLING_READING;
inline constexpr PostgresPollingStatusType polling_writing = PGRES_POLLING_WRITING;
inline constexpr PostgresPollingStatusType polling_ok = PGRES_POLLING_OK;

inline constexpr PGTransactionStatusType trans_idle = PQTRANS_IDLE;
inline constexpr PGTransactionStatusType trans_active = PQTRANS_ACTIVE;
inline constexpr PGTransactionStatusType trans_intrans = PQTRANS_INTRANS;
inline constexpr PGTransactionStatusType trans_inerror = PQTRANS_INERROR;

inline constexpr PGpipelineStatus pipeline_off = PQ_PIPELINE_OFF;
inline constexpr PGpipelineStatus pipeline_on = PQ_PIPELINE_ON;
inline constexpr PGpipelineStatus pipeline_aborted_status = PQ_PIPELINE_ABORTED;

inline constexpr int diag_sqlstate = PG_DIAG_SQLSTATE;
inline constexpr int diag_message_primary = PG_DIAG_MESSAGE_PRIMARY;
inline constexpr int diag_message_detail = PG_DIAG_MESSAGE_DETAIL;
inline constexpr int diag_constraint_name = PG_DIAG_CONSTRAINT_NAME;
}
