export module backend;
import std;
import configuration;
import async;

export namespace backend {
inline auto launch(const config::worker_backend& limits, const std::filesystem::path& executable, const std::filesystem::path& root,
                   std::map<std::string, std::string, std::less<>> env) -> io::command {
    return {.argv = {executable.string(), "--role", "worker", "--execute-stdio"},
            .cwd = root,
            .env = std::move(env),
            .max_memory_bytes = limits.max_memory_bytes,
            .max_cpu_seconds = limits.max_cpu_seconds,
            .stdio = io::process_stdio::asynchronous,
            .inherit_standard_error = true,
            .cooperative_stop = true};
}
} // namespace backend
