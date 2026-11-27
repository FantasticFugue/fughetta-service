#pragma once
#include <span>
#include <vector>

namespace geo {
using Meters = double;

struct Point {
    Meters x;
    Meters y;
};

using Path = std::vector<Point>;

enum class Closure { open, closed };

struct Tolerance {
    Meters value;
};

struct Options {
    Closure closure = Closure::open;
    Tolerance tolerance{0.0};
};

// Length of the polyline through every point.
Meters length(const Path& path);
// Length of the polyline, multiplied by scale.
Meters length(std::span<const Point> points, Meters scale);
// Length under options: a closed path adds the edge from the last point back
// to the first, and edges shorter than the tolerance are skipped.
Meters length(const Path& path, Options options);
} // namespace geo
