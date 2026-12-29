#ifndef slic3r_GUI_FilamentSelection_hpp_
#define slic3r_GUI_FilamentSelection_hpp_

#include "libslic3r/MixedFilament.hpp"

#include <cstddef>
#include <unordered_map>
#include <vector>

namespace Slic3r::GUI {

// Visibility only: incomplete public rows remain listed so they can be repaired.
// Internal inner-wall helpers retain their IDs and remain available to slicing.
inline bool is_user_visible_filament(unsigned int filament_id,
                                     size_t num_physical,
                                     const MixedFilamentManager& mixed_filaments)
{
    if (filament_id == 0)
        return false;
    if (filament_id <= num_physical)
        return true;
    const MixedFilament* mixed = mixed_filaments.mixed_filament_from_id(filament_id, num_physical);
    return mixed != nullptr && !mixed->internal;
}

// Return original 1-based IDs; hiding a helper must never renumber later rows.
inline std::vector<unsigned int> user_visible_filament_ids(size_t num_physical,
                                                          const MixedFilamentManager& mixed_filaments)
{
    std::vector<unsigned int> ids;
    ids.reserve(mixed_filaments.total_filaments(num_physical));
    for (size_t id = 1; id <= num_physical; ++id)
        ids.push_back(static_cast<unsigned int>(id));

    unsigned int filament_id = static_cast<unsigned int>(num_physical + 1);
    for (const MixedFilament& mixed : mixed_filaments.mixed_filaments()) {
        if (!mixed.occupies_virtual_slot())
            continue;
        if (!mixed.internal)
            ids.push_back(filament_id);
        ++filament_id;
    }
    return ids;
}

// M labels follow the public owners' list order, independently of helper slot
// order. Recompute them for display only: real IDs and persisted ownership stay
// unchanged, including when an owner temporarily selects another inner material.
inline std::unordered_map<unsigned int, unsigned int> private_inner_mix_ordinals(
    size_t num_physical, const MixedFilamentManager& mixed_filaments)
{
    std::unordered_map<unsigned int, unsigned int> ordinals;
    unsigned int ordinal = 0;
    for (const MixedFilament& owner : mixed_filaments.mixed_filaments()) {
        if (owner.internal || !owner.occupies_virtual_slot())
            continue;
        const unsigned int helper_id =
            mixed_filaments.owned_inner_wall_filament_id(owner.stable_id, num_physical);
        if (helper_id != 0)
            ordinals.emplace(helper_id, ++ordinal);
    }
    return ordinals;
}

} // namespace Slic3r::GUI

#endif
