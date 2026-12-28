#ifndef slic3r_TextureMappingTargetColor_hpp_
#define slic3r_TextureMappingTargetColor_hpp_

#include "TextureMappingOffset.hpp"
#include "SurfaceColorData.hpp"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {

class ModelObject;
class ModelVolume;
class ModelInstance;
class MixedFilamentManager;
class TextureMappingRegionBaseSnapshot;

// Per-worker value state. Copies have independent cell/face hints, while the
// immutable snapshot owner prevents stale identities after edits or destruction.
// One cursor must not be queried concurrently; copy it into each worker instead.
class TextureMappingRegionBaseQueryCursor final
{
public:
    TextureMappingRegionBaseQueryCursor() = default;
    void reset() noexcept {
        m_owner.reset(); m_has_cell = false; m_boundary_faces.clear();
    }
private:
    friend class TextureMappingRegionBaseSnapshot;
    std::shared_ptr<const void> m_owner;
    std::array<int, 3> m_cell {{0, 0, 0}};
    int m_membership { -2 };
    bool m_has_cell { false };
    std::vector<int> m_boundary_faces;
};

// Resolve the saved binding independently of projection state. GUI binding and
// projection editing must retain an object that has not received an image yet.
// Historical object-wall bindings remain readable for older projects.
const TextureMappingZone *texture_mapping_object_zone(
    const ModelObject &object, const TextureMappingManager &manager) noexcept;

// Inspect committed model-part projection sources, including old RGBA facet
// projections. Ordinary MMU paint and vertex colors do not activate ImageMap.
// Presence is separate from validity: malformed sources still reach validation.
// No face orientation or current-layer coverage test is applied.
bool has_texture_mapping_projection(const ModelObject &object) noexcept;

// Slicing and executable-tool collection use this gate; persistence and editing
// continue to use texture_mapping_object_zone().
const TextureMappingZone *active_texture_mapping_object_zone(
    const ModelObject &object, const TextureMappingManager &manager) noexcept;

// Return the dormant legacy wall binding to ignore in object/model-part roles,
// or zero when ordinary inheritance needs no filtering.
int inactive_legacy_texture_mapping_wall(
    const ModelObject &object, const TextureMappingManager &manager) noexcept;

// Follow the generic material inheritance order; zero means inherit, while
// malformed negative assignments remain invalid instead of selecting tool 1.
unsigned int resolve_texture_mapping_base_runtime_id(
    const ModelObject &object, const ModelVolume &volume, unsigned int default_runtime_id = 1);

// Runtime IDs select physical display colors or available mixed-filament
// display colors. A Texture zone is a mapping recipe, never a target color.
std::optional<SolverColorRGB> resolve_texture_mapping_target_color(
    unsigned int runtime_id, const MixedFilamentManager &mixed,
    const std::vector<std::string> &physical_colors);

// An immutable, independently owned appearance snapshot. NONE painting uses
// the effective generic object/volume filament; painted leaves override it;
// image coverage is composited over that result before inverse color solving.
class TextureMappingTargetColorResolver final
{
public:
    TextureMappingTargetColorResolver(const ModelObject &object,
                                      const ModelVolume &volume,
                                      const MixedFilamentManager &mixed,
                                      const std::vector<std::string> &physical_colors,
                                      unsigned int default_runtime_id = 1);

    bool valid() const noexcept;
    std::optional<SolverColorRGB> base_rgb() const noexcept;
    const RgbaFacetsData *painted_targets() const noexcept;

    TextureMappingRgbSampleResult sample_underlay(size_t triangle_index,
                                                  const Vec3f &mesh_local_point) const;
    TextureMappingRgbSampleResult sample(size_t triangle_index,
                                        const Vec3f &mesh_local_point) const;

    // Use known raster weights directly, avoiding a lossy mesh-point round trip
    // on narrow triangles. Weights must be finite, sum to one and lie inside
    // the triangle (with the same boundary tolerance as point queries).
    TextureMappingRgbSampleResult sample_underlay_barycentric(size_t triangle_index,
                                                             const Vec3d &weights) const;
    TextureMappingRgbSampleResult sample_barycentric(size_t triangle_index,
                                                    const Vec3d &weights) const;

    // Region base colors replace only unpainted/NONE underlay. Explicit MMU
    // leaves and image alpha coverage retain their ordinary precedence.
    TextureMappingRgbSampleResult sample_underlay(size_t triangle_index,
        const Vec3f &mesh_local_point, const SolverColorRGB &region_base) const;
    TextureMappingRgbSampleResult sample(size_t triangle_index,
        const Vec3f &mesh_local_point, const SolverColorRGB &region_base) const;
    TextureMappingRgbSampleResult sample_underlay_barycentric(size_t triangle_index,
        const Vec3d &weights, const SolverColorRGB &region_base) const;
    TextureMappingRgbSampleResult sample_barycentric(size_t triangle_index,
        const Vec3d &weights, const SolverColorRGB &region_base) const;

    // Evaluate spatial underlay only when image/raw coverage needs it. Opaque
    // source hits keep their original colors without per-texel containment.
    TextureMappingRgbSampleResult sample_barycentric(size_t triangle_index,
        const Vec3d &weights, const TextureMappingRegionBaseSnapshot &region_base) const;
    TextureMappingRgbSampleResult sample_barycentric(size_t triangle_index,
        const Vec3d &weights, const TextureMappingRegionBaseSnapshot &region_base,
        double slice_z) const;
    TextureMappingRgbSampleResult sample_barycentric(size_t triangle_index,
        const Vec3d &weights, const TextureMappingRegionBaseSnapshot &region_base,
        TextureMappingRegionBaseQueryCursor &cursor) const;
    TextureMappingRgbSampleResult sample_barycentric(size_t triangle_index,
        const Vec3d &weights, const TextureMappingRegionBaseSnapshot &region_base,
        double slice_z, TextureMappingRegionBaseQueryCursor &cursor) const;

private:
    struct Impl;
    std::shared_ptr<const Impl> m_impl;
};

// Independently owned regional target-color snapshot for GUI workers. Queries
// use the original model-part mesh's local coordinates in double precision.
// Height ranges use the selected instance's print Z; modifier containment uses
// immutable triangle acceleration structures, never live model pointers.
class TextureMappingRegionBaseSnapshot final
{
public:
    TextureMappingRegionBaseSnapshot(const ModelObject &object, const ModelVolume &volume,
        const MixedFilamentManager &mixed, const std::vector<std::string> &physical_colors,
        unsigned int default_runtime_id = 1, const ModelInstance *instance = nullptr);
    // Explicitly disable only memoization for independent exact-query checks.
    TextureMappingRegionBaseSnapshot(const ModelObject &object, const ModelVolume &volume,
        const MixedFilamentManager &mixed, const std::vector<std::string> &physical_colors,
        unsigned int default_runtime_id, const ModelInstance *instance, bool enable_cell_cache);
    bool valid() const noexcept;
    bool has_overrides() const noexcept;
    std::optional<SolverColorRGB> base_rgb() const noexcept;
    const std::string &signature() const noexcept;
    TextureMappingRgbSampleResult sample(const Vec3d &mesh_local_point) const;
    // Slicing already knows the exact plane, including instance/shrinkage/Z scheduling.
    TextureMappingRgbSampleResult sample_at_print_z(const Vec3d &mesh_local_point, double slice_z) const;
    TextureMappingRgbSampleResult sample(const Vec3d &mesh_local_point,
        TextureMappingRegionBaseQueryCursor &cursor) const;
    TextureMappingRgbSampleResult sample_at_print_z(const Vec3d &mesh_local_point, double slice_z,
        TextureMappingRegionBaseQueryCursor &cursor) const;

    // Cheap scene invalidation key: no triangle traversal or index creation.
    static std::string signature_for(const ModelObject &object, const ModelVolume &volume,
        const MixedFilamentManager &mixed, const std::vector<std::string> &physical_colors,
        unsigned int default_runtime_id = 1, const ModelInstance *instance = nullptr);
private:
    bool bind_cursor(TextureMappingRegionBaseQueryCursor &cursor) const;
    struct Impl;
    std::shared_ptr<const Impl> m_impl;
};

// Reuse immutable appearance snapshots during one serial export. Entries own
// their mesh/source data. Palette/base and source/paint revisions form a cheap
// key; no facet stream is hashed or scanned on a cache hit. Clear between
// exports even when a Print instance is reused.
class TextureMappingTargetColorResolverCache final
{
public:
    TextureMappingTargetColorResolverCache();
    ~TextureMappingTargetColorResolverCache();
    TextureMappingTargetColorResolverCache(const TextureMappingTargetColorResolverCache &) = delete;
    TextureMappingTargetColorResolverCache &operator=(const TextureMappingTargetColorResolverCache &) = delete;

    std::shared_ptr<const TextureMappingTargetColorResolver> resolve(
        const ModelObject &object, const ModelVolume &volume,
        const MixedFilamentManager &mixed, const std::vector<std::string> &physical_colors,
        unsigned int default_runtime_id = 1);
    void clear() noexcept;
    size_t size() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace Slic3r
#endif
