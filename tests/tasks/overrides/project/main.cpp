#include "canvas.hpp"
#include "plot.hpp"
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    Circle circle{1.0};
    Square square{2.0};
    Scaled<Square> big{3.0, 1.0};
    Tile tile{1.0, 0.25};
    const Shape* shapes[]{&circle, &square, &big, &tile};
    if (argc == 2 && std::string_view(argv[1]) == "--self-test")
        return largest(shapes) == &big && tile.area() == 0.75 ? 0 : 1;
    const Plot plot{{1, 2, 3}};
    std::cout << circle.area() << ' ' << total_area(shapes) << ' ' << coverage(plot, square) << '\n';
}
