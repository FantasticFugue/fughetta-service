#include "shapes.hpp"
#include <numbers>

double Circle::area() const { return std::numbers::pi * radius * radius; }
double Circle::perimeter() const { return 2 * std::numbers::pi * radius; }

double Square::area() const { return side * side; }
double Square::perimeter() const { return 4 * side; }

double Tile::area() const { return Square::area() - grout; }
