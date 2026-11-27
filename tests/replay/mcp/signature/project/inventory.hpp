#pragma once
#include <cstddef>
#include <span>
#include <string_view>

std::size_t total_quantity(std::span<const std::string_view> rows);
extern const char* const quantity_help;
