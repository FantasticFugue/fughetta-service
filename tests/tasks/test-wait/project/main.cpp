#include "render.hpp"
#include "summary.hpp"
#include <iostream>
#include <string_view>
#include <vector>

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--self-test") {
        if (!render_tests() || !summary_tests() || !soak_tests()) {
            std::cerr << "report self-test failed\n";
            return 1;
        }
        return 0;
    }
    std::vector<double> samples;
    for (int i = 1; i < argc; ++i)
        samples.push_back(std::stod(argv[i]));
    std::cout << render_summary(summarize(samples)) << '\n';
}
