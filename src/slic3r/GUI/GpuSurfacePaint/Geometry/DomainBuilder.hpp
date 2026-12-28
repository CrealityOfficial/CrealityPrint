#ifndef slic3r_GUI_GpuPaintDomainBuilder_hpp_
#define slic3r_GUI_GpuPaintDomainBuilder_hpp_

// Module contract:
// Builds immutable, mesh-derived domain records on the CPU. Builders read the
// supplied TriangleMesh for the duration of the call and return self-contained
// records; they retain no mesh pointer, allocate no OpenGL object, and never
// mutate committed paint state.

#include "Domain.hpp"

namespace Slic3r {
class TriangleMesh;
}

namespace Slic3r::GUI {

// Builds the compatibility domain with one logical page/cell per source facet.
// An empty or invalid mesh produces a result whose valid() method is false.
GpuPaintDomainBuildResult build_facet_compat_domain(const TriangleMesh& mesh);

// Builds the current fixed-resolution barycentric micro-cell domain, including
// intra-facet and cross-facet neighbor records. Budget/geometry failures return
// an invalid result; this function does not choose a runtime fallback.
GpuPaintDomainBuildResult build_micro_cell_domain(const TriangleMesh& mesh);

// Dispatches to the requested builder. Unsupported/disabled modes return an
// invalid result; the caller owns any compatibility fallback. The returned mode
// records what was actually built and must be checked before upload.
GpuPaintDomainBuildResult build_domain_from_mesh(
    const TriangleMesh& mesh,
    GpuPaintDomainMode  requested_mode = GpuPaintDomainMode::FacetCompat);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintDomainBuilder_hpp_
