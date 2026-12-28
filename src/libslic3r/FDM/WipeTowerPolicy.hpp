#ifndef slic3r_WipeTowerPolicy_hpp_
#define slic3r_WipeTowerPolicy_hpp_

#include <string_view>

namespace Slic3r::WipeTowerPolicy {

constexpr bool automatic_width(bool tower_enabled, bool square_tower, bool corner_rib) noexcept
{
    return tower_enabled && (square_tower || corner_rib);
}

// The selected process may enable the tower even when this plate needs no visits.
enum class Route { Inactive, Pending, NoTower, Native, Mixed };

struct Plate {
    Route route = Route::Inactive;
    bool common_shell = false;
};

enum class FieldState { Editable, Pending, Automatic, Unsupported, NeedsShell };

// Apply these restrictions in addition to the normal process and printer controls.
constexpr FieldState field_state(const Plate &plate, std::string_view key, bool automatic, bool is_k3, bool multi_diameter)
{
    // Automatic width belongs to the process, even while the plate is being reapplied.
    if (plate.route != Route::Inactive && key == "prime_tower_width" && automatic)
        return FieldState::Automatic;
    if (multi_diameter && key == "prime_tower_skip_points")
        return FieldState::Unsupported;
    if (plate.route == Route::Pending)
        return FieldState::Pending;
    if (plate.route != Route::Mixed)
        return FieldState::Editable;

    if (!plate.common_shell && (key == "prime_tower_corner_rib_length" || key == "prime_tower_fillet_wall" ||
                                key == "wipe_tower_cone_angle"))
        return FieldState::NeedsShell;
    if (key == "wipe_tower_extra_interlayer_wipe_layers" ||
        (is_k3 && key == "prime_tower_enable_framework"))
        return FieldState::Unsupported;
    return FieldState::Editable;
}

constexpr bool available(FieldState state)
{
    return state == FieldState::Editable || state == FieldState::Pending;
}

} // namespace Slic3r::WipeTowerPolicy

#endif
