#ifndef slic3r_SurfacePaint_SurfacePaintTypes_hpp_
#define slic3r_SurfacePaint_SurfacePaintTypes_hpp_

// Public, CPU-owned contracts for surface painting. These value types describe
// logical paint identity and numerical policy; they deliberately contain no GL
// handles, physical page slots, allocator state, or GUI ownership. Brush
// coordinates are world-space, while cell geometry may be mesh-local and must
// use an explicit transform metric when distances cross that boundary. Values
// are immutable-by-convention snapshots and are safe to copy between worker
// threads, a GL dispatch thread, and persistence code. This module does not
// perform painting, publish committed state, or synchronize GPU memory.

#include "SurfacePaintGeometry.hpp"
#include "libslic3r/libslic3r.h"

#include <array>
#include <cstdint>
#include <string>

namespace Slic3r {

inline constexpr uint32_t kSurfacePaintContractVersion = 1u;
inline constexpr uint16_t kSurfacePaintMaxLevel = 16u;
// Match the application filament limit, including mixed filaments. State 0
// remains erase; the byte-sized structural sentinels stay outside this range.
inline constexpr uint32_t kSurfacePaintMaterialCount = kMaxPaintFilamentId;
static_assert(kMaxPaintFilamentId <= 127u, "IndexedEdge reserves seven bits for a material ID");

// Validate raw GPU/legacy codes before narrowing to the byte-sized enum.
inline constexpr bool surface_paint_state_code_is_valid(uint64_t state)
{
    return state <= kSurfacePaintMaterialCount;
}

// Compatibility name used by the precision contract. The existing geometry
// value owns matrix materialization and singular-value computation; aliasing
// it here avoids two transform-metric definitions that could diverge between
// CPU fallback and GPU session setup. It remains a CPU value with no GL state.
using PaintTransformMetric = SurfacePaintTransformMetric;

// A stable logical location in the dyadic source-facet hierarchy. child_path
// packs two child bits per level in root-first, least-significant-bit order:
// the root child occupies bits [1:0], and depth N occupies [2*N-1:2*N-2]. The
// root is (level=0, child_path=0). A GPU physical slot or page generation is
// intentionally absent because it is transient runtime storage and must never
// be serialized or used as identity.
struct SurfacePaintCellKey {
    uint32_t facet_id = 0;
    uint16_t level = 0;
    uint64_t child_path = 0;

    bool operator==(const SurfacePaintCellKey& other) const;
    bool operator!=(const SurfacePaintCellKey& other) const { return !(*this == other); }
    bool operator<(const SurfacePaintCellKey& other) const;
};

bool surface_paint_cell_key_is_valid(const SurfacePaintCellKey& key);
std::string surface_paint_cell_key_debug_string(const SurfacePaintCellKey& key);
uint64_t surface_paint_cell_key_hash(const SurfacePaintCellKey& key);

// Discrete business state. Visual anti-aliasing and fractional coverage are
// carried separately by PaintCoverageEstimate and must not be encoded here.
enum class SurfacePaintState : uint8_t {
    Unpainted = 0,
    Material1 = 1,
    Material2 = 2,
    Material3 = 3,
    Material4 = 4,
    Material5 = 5,
    // Values 6..kSurfacePaintMaterialCount are also printable material IDs.
    // Structural-only sentinel used by an exact legacy bootstrap overlay.
    // It means "read the immutable TriangleSelector baseline" and is never a
    // printable material, a brush target, or a legacy annotation state. The
    // value deliberately stays outside the application material range and
    // away from Invalid so mixed hierarchy nodes keep their existing grammar.
    Inherited = 254,
    Invalid   = 255
};

inline constexpr bool surface_paint_hierarchy_state_code_is_valid(uint64_t state)
{
    return surface_paint_state_code_is_valid(state) ||
           state == static_cast<uint64_t>(SurfacePaintState::Inherited);
}

bool surface_paint_state_is_valid(SurfacePaintState state);
// Hierarchy storage accepts the structural Inherited sentinel in addition to
// business states. Callers that consume an actual material must continue to
// use surface_paint_state_is_valid() and therefore reject Inherited.
bool surface_paint_hierarchy_state_is_valid(SurfacePaintState state);
const char* surface_paint_state_name(SurfacePaintState state);

// Revision tuple used to reject stale GPU readback and to order persistence
// events. Each component is owned by the layer named by its field and is only
// advanced by that layer; zero is a valid initial revision.
struct SurfacePaintRevision {
    uint64_t mesh_revision = 0;
    uint64_t domain_revision = 0;
    uint64_t commit_revision = 0;
    uint64_t stroke_id = 0;

    bool operator==(const SurfacePaintRevision& other) const;
    bool operator!=(const SurfacePaintRevision& other) const { return !(*this == other); }
    bool operator<(const SurfacePaintRevision& other) const;
};

std::string surface_paint_revision_debug_string(const SurfacePaintRevision& revision);
uint64_t surface_paint_revision_hash(const SurfacePaintRevision& revision);

// The primitive recorded by a brush event. The endpoints and normal below are
// world-space and use application length units (normally millimetres).
enum class PaintBrushPrimitive : uint8_t {
    Circle = 0,
    Sphere = 1,
    Capsule = 2,
    ProjectedCapsule = 3,
    Invalid = 255
};

struct PaintBrushFootprint {
    PaintBrushPrimitive primitive = PaintBrushPrimitive::Circle;
    std::array<float, 3> start_world{{0.f, 0.f, 0.f}};
    std::array<float, 3> end_world{{0.f, 0.f, 0.f}};
    std::array<float, 3> normal_world{{0.f, 0.f, 1.f}};
    float radius_world = 0.f;

    bool operator==(const PaintBrushFootprint& other) const;
    bool operator!=(const PaintBrushFootprint& other) const { return !(*this == other); }
    bool operator<(const PaintBrushFootprint& other) const;
};

bool surface_paint_brush_footprint_is_valid(const PaintBrushFootprint& footprint);
uint64_t surface_paint_brush_footprint_hash(const PaintBrushFootprint& footprint);
std::string surface_paint_brush_footprint_debug_string(const PaintBrushFootprint& footprint);

// Conservative relation between a brush footprint and a hierarchy cell. A
// Boundary result is intentionally conservative and may be refined; it must
// never be silently treated as Outside merely to save work.
enum class PaintFootprintRelation : uint8_t {
    Outside = 0,
    Inside = 1,
    Boundary = 2,
    Invalid = 255
};

const char* paint_footprint_relation_name(PaintFootprintRelation relation);
bool paint_footprint_relation_is_valid(PaintFootprintRelation relation);

// Quantized coverage and a conservative quantized error bound. Both values
// use the inclusive [0, 65535] u16 domain. relation remains categorical and
// is not inferred from coverage, which keeps visual AA separate from commit
// state decisions.
struct PaintCoverageEstimate {
    uint16_t coverage_u16 = 0;
    uint16_t error_bound_u16 = 0;
    PaintFootprintRelation relation = PaintFootprintRelation::Outside;

    bool operator==(const PaintCoverageEstimate& other) const;
    bool operator!=(const PaintCoverageEstimate& other) const { return !(*this == other); }
    bool operator<(const PaintCoverageEstimate& other) const;
    float coverage_fraction() const;
    float error_fraction() const;
};

std::string paint_coverage_estimate_debug_string(const PaintCoverageEstimate& estimate);
uint64_t paint_coverage_estimate_hash(const PaintCoverageEstimate& estimate);

// Numerical and resource policy shared by CPU reference code and GPU session
// setup. epsilon_abs and radius_world use world/application length units;
// quality_divisor is deliberately configurable even though the first contract
// uses q=4. max_lod and max_cells define explicit failure bounds rather than
// permitting an unbounded refinement request.
struct PaintPrecisionContract {
    uint32_t contract_version = kSurfacePaintContractVersion;
    // float epsilon_abs = 0.001f;
    float epsilon_abs = 0.05f;
    float quality_divisor = 4.f;
    float coverage_commit_threshold = 0.5f;
    float coverage_tie_epsilon = 1e-5f;
    uint16_t max_lod = 16;
    uint64_t max_cells = 4000000;

    bool operator==(const PaintPrecisionContract& other) const;
    bool operator!=(const PaintPrecisionContract& other) const { return !(*this == other); }
    bool operator<(const PaintPrecisionContract& other) const;
};

PaintPrecisionContract surface_paint_default_precision_contract();
bool surface_paint_precision_contract_is_valid(const PaintPrecisionContract& contract);
std::string surface_paint_precision_contract_debug_string(const PaintPrecisionContract& contract);
uint64_t surface_paint_precision_contract_hash(const PaintPrecisionContract& contract);

// Computes the target cell edge in world units. Non-positive or non-finite
// radius returns zero, allowing callers to reject the request before GPU work.
float surface_paint_target_cell_size(float radius_world,
                                     const PaintPrecisionContract& contract);

} // namespace Slic3r

#endif // slic3r_SurfacePaint_SurfacePaintTypes_hpp_
