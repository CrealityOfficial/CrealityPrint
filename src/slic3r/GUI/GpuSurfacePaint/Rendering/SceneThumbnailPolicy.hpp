#ifndef slic3r_GUI_GpuPaintSceneThumbnailPolicy_hpp_
#define slic3r_GUI_GpuPaintSceneThumbnailPolicy_hpp_
#include <cstdint>
#include <limits>
#include <initializer_list>
namespace Slic3r::GUI {
// Retirement may outlive its remembered canvas. Only a live caller using the
// same nonempty native context may drain that already-retiring GL owner.
inline bool gpu_paint_thumbnail_scene_context_matches(
    const void* requested_context, const void* retained_context) noexcept
{
    return requested_context && requested_context == retained_context;
}

// Read-only display-scope rejection only. Matching canvas/context identity
// never grants a Page lease or weakens annotation, geometry or owner proofs.
inline bool gpu_paint_thumbnail_scene_scope_matches(
    const void* requested_canvas, const void* requested_context,
    const void* retained_canvas, const void* retained_context) noexcept
{
    return requested_canvas && retained_canvas && requested_canvas == retained_canvas &&
        gpu_paint_thumbnail_scene_context_matches(requested_context, retained_context);
}

struct GpuPaintThumbnailLegacyWorkPlan {
    bool eligible = false;
    uint64_t work_units = 0u, conservative_work_bytes = 0u;
};
// Eligibility only: ordinary std::vector/GL allocations are not charged to the
// paint Host ledger. Include unreferenced source vertices as well as every
// possible serialized node, and reject arithmetic/grammar uncertainty. This
// deliberately small fallback preserves active-save on small models without
// making a rejected large Page launch the legacy full-geometry expansion.
inline GpuPaintThumbnailLegacyWorkPlan gpu_paint_thumbnail_legacy_work_plan(
    uint64_t source_facets, uint64_t source_vertices, uint64_t bit_count,
    uint64_t mapping_count, uint64_t work_limit_bytes = 24ull << 20u) noexcept
{
    GpuPaintThumbnailLegacyWorkPlan plan;
    constexpr uint64_t fixed = 128ull << 10u, bytes_per_unit = 1024u;
    if (!source_facets || !source_vertices || (bit_count & 3u) || work_limit_bytes < fixed) return plan;
    uint64_t units = source_facets;
    for (const uint64_t add : {source_vertices, bit_count / 4u, mapping_count}) {
        if (add > std::numeric_limits<uint64_t>::max() - units) return plan;
        units += add;
    }
    plan.work_units = units;
    if (units > (work_limit_bytes - fixed) / bytes_per_unit) return plan;
    plan.conservative_work_bytes = fixed + units * bytes_per_unit;
    plan.eligible = true;
    return plan;
}
} // namespace Slic3r::GUI
#endif
