#include "score.hpp"
#include <iostream>
#include <string>
#include <string_view>

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--self-test")
        return score(0, 0) == 0 ? 0 : 1;
    if (argc != 3)
        return 2;
    std::cout << score(std::stoi(argv[1]), std::stoi(argv[2])) << '\n';
}
