#pragma once
#include "shapes.hpp"
#include <span>

double total_area(std::span<const Shape* const> shapes);
const Shape* largest(std::span<const Shape* const> shapes);
