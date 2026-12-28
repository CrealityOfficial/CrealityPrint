#include "SparseCoverage.hpp"
namespace Slic3r::GUI {
bool GpuPaintSparseCoverageContract::valid(
    const GpuPaintSparseFixedPointContract& fixed_point) const
{
    return fixed_point.valid() && pattern_version == kGpuPaintSparseCoveragePatternVersion &&
           (sample_count == kGpuPaintSparseCoverageSampleCount4 ||
            sample_count == kGpuPaintSparseCoverageSampleCount16) &&
           coverage_radius_q > 0u;
}
} // namespace Slic3r::GUI
