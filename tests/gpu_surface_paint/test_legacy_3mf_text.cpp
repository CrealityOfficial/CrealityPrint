// Production facet annotation -> 3MF text -> annotation, without a GUI/GL context.
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <stdexcept>
using namespace Slic3r;
namespace {
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
void legacy_3mf_text_regression(bool benchmark)
{
    Model model;
    auto* volume = model.add_object()->add_volume(TriangleMesh{});
    auto& annotation = volume->mmu_segmentation_facets;
    const std::string digits = "0123456789ABCDEF";
    annotation.set_triangle_from_string(1, "4");
    annotation.set_triangle_from_string(3, digits);
    annotation.set_triangle_from_string(7, "4C");
    check(annotation.get_triangle_as_string(0).empty() && annotation.get_triangle_as_string(2).empty() &&
        annotation.get_triangle_as_string(8).empty(), "3MF absent facet must stay empty");
    check(annotation.get_triangle_as_string(1) == "4" && annotation.get_triangle_as_string(3) == digits &&
        annotation.get_triangle_as_string(7) == "4C", "3MF nibble order or facet range changed");

    // Exercise the production text codec at a root size reached after GPU painting.
    std::string large;
    large.reserve(512u << 10u);
    while (large.size() < (512u << 10u)) large += digits;
    annotation.set_triangle_from_string(11, large);
    const auto exported = annotation.get_triangle_as_string(11);
    check(exported == large, "large-root 3MF text differs from imported bytes");
    auto& reopened = volume->seam_facets;
    for (int facet : {1, 3, 7, 11}) reopened.set_triangle_from_string(facet, annotation.get_triangle_as_string(facet));
    check(reopened.get_data() == annotation.get_data(), "3MF text round trip changed annotation bits or states");

    if (!benchmark) return;
    auto& small = volume->supported_facets;
    small.set_triangle_from_string(0, large.substr(0, large.size() / 8u));
    const auto measure = [&](const FacetsAnnotation& value, int facet, const std::string& expected) {
        std::array<double, 3> times{};
        for (auto& elapsed : times) {
            const auto start = std::chrono::steady_clock::now();
            const auto text = value.get_triangle_as_string(facet);
            elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            check(text == expected, "3MF text benchmark changed output");
        }
        return *std::min_element(times.begin(), times.end());
    };
    const double small_ms = measure(small, 0, large.substr(0, large.size() / 8u));
    const double large_ms = measure(annotation, 11, large);
    std::cout << "BENCH legacy_3mf_text small_chars=" << large.size() / 8u << " large_chars=" << large.size()
        << " small_ms=" << small_ms << " large_ms=" << large_ms << " ratio=" << large_ms / small_ms << std::endl;
    // 8x input must not approach quadratic growth (64x); leave scheduling slack.
    check(large_ms <= 24.0 * small_ms + 5.0, "3MF text serialization grows quadratically with a painted root");
}

}
int main(int argc, char** argv)
{
    try {
        legacy_3mf_text_regression(argc > 1 && std::string(argv[1]) == "--benchmark");
        std::cout << "PASS legacy 3MF text\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
