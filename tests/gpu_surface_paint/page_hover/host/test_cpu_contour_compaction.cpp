#include "ContourCompactionRegression.hpp"
#include <iostream>
int main() try {
    contour_compaction_regression::run();
    std::cout << "exact contour union, depth31, cancellation and 512 MiB bounds passed\n";
    return 0;
} catch(const std::exception& error) { std::cerr<<error.what()<<'\n'; return 1; }
