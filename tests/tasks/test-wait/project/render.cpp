#include "render.hpp"

std::string render_number(double value) {
    return std::to_string(value);
}

bool render_tests() {
    return render_number(1.5) == "1.500000";
}
