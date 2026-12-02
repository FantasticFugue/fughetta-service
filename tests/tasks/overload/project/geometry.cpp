#include "geometry.hpp"
#include <cmath>

namespace geo {
namespace {
Meters edge(Point from, Point to) { return std::hypot(to.x - from.x, to.y - from.y); }
} // namespace

Meters length(const Path& path) { return length(path, Options{}); }

Meters length(std::span<const Point> points, Meters scale) {
    Meters total = 0;
    for (std::size_t i = 1; i < points.size(); ++i)
        total += edge(points[i - 1], points[i]);
    return total * scale;
}

Meters length(const Path& path, Options options) {
    Meters total = 0;
    auto add = [&](Point from, Point to) {
        const auto step = edge(from, to);
        if (step >= options.tolerance.value)
            total += step;
    };
    for (std::size_t i = 1; i < path.size(); ++i)
        add(path[i - 1], path[i]);
    if (options.closure == Closure::closed && path.size() > 2)
        add(path.back(), path.front());
    return total;
}
} // namespace geo
