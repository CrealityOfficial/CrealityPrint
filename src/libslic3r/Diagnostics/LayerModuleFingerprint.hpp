#ifndef slic3r_Diagnostics_LayerModuleFingerprint_hpp_
#define slic3r_Diagnostics_LayerModuleFingerprint_hpp_

#include <string>

namespace Slic3r {
class PrintObject;
class ExtrusionEntity;
class SurfaceColorData;
namespace Diagnostics {

enum class LayerModule { Wall, Infill };

#if defined(SLIC3R_DIAGNOSTICS_FINGERPRINT_ENABLED)
// Boundaries execute outside layer workers. Rebuilds receive a distinct paired
// invocation in the report, never an address or a scheduling-dependent ID.
void fingerprint_layer_module(const PrintObject &object, LayerModule module,
                              bool input, bool typed_slices, bool rebuild = false) noexcept;
// Cached preparation can survive invalidation of infill/ironing. Do not
// duplicate an input already captured before an actual preparation run.
void fingerprint_prepared_infill_if_needed(const PrintObject &object, bool typed_slices) noexcept;
namespace Detail {
// Value-only contract serializers, also used by focused mutation tests.
std::string layer_module_digest(const PrintObject &object, LayerModule module,
                                bool input, bool typed_slices, bool rebuild);
std::string extrusion_contract_digest(const ExtrusionEntity &entity);
std::string surface_color_contract_digest(const SurfaceColorData &data);
}
#else
inline void fingerprint_layer_module(const PrintObject &, LayerModule,
                                     bool, bool, bool = false) noexcept {}
inline void fingerprint_prepared_infill_if_needed(const PrintObject &, bool) noexcept {}
#endif

} // namespace Diagnostics
} // namespace Slic3r
#endif
