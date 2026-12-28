#ifndef slic3r_SurfacePaintPaletteAppend_hpp_
#define slic3r_SurfacePaintPaletteAppend_hpp_

#include <cstddef>
#include <limits>
#include <vector>

namespace Slic3r {

// Operation context, never inferred merely from an identity mapping. A physical
// append can preserve painting only when no old or new virtual IDs participate.
struct SurfacePaintPhysicalPaletteAppend {
    size_t old_physical_count = 0u;
    size_t new_physical_count = 0u;

    bool valid() const noexcept
    {
        return old_physical_count != 0u && new_physical_count > old_physical_count &&
            new_physical_count <= std::numeric_limits<unsigned int>::max();
    }
};

inline SurfacePaintPhysicalPaletteAppend surface_paint_physical_palette_append(
    size_t old_physical_count, size_t new_physical_count,
    size_t old_virtual_count, size_t new_virtual_count, bool deleting_filament,
    const std::vector<unsigned int>& remap) noexcept
{
    const SurfacePaintPhysicalPaletteAppend append{old_physical_count, new_physical_count};
    if (!append.valid() || deleting_filament || old_virtual_count != 0u ||
        new_virtual_count != 0u || remap.size() != old_physical_count)
        return {};
    for (size_t i = 0u; i < remap.size(); ++i)
        if (remap[i] != i + 1u)
            return {};
    return append;
}

// The complete small state index proves that no used state needs the legacy
// out-of-range clearing rule. Missing/partial caches stay on the existing path;
// this check never decodes or copies the annotation's serialized triangles.
inline bool surface_paint_palette_append_preserves_states(
    const SurfacePaintPhysicalPaletteAppend& append, bool annotation_empty,
    const std::vector<bool>& used_states, size_t expected_state_count) noexcept
{
    if (!append.valid() || expected_state_count < 2u ||
        append.new_physical_count >= expected_state_count)
        return false;
    if (annotation_empty)
        return true;
    if (used_states.size() != expected_state_count)
        return false;
    bool known = false;
    for (size_t state = 0u; state < used_states.size(); ++state) {
        if (!used_states[state])
            continue;
        known = true;
        if (state > append.old_physical_count)
            return false;
    }
    return known;
}

} // namespace Slic3r

#endif
