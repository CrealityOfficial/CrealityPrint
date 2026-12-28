#ifndef slic3r_GUI_HeightCompactRecipePolicy_hpp_
#define slic3r_GUI_HeightCompactRecipePolicy_hpp_

#include <cstdint>

namespace Slic3r::GUI {

// One display derivative, within the existing compact-history allowance.
// This bounds the exact frozen input, never the authoritative Page value.
inline constexpr uint64_t kHeightCompactRecipeBandBudgetBytes = 64ull << 10u;

struct GpuPaintHeightCompactRecipeAdmission {
    bool snapshot_complete = false;
    bool exact_input = false;
    bool predecessor_exact = false;
    bool receipt_height = false;
    bool receipt_complete = false;
    bool receipt_target_exact = false;
    bool serial_exact = false;
    bool consecutive_revision = false;
    bool same_scope = false;
    bool geometry_complete = false;
    bool fault_unchanged = false;
    bool current_residency = false;
};

inline bool gpu_paint_height_compact_recipe_admitted(
    const GpuPaintHeightCompactRecipeAdmission& p) noexcept
{
    return p.snapshot_complete && p.exact_input && p.predecessor_exact &&
        p.receipt_height && p.receipt_complete && p.receipt_target_exact &&
        p.serial_exact && p.consecutive_revision && p.same_scope &&
        p.geometry_complete && p.fault_unchanged && p.current_residency;
}

// Camera, projection, clipping and palette are current DRAW inputs, not
// geometry keys. The framebuffer cache separately requires their exact context.
struct GpuPaintHeightCompactRecipeFrame {
    bool target_exact = false;
    bool predecessor_live = false;
    bool geometry_complete = false;
    bool no_new_input = false;
    bool shader_ready = false;
    bool fault_unchanged = false;
    bool draw_succeeded = false;
    bool provisional = true;
};

inline bool gpu_paint_height_compact_recipe_can_draw(
    const GpuPaintHeightCompactRecipeFrame& p) noexcept
{
    return p.target_exact && p.predecessor_live && p.geometry_complete &&
        p.no_new_input && p.shader_ready && p.fault_unchanged;
}

inline bool gpu_paint_height_compact_recipe_can_ack(
    const GpuPaintHeightCompactRecipeFrame& p) noexcept
{
    return gpu_paint_height_compact_recipe_can_draw(p) &&
        p.draw_succeeded && !p.provisional;
}

} // namespace Slic3r::GUI
#endif
