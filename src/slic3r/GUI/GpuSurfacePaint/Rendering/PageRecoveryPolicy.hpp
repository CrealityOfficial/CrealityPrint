#ifndef slic3r_GUI_PageRecoveryPolicy_hpp_
#define slic3r_GUI_PageRecoveryPolicy_hpp_

#include "../Authority/CanonicalStoreValue.hpp"

namespace Slic3r::GUI {

// The independent CPU-derived display must describe the current committed
// Page, including a terminal stroke descended from a Store/3MF origin. That
// origin's matches_archive() intentionally recognizes only its initial archive
// and cannot authorize (or disqualify) a subsequent Page-native publication.
// valid() instead checks the receipt, its complete semantic identity and exact
// immutable owners. It also permits a history-relabelled logical revision.
inline bool gpu_paint_page_recovery_matches_current(
    const GpuPaintCanonicalPageBaseline& installed,
    const GpuPaintCanonicalPageBaseline& current,
    uint64_t mesh_revision, uint64_t domain_revision, uint32_t root_count) noexcept
{
    return installed.valid() && current.valid() &&
        installed.page_authority && current.page_authority &&
        installed.default_state == SurfacePaintState::Unpainted &&
        installed.revision == current.revision &&
        installed.semantic_identity == current.semantic_identity &&
        installed.root_count == current.root_count &&
        installed.default_state == current.default_state &&
        installed.receipt == current.receipt &&
        installed.archive == current.archive &&
        installed.canonical_source == current.canonical_source &&
        installed.revision.mesh_revision == mesh_revision &&
        installed.revision.domain_revision == domain_revision &&
        installed.root_count == root_count;
}


// A retained Page can be exact before its disposable GPU metadata is Ready.
// This grants only a provisional entry frame. The existing conversion owner
// keeps input blocked and polls the staged residency on its normal wakeup.
struct GpuPaintPageEntryPendingDisplayState {
    bool conversion_active = false;
    bool selector_deferred = false;
    // An eager selector from an empty annotation may still have no exact CPU
    // projection of the restored Page; the mirror retains that deferred state.
    bool cpu_mirror_deferred = false;
    bool input_idle = false;
    bool residency_pending = false;
    bool residency_matches = false;
    // The caller must obtain the current Model/Registry publication proof,
    // including its exact owner, annotation token and immutable Page receipt.
    bool publication_current = false;
    bool render_resources_ready = false;
    bool page_authority_active = false;
    bool lookup_fault = false;
    bool circuit_broken = false;
};

inline bool gpu_paint_page_entry_pending_wait_valid(
    const GpuPaintPageEntryPendingDisplayState& state,
    const GpuPaintCanonicalPageBaseline& staged,
    const GpuPaintCanonicalPageBaseline& current,
    uint64_t mesh_revision, uint64_t domain_revision, uint32_t root_count) noexcept
{
    return state.conversion_active && (state.selector_deferred || state.cpu_mirror_deferred) &&
        state.input_idle &&
        state.residency_pending && state.residency_matches && state.publication_current &&
        state.render_resources_ready && state.page_authority_active &&
        !state.lookup_fault && !state.circuit_broken &&
        gpu_paint_page_recovery_matches_current(
            staged, current, mesh_revision, domain_revision, root_count);
}

} // namespace Slic3r::GUI

#endif
