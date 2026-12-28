#ifndef slic3r_FloatingShellCooling_hpp_
#define slic3r_FloatingShellCooling_hpp_

#include <string_view>

namespace Slic3r::FloatingShellCooling {

// Private layer G-code markers consumed by GCodeEditor after cooling.
inline constexpr std::string_view start = ";_FVS_START";
inline constexpr std::string_view end   = ";_FVS_END";

} // namespace Slic3r::FloatingShellCooling

#endif // slic3r_FloatingShellCooling_hpp_
