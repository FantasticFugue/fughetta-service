#include "plot.hpp"
#include "shapes.hpp"

double Plot::area() const {
    double total = 0;
    for (const double sample : samples)
        total += sample;
    return total;
}

double coverage(const Plot& plot, const Shape& region) { return plot.area() / region.area(); }
