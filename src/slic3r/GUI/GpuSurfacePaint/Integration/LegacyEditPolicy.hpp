#ifndef slic3r_GUI_GpuPaintLegacyEditPolicy_hpp_
#define slic3r_GUI_GpuPaintLegacyEditPolicy_hpp_
#include "../Authority/CanonicalStoreValue.hpp"
namespace Slic3r::GUI {
// The canonical owner retains redo at cursor zero and remains authoritative
// when its GPU circuit is broken. A pristine imported projection is permitted.
inline bool gpu_paint_legacy_edit_preserves_page_history(const GpuPaintCanonicalStoreOwner* owner)
{
    if (owner == nullptr) return true;
    const auto current = owner->current();
    return owner->history_size() == 0u &&
        !(current != nullptr && current->authority_eligible()) &&
        !owner->current_page_baseline().page_authority;
}
} // namespace Slic3r::GUI
#endif
