#pragma once
#include <string_view>

// Parses a decimal count. Returns -1 when the text is not a count.
int parse_count(std::string_view text);

namespace legacy {
// Accepts a leading plus sign, as the old configuration files did.
int parse_count(const char* text);
} // namespace legacy
