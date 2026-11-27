#include "summary.hpp"
#include <chrono>
#include <thread>
#include <vector>

bool soak_tests() {
    std::vector<double> samples(1'000'000, 0.5);
    std::this_thread::sleep_for(std::chrono::seconds(20));
    const auto result = summarize(samples);
    return result.count == samples.size() && result.total == 500'000.0;
}
