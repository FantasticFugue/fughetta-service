module;
#include <spdlog/spdlog.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_sinks.h>
export module spdlog;
import std;

export namespace spdlog {
using spdlog::error;
using spdlog::info;
using spdlog::warn;
}

export void configure_logging(const std::optional<std::string>& directory) {
    auto logger = directory ? spdlog::rotating_logger_mt("service", (std::filesystem::path{*directory} / "service.log").string(), 10 * 1024 * 1024, 3)
                            : spdlog::stderr_logger_mt("service");
    logger->set_pattern("%Y-%m-%dT%H:%M:%S.%eZ %l %v", spdlog::pattern_time_type::utc);
    logger->flush_on(spdlog::level::info);
    spdlog::set_default_logger(std::move(logger));
}

namespace console_detail {
auto plain(std::shared_ptr<spdlog::logger> logger) -> std::shared_ptr<spdlog::logger> {
    logger->set_pattern("%v");
    logger->set_level(spdlog::level::info);
    logger->flush_on(spdlog::level::info);
    return logger;
}

auto output() -> spdlog::logger& {
    static const auto logger = plain(spdlog::stdout_logger_mt("console.output"));
    return *logger;
}

auto failure() -> spdlog::logger& {
    static const auto logger = plain(spdlog::stderr_logger_mt("console.failure"));
    return *logger;
}
}

export namespace console {
void print(std::string_view line) { console_detail::output().info("{}", line); }

void complain(std::string_view line) { console_detail::failure().error("{}", line); }
}
