#include "tests.hpp"
#include "config.hpp"
#include "format.hpp"
#include "inventory.hpp"
#include "parse.hpp"

namespace {
bool parse_tests() { return parse_count("12") == 12 && parse_count("x") == -1; }
bool config_tests() { return worker_count("4") == 4 && worker_count("many") == 1 && retry_limit("+3") == 3; }
bool inventory_tests() {
    const std::string_view rows[]{"2", "x", "5"};
    return total_quantity(rows) == 7;
}
bool format_tests() { return format_count(1) == "1 item" && format_count(3) == "3 items"; }
} // namespace

bool run_suite(std::string_view suite) {
    if (suite == "parse")
        return parse_tests();
    if (suite == "config")
        return config_tests();
    if (suite == "inventory")
        return inventory_tests();
    if (suite == "format")
        return format_tests();
    return false;
}
