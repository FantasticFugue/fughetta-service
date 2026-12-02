#include "report.hpp"

// Perimeter of path as a closed polygon. Edges shorter than half a meter are
// survey noise and do not count.
geo::Meters closed_length(const geo::Path& path) {
    (void)path;
    return 0;
}

bool report_tests() {
    const geo::Path square{{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    const geo::Path spur{{0, 0}, {1, 0}, {1, 0.25}, {1, 1}, {0, 1}};
    return closed_length(square) == 4.0 && closed_length(spur) == 3.75;
}
