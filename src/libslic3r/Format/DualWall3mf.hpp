#ifndef slic3r_DualWall3mf_hpp_
#define slic3r_DualWall3mf_hpp_

#include <memory>
#include <string>

namespace Slic3r {
class DynamicPrintConfig;

// Operates on the completed temporary archive, never on the live project.
bool make_dual_wall_3mf_compatible(const std::string& archive_path,
                                  const DynamicPrintConfig& config, std::string& error);

struct DualWall3mfRestore {
    std::string path;
    ~DualWall3mfRestore();
};

// Null means the standard, legacy-readable archive should be used. Restoration
// is all-or-nothing and precedes configuration normalization and ID validation.
std::unique_ptr<DualWall3mfRestore> restore_dual_wall_3mf(const std::string& archive_path);
}
#endif
