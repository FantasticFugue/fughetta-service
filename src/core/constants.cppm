export module constants;
import std;

export namespace constants {
// How many manifest deltas a version chain may carry before a complete manifest snapshot anchors it.
inline constexpr std::uint64_t manifest_chain_limit = 32;
// How long a scope reference from language(scopes) stays usable.
inline constexpr std::uint64_t scope_reference_seconds = 600;
inline constexpr std::uint64_t scope_reference_limit = 16384;
inline constexpr std::size_t scope_lock_limit = 1024;
inline constexpr std::size_t session_limit = 1024;
inline constexpr std::uint64_t session_idle_seconds = 1800;
// Every agent host ends a tool call after 60 seconds; wait_for answers well before that.
inline constexpr std::uint32_t wait_seconds = 45;
inline constexpr std::uint64_t mcp_artifact_bytes = 64u << 10;
// Room in a read response for everything but the shown lines, and the smallest read budget that still shows text after it.
inline constexpr std::uint64_t read_reserve_bytes = 1024;
inline constexpr std::uint64_t read_minimum_bytes = 4 * read_reserve_bytes;
inline constexpr std::size_t dependency_manifest_bytes = 1u << 20;
inline constexpr std::size_t dependency_manifest_entries = 4096;
inline constexpr std::size_t dependency_request_bytes = 2u << 20;
inline constexpr std::size_t dependency_status_bytes = 4096;
inline constexpr std::size_t workspace_event_buffer_bytes = 65536;
inline constexpr std::size_t workspace_event_connections_per_core = 64;
// A stream whose reader falls behind is closed at this size instead of buffering without bound.
inline constexpr std::size_t event_stream_buffer_bytes = 65536;
inline constexpr std::size_t source_handler_limit = 64;
inline constexpr char managed_source_directory[] = "source";
inline constexpr char repositories_directory[] = ".nodes";
inline constexpr char repository_database[] = "repository.sqlite";
inline constexpr auto client_sync_limit = std::chrono::hours{24};
// The longest prompt a plugin sends into the history.
inline constexpr std::size_t prompt_limit = 32768;
inline constexpr auto mcp_heartbeat = std::chrono::seconds{15};
inline constexpr auto mcp_execution_wait = std::chrono::seconds{15};
// How long run waits for its job before it answers with the job name, and how much of a step's output it returns.
inline constexpr auto run_budget = std::chrono::seconds{15};
inline constexpr std::size_t run_log_tail = 4096;
// The longest output of a passing step, other than a run configuration's, that run returns.
inline constexpr std::size_t run_passed_output = 512;
// How long cancel waits for a job to stop before answering with its state.
inline constexpr auto cancel_wait = std::chrono::seconds{5};
// How long a download link from query stays valid, and the longest text output it returns inline instead of a link.
inline constexpr auto download_lifetime = std::chrono::minutes{15};
inline constexpr std::uint64_t output_inline_bytes = 32u << 10;
// The most report files one step delivers as outputs.
inline constexpr std::size_t step_report_files = 32;
inline constexpr auto workspace_event_heartbeat = std::chrono::seconds{15};
inline constexpr auto workspace_event_lifetime = std::chrono::minutes{5};
inline constexpr auto language_idle = std::chrono::minutes{10};
inline constexpr std::uint64_t host_minimum_storage = 16u << 20;
inline constexpr auto host_answer_limit = std::chrono::seconds{89};
inline constexpr std::uint16_t host_core_port = 8080, host_worker_port = 9090, host_remote_port = 9092;
// What a worker takes. The execute role runs code the project supplies: builds, preparations and the
// analyses that load it. The analyze role reads the project's data with this program's own code.
// The execute child must greet the Worker over stdio before this deadline.
inline constexpr auto execute_start = std::chrono::seconds{60};
inline constexpr auto execute_memory_wait = std::chrono::seconds{5};
inline constexpr auto execute_idle = std::chrono::minutes{10};
// Host settings shared with the execute child and analysis tools.
inline constexpr std::array<std::string_view, 9> analysis_environment{"PATH", "HOME",      "LANG",        "LC_ALL",    "TMPDIR",
                                                                      "USER", "JAVA_HOME", "DOTNET_ROOT", "SystemRoot"};
// The variables that name the systemd unit a process was started by. They describe the parent's journal and notification
// channel, differ on every restart, and belong to no work a child does.
inline constexpr std::array<std::string_view, 5> instance_environment{"INVOCATION_ID", "JOURNAL_STREAM", "MANAGERPID", "NOTIFY_SOCKET", "SYSTEMD_EXEC_PID"};
inline constexpr std::size_t language_sessions = 16;
inline constexpr std::size_t semantic_candidates_per_unit = 4;
inline constexpr auto semantic_view_retention = std::chrono::hours{24};
inline constexpr auto semantic_collect_interval = std::chrono::minutes{1};
inline constexpr std::uint64_t semantic_cache_bytes = 8ull << 30;
inline constexpr std::uint64_t semantic_hot_bytes = 256ull << 20;
inline constexpr std::size_t semantic_batch_bytes = 1u << 20;
inline constexpr std::uint64_t semantic_object_bytes = 64ull << 20;
inline constexpr std::uint64_t generated_manifest_bytes = 16ull << 20;
inline constexpr std::uint64_t language_memory_bytes = 1ull << 30;
inline constexpr std::size_t worker_slot_reports = 256;
inline constexpr std::size_t worker_cost_records = 256;
inline constexpr double worker_cost_weight = 0.25;
inline constexpr std::uint64_t export_bytes = 1ull << 30;
inline constexpr std::size_t export_files = 4096;
inline constexpr std::uint64_t log_bytes = 64ull << 20;
inline constexpr auto export_retention = std::chrono::hours{24 * 7};
inline constexpr auto export_transfer_grace = std::chrono::minutes{10};
inline constexpr auto export_collect_interval = std::chrono::minutes{1};
inline constexpr std::uint64_t export_cache_bytes = 20ull << 30;
inline constexpr auto dependency_retention = std::chrono::days{30};
inline constexpr auto dependency_prune_interval = std::chrono::hours{1};
inline constexpr auto dependency_lock_poll = std::chrono::milliseconds{100};
inline constexpr std::uint64_t dependency_archive_bytes = 8ull << 30;
inline constexpr std::size_t dependency_archive_count = 65536;
inline constexpr std::size_t worker_registry_limit = 1024;
inline constexpr std::size_t worker_hello_bytes = 128u << 10;
inline constexpr std::string_view worker_tunnel_path = "/workers/tunnel";
inline constexpr std::string_view worker_tunnel_protocol = "fughetta-worker.v1";
inline constexpr auto worker_tunnel_idle = std::chrono::seconds{90};
inline constexpr auto remote_worker_stale = std::chrono::seconds{90};
inline constexpr std::string_view source_ledger_directory = ".source-usage";
inline constexpr std::string_view temporary_suffix = ".write-tmp";
inline constexpr std::string_view lock_file = ".lock";
inline constexpr std::string_view metrics_prefix = "gateway_";
inline constexpr std::string_view mcp_server_name = "gateway";
inline constexpr std::string_view bearer_challenge = "Bearer realm=\"gateway\"";
} // namespace constants
