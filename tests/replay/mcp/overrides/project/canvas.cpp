#include "canvas.hpp"
#include <algorithm>

double total_area(std::span<const Shape* const> shapes) {
    double total = 0;
    for (const Shape* shape : shapes)
        total += shape->area();
    return total;
}

const Shape* largest(std::span<const Shape* const> shapes) {
    auto smaller = [](const Shape* a, const Shape* b) {
        return a->area() < b->area();
    };
    return shapes.empty() ? nullptr : *std::ranges::max_element(shapes, smaller);
}
