#ifndef slic3r_DualWallFilamentFallback_hpp_
#define slic3r_DualWallFilamentFallback_hpp_

#include <cstddef>
#include <string>
#include <vector>

namespace Slic3r {

class MixedFilamentManager;

struct DualWallFilamentFallback {
    std::string definitions;
    // old 1-based filament ID - 1 -> new 1-based ID; 0 means no valid replacement.
    std::vector<unsigned int> id_remap;
    bool needed = false;
};

// Construct the legacy view without changing the live manager. Ordinary mixed
// rows retain their order and allocation state; pure rows resolve to their
// physical color, while hidden helpers resolve to their owner's legacy color.
DualWallFilamentFallback make_dual_wall_filament_fallback(
    const MixedFilamentManager& manager, size_t num_physical);

// Remap a single triangle's 3MF MMU paint string, retaining its subdivision tree.
// NONE remains NONE; source IDs outside the map become NONE. An empty map is a
// no-op. Malformed encodings or unsupported states throw std::invalid_argument
// so callers cannot save partially converted filament assignments.
std::string remap_dual_wall_paint(const std::string& paint,
                                const std::vector<unsigned int>& id_remap);

} // namespace Slic3r

#endif
