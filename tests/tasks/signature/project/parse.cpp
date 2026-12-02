#include "parse.hpp"
#include <charconv>
#include <string_view>

int parse_count(std::string_view text) {
    int value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < 0)
        return -1;
    return value;
}

namespace legacy {
int parse_count(const char* text) {
    std::string_view view{text};
    if (view.starts_with('+'))
        view.remove_prefix(1);
    return ::parse_count(view);
}
} // namespace legacy
