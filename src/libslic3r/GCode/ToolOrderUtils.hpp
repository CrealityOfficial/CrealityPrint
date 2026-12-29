#ifndef slic3r_ToolOrderUtils_hpp_
#define slic3r_ToolOrderUtils_hpp_

#include <optional>
#include <vector>

namespace Slic3r {
std::vector<unsigned int> minimum_flush_nozzle_order(const std::vector<std::vector<float>> &wipe_volumes,
    std::vector<unsigned int> filaments, std::optional<unsigned int> resident);
}
#endif
