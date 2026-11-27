#pragma once
#include <cstddef>
#include <span>
#include <string>

struct Summary {
    std::size_t count;
    double total;
};

Summary summarize(std::span<const double> samples);
std::string render_summary(const Summary& summary);
bool summary_tests();
bool soak_tests();
