export module constants;
import std;

export namespace constants {
inline constexpr std::uint64_t read_reserve_bytes = 1024;
inline constexpr std::uint64_t read_minimum_bytes = 4 * read_reserve_bytes;
inline constexpr std::size_t dependency_manifest_bytes = 1u << 20;
inline constexpr std::size_t dependency_manifest_entries = 4096;
inline constexpr std::size_t event_stream_buffer_bytes = 65536;
inline constexpr auto mcp_heartbeat = std::chrono::seconds{15};
inline constexpr auto agent_idle = std::chrono::minutes{30};
inline constexpr std::size_t prompt_limit = 32768;
inline constexpr std::array<std::string_view, 9> analysis_environment{"PATH", "HOME",      "LANG",        "LC_ALL",    "TMPDIR",
                                                                      "USER", "JAVA_HOME", "DOTNET_ROOT", "SystemRoot"};
inline constexpr std::array<std::string_view, 5> instance_environment{"INVOCATION_ID", "JOURNAL_STREAM", "MANAGERPID", "NOTIFY_SOCKET", "SYSTEMD_EXEC_PID"};
inline constexpr std::uint64_t semantic_object_bytes = 64ull << 20;
inline constexpr std::string_view temporary_suffix = ".write-tmp";
inline constexpr std::string_view lock_file = ".lock";
inline constexpr std::string_view mcp_server_name = "fughetta";
}
