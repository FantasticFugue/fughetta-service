#include "format.hpp"

std::string format_count(int count) { return count == 1 ? "1 item" : std::to_string(count) + " items"; }
