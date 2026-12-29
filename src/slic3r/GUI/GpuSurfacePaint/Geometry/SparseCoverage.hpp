#ifndef slic3r_GUI_GpuPaintSparseCoverage_hpp_
#define slic3r_GUI_GpuPaintSparseCoverage_hpp_
// Frozen sampling parameters consumed by the exact working shader.
#include "SparseFixedPoint.hpp"
namespace Slic3r::GUI {
inline constexpr uint32_t kGpuPaintSparseCoveragePatternVersion = 1u;
inline constexpr uint32_t kGpuPaintSparseCoverageSampleCount4 = 4u;
inline constexpr uint32_t kGpuPaintSparseCoverageSampleCount16 = 16u;
inline constexpr uint16_t kGpuPaintSparseCoverageDefaultThreshold = 32768u;
struct GpuPaintSparseCoverageContract {
    uint32_t pattern_version = kGpuPaintSparseCoveragePatternVersion;
    uint32_t sample_count = kGpuPaintSparseCoverageSampleCount16;
    // The nominal (not relation-expanded) brush radius on the same canonical
    // lattice as the roots. The host freezes and uploads this once per probe.
    uint32_t coverage_radius_q = 0u;
    uint16_t categorical_threshold_u16 = kGpuPaintSparseCoverageDefaultThreshold;

    bool valid(const GpuPaintSparseFixedPointContract& fixed_point) const;
};
} // namespace Slic3r::GUI
#endif
