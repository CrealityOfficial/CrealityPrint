#ifndef slic3r_GUI_GpuPaintFinalizationPolicy_hpp_
#define slic3r_GUI_GpuPaintFinalizationPolicy_hpp_

#include "../Archive/WorkingPageArchive.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTypes.hpp"

namespace Slic3r::GUI {

enum class GpuPaintFinalizationState : uint8_t {
    Idle = 0,
    Draining,
    CommitQueued,
    PreparingCommittedDisplay,
    ModelUpdateQueued,
    ModelUpdateDispatchQueued
};

inline bool gpu_paint_finalization_can_tick(GpuPaintFinalizationState state) noexcept
{
    return state == GpuPaintFinalizationState::Draining ||
        state == GpuPaintFinalizationState::PreparingCommittedDisplay;
}

inline bool gpu_paint_finalization_accepts_complete_frame(GpuPaintFinalizationState state) noexcept
{
    return state == GpuPaintFinalizationState::ModelUpdateQueued;
}

inline bool gpu_paint_finalization_undo_waits_for_display(GpuPaintFinalizationState state,
    bool page_authority_published = false, bool commit_result = false) noexcept
{
    return state == GpuPaintFinalizationState::PreparingCommittedDisplay ||
        state == GpuPaintFinalizationState::ModelUpdateQueued ||
        (state != GpuPaintFinalizationState::Idle &&
         state != GpuPaintFinalizationState::ModelUpdateDispatchQueued &&
         (page_authority_published || commit_result));
}

inline bool gpu_paint_finalization_needs_durable_history(GpuPaintFinalizationState state,
    bool page_authority_published = false, bool commit_result = false) noexcept
{
    return gpu_paint_finalization_undo_waits_for_display(state, page_authority_published, commit_result) ||
        state == GpuPaintFinalizationState::ModelUpdateDispatchQueued;
}

inline bool gpu_paint_committed_display_target_matches(
    const SurfacePaintRevision& target_revision,
    const GpuPaintPageSemanticIdentityV2& target_identity,
    uint64_t expected_serial, const SurfacePaintRevision& current_revision,
    const GpuPaintPageSemanticIdentityV2& current_identity,
    uint64_t receipt_serial) noexcept
{
    return expected_serial != 0u && target_identity.valid() &&
        target_revision == current_revision && target_identity == current_identity &&
        receipt_serial == expected_serial;
}

} // namespace Slic3r::GUI

#endif
