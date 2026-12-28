#ifndef slic3r_DoubleWallValidation_hpp_
#define slic3r_DoubleWallValidation_hpp_

#include "MixedFilament.hpp"
#include "PrintConfig.hpp"

#include <cstddef>

namespace Slic3r {

inline constexpr const char* kDoubleWallWallLoopsValidationMessage =
    "Effective regions using outer/inner wall mixed filaments require at least two wall loops. Increase Wall loops to 2 or more.";

inline constexpr const char* kDoubleWallWallGeneratorValidationMessage =
    "Outer/inner wall mixed filaments cannot be used with the Arachne wall generator. Set Wall generator to Classic.";

// This is a project-level requirement: a public recipe qualifies before it is
// assigned to a model. Internal helpers alone do not enable the requirement.
inline bool has_public_double_wall_filament(size_t num_physical,
                                            const MixedFilamentManager& mixed_filaments)
{
    const size_t total_filaments = mixed_filaments.total_filaments(num_physical);
    for (const MixedFilament& mixed : mixed_filaments.mixed_filaments()) {
        if (mixed.internal || !mixed.is_available(num_physical))
            continue;
        for (unsigned int inner_id : mixed.inner_wall_filaments)
            if (inner_id >= 1 && inner_id <= total_filaments)
                return true;
    }
    return false;
}

inline bool requires_double_wall_wall_loops(int wall_loops, size_t num_physical,
                                           const MixedFilamentManager& mixed_filaments)
{
    return wall_loops < 2 && has_public_double_wall_filament(num_physical, mixed_filaments);
}

inline bool requires_double_wall_classic_generator(PerimeterGeneratorType wall_generator, size_t num_physical,
                                                   const MixedFilamentManager& mixed_filaments)
{
    return wall_generator == PerimeterGeneratorType::Arachne &&
           has_public_double_wall_filament(num_physical, mixed_filaments);
}

} // namespace Slic3r

#endif
