#include "inventory.hpp"
#include "parse.hpp"

// Rows whose quantity column fails parse_count are skipped.
std::size_t total_quantity(std::span<const std::string_view> rows) {
    std::size_t total = 0;
    for (const auto row : rows)
        if (auto quantity = parse_count(row); quantity > 0)
            total += static_cast<std::size_t>(quantity);
    return total;
}

const char* const quantity_help = "quantity: digits only, see parse_count";
