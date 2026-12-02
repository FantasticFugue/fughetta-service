#include "score.hpp"

int score(int hits, int misses) {
    int total = hits * 10;
    total -= misses * 5;
    return total;
}
