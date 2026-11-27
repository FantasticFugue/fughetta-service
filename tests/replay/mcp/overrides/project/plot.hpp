#pragma once
#include <vector>

struct Shape;

// A sampled curve. Its area is the area under the curve.
struct Plot {
    std::vector<double> samples;
    double area() const;
};

double coverage(const Plot& plot, const Shape& region);
