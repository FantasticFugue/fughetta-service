#include "summary.hpp"
#include "render.hpp"

Summary summarize(std::span<const double> samples) {
    Summary result{samples.size(), 0.0};
    for (const double value : samples)
        result.total += value;
    return result;
}

std::string render_summary(const Summary& summary) {
    return "count=" + std::to_string(summary.count) + " total=" + render_number(summary.total);
}

bool summary_tests() {
    const double samples[]{2.0, 3.0};
    const auto result = summarize(samples);
    return result.count == 2 && result.total == 5.0;
}
