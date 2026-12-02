#include "report.hpp"
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--self-test")
        return report_tests() ? 0 : 1;
    geo::Path path;
    for (int i = 1; i + 1 < argc; i += 2)
        path.push_back({std::stod(argv[i]), std::stod(argv[i + 1])});
    std::cout << closed_length(path) << '\n';
}
