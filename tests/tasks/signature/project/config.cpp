#include "config.hpp"
#include "parse.hpp"

int worker_count(std::string_view value) {
    const int parsed = parse_count(value);
    return parsed < 0 ? 1 : parsed;
}

int retry_limit(const char* value) { return legacy::parse_count(value); }
