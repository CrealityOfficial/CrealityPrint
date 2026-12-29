#ifndef slic3r_GUI_DoubleWallColorChange_hpp_
#define slic3r_GUI_DoubleWallColorChange_hpp_

#include "libslic3r/MixedFilament.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace Slic3r::GUI {

inline const std::array<const char*, 3>& double_wall_color_parameters()
{
    static const std::array<const char*, 3> keys = {
        "wall_sequence", "outer_wall_line_width", "inner_wall_line_width"};
    return keys;
}

inline bool is_double_wall_color_parameter(const std::string& base_key)
{
    const auto& keys = double_wall_color_parameters();
    return std::find(keys.begin(), keys.end(), base_key) != keys.end();
}

// Config diffs ignore options absent from the monitored config. Keep its
// whitelist aligned with every parameter that can refresh double-wall colors.
inline std::vector<std::string> with_double_wall_color_parameters(std::vector<std::string> keys)
{
    for (const char* key : double_wall_color_parameters())
        if (std::find(keys.begin(), keys.end(), key) == keys.end())
            keys.emplace_back(key);
    return keys;
}

// A public two-wall recipe needs a warning even before it is assigned to a
// model. Hidden inner-wall helpers do not qualify on their own.
inline bool has_double_wall_filament(size_t num_physical,
                                     const MixedFilamentManager& mixed_filaments)
{
    const size_t total_filaments = mixed_filaments.total_filaments(num_physical);
    for (const MixedFilament& mixed : mixed_filaments.mixed_filaments()) {
        if (mixed.internal || !mixed.is_available(num_physical))
            continue;
        for (unsigned int inner_id : mixed.inner_wall_filaments) {
            if (inner_id >= 1 && inner_id <= total_filaments)
                return true;
        }
    }
    return false;
}

} // namespace Slic3r::GUI

#endif
