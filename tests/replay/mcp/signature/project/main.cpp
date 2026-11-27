#include "config.hpp"
#include "format.hpp"
#include "tests.hpp"
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[1]) == "--self-test")
        return run_suite(argv[2]) ? 0 : 1;
    const int workers = worker_count(argc > 1 ? argv[1] : "1");
    std::cout << format_count(workers) << '\n';
}
