#ifndef slic3r_FilamentManagerInitialization_hpp_
#define slic3r_FilamentManagerInitialization_hpp_

#include "TextureMapping.hpp"

#include <cstddef>

namespace Slic3r {

class DynamicPrintConfig;
class MixedFilamentManager;

// Restore both families from one configuration snapshot before their runtime
// IDs are exposed to the UI or model. This is initialization, not an ID remap:
// live edits must continue to use the existing namespace transactions.
// Configurations and role assignments are never rewritten. Unsupported Texture
// definitions are loaded as protected data with their original bytes intact.
TextureMappingLoadResult initialize_runtime_filament_managers(
    const DynamicPrintConfig &config,
    size_t num_physical,
    MixedFilamentManager &mixed_manager,
    TextureMappingManager &texture_manager);

} // namespace Slic3r

#endif
