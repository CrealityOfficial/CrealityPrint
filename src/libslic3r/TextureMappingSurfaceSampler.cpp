#include "TextureMappingSurfaceSampler.hpp"
#include "ImageProjectionRawAtlas.hpp"
#include "TextureMappingTargetColor.hpp"

#include "Layer.hpp"
#include "ModelObject.hpp"
#include "ModelVolume.hpp"
#include "Print.hpp"
#include "SurfaceColorData.hpp"
#include "TriangleMesh.hpp"

#include <nlohmann/json.hpp>


#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Slic3r {
namespace {

constexpr double kMinimumQueryToleranceMm = 1e-5;
constexpr double kDistanceTieFactor       = 1e-12;

struct GridCell {
    int64_t x { 0 };
    int64_t y { 0 };

    bool operator==(const GridCell &rhs) const noexcept { return x == rhs.x && y == rhs.y; }
};

uint64_t mix_uint64(uint64_t value) noexcept
{
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

struct GridCellHash {
    size_t operator()(const GridCell &cell) const noexcept
    {
        const uint64_t hx = mix_uint64(static_cast<uint64_t>(cell.x));
        const uint64_t hy = mix_uint64(static_cast<uint64_t>(cell.y));
        return static_cast<size_t>(hx ^ (hy + 0x9e3779b97f4a7c15ULL + (hx << 6) + (hx >> 2)));
    }
};

bool finite_positive(double value) noexcept
{
    return std::isfinite(value) && value > 0.0;
}

bool grid_coordinate(double value, double cell_size, int64_t &coordinate) noexcept
{
    if (!std::isfinite(value) || !finite_positive(cell_size))
        return false;
    const double floored = std::floor(value / cell_size);
    if (!std::isfinite(floored) ||
        floored < static_cast<double>(std::numeric_limits<int64_t>::min()) ||
        floored > static_cast<double>(std::numeric_limits<int64_t>::max()))
        return false;
    coordinate = static_cast<int64_t>(floored);
    return true;
}

bool valid_triangle_indices(const indexed_triangle_set &mesh, size_t triangle_idx) noexcept
{
    if (triangle_idx >= mesh.indices.size())
        return false;
    const auto &triangle = mesh.indices[triangle_idx];
    return triangle[0] >= 0 && triangle[1] >= 0 && triangle[2] >= 0 &&
           static_cast<size_t>(triangle[0]) < mesh.vertices.size() &&
           static_cast<size_t>(triangle[1]) < mesh.vertices.size() &&
           static_cast<size_t>(triangle[2]) < mesh.vertices.size();
}

struct PlaneIntersectionPoint {
    Vec2d world_xy_mm { Vec2d::Zero() };
    Vec3d mesh_local_mm { Vec3d::Zero() };
    Vec3d barycentric { Vec3d::Zero() };
};

void add_unique_plane_point(std::vector<PlaneIntersectionPoint> &points,
                            const Vec3d                          &world,
                            const Vec3d                          &mesh_local,
                            const Vec3d                          &barycentric,
                            double                                epsilon_mm)
{
    if (!world.allFinite() || !mesh_local.allFinite())
        return;
    const Vec2d xy = world.head<2>();
    const double epsilon_sq = epsilon_mm * epsilon_mm;
    for (const PlaneIntersectionPoint &existing : points) {
        if ((existing.world_xy_mm - xy).squaredNorm() <= epsilon_sq)
            return;
    }
    points.push_back({ xy, mesh_local, barycentric });
}

bool triangle_plane_segment(const std::array<Vec3d, 3> &world,
                            const std::array<Vec3d, 3> &mesh_local,
                            double                      print_z_mm,
                            double                      plane_epsilon_mm,
                            PlaneIntersectionPoint     &out_a,
                            PlaneIntersectionPoint     &out_b)
{
    const double min_z = std::min({ world[0].z(), world[1].z(), world[2].z() });
    const double max_z = std::max({ world[0].z(), world[1].z(), world[2].z() });
    if (!std::isfinite(min_z) || !std::isfinite(max_z) ||
        print_z_mm < min_z - plane_epsilon_mm || print_z_mm > max_z + plane_epsilon_mm ||
        max_z - min_z <= plane_epsilon_mm)
        return false;

    const Vec3d local_cross = (mesh_local[1] - mesh_local[0]).cross(mesh_local[2] - mesh_local[0]);
    const Vec3d world_cross = (world[1] - world[0]).cross(world[2] - world[0]);
    const double area_epsilon_sq = plane_epsilon_mm * plane_epsilon_mm * plane_epsilon_mm * plane_epsilon_mm;
    if (!local_cross.allFinite() || !world_cross.allFinite() ||
        local_cross.squaredNorm() <= area_epsilon_sq || world_cross.squaredNorm() <= area_epsilon_sq)
        return false;

    std::vector<PlaneIntersectionPoint> points;
    points.reserve(3);
    constexpr std::array<std::array<size_t, 2>, 3> edges { {
        { 0, 1 }, { 1, 2 }, { 2, 0 }
    } };
    const std::array<Vec3d, 3> barycentrics { { Vec3d::UnitX(), Vec3d::UnitY(), Vec3d::UnitZ() } };
    for (const auto &edge : edges) {
        const size_t a = edge[0];
        const size_t b = edge[1];
        const double da = world[a].z() - print_z_mm;
        const double db = world[b].z() - print_z_mm;
        const bool a_on_plane = std::abs(da) <= plane_epsilon_mm;
        const bool b_on_plane = std::abs(db) <= plane_epsilon_mm;

        if (a_on_plane)
            add_unique_plane_point(points, world[a], mesh_local[a], barycentrics[a], plane_epsilon_mm);
        if (b_on_plane)
            add_unique_plane_point(points, world[b], mesh_local[b], barycentrics[b], plane_epsilon_mm);
        if (a_on_plane || b_on_plane)
            continue;

        if ((da < 0.0 && db > 0.0) || (da > 0.0 && db < 0.0)) {
            const double denominator = da - db;
            if (!std::isfinite(denominator) || std::abs(denominator) <= std::numeric_limits<double>::epsilon())
                continue;
            const double t = da / denominator;
            if (!std::isfinite(t) || t < -1e-9 || t > 1.0 + 1e-9)
                continue;
            const double clamped_t = std::clamp(t, 0.0, 1.0);
            add_unique_plane_point(points,
                                   world[a] + (world[b] - world[a]) * clamped_t,
                                   mesh_local[a] + (mesh_local[b] - mesh_local[a]) * clamped_t,
                                   barycentrics[a] + (barycentrics[b] - barycentrics[a]) * clamped_t,
                                   plane_epsilon_mm);
        }
    }

    if (points.size() < 2)
        return false;

    size_t best_a = 0;
    size_t best_b = 1;
    double best_length_sq = -1.0;
    for (size_t i = 0; i + 1 < points.size(); ++i) {
        for (size_t j = i + 1; j < points.size(); ++j) {
            const double length_sq = (points[i].world_xy_mm - points[j].world_xy_mm).squaredNorm();
            if (std::isfinite(length_sq) && length_sq > best_length_sq) {
                best_a = i;
                best_b = j;
                best_length_sq = length_sq;
            }
        }
    }
    if (!std::isfinite(best_length_sq) || best_length_sq <= plane_epsilon_mm * plane_epsilon_mm)
        return false;

    out_a = points[best_a];
    out_b = points[best_b];
    return true;
}

int texture_mapping_hex_digit(char value) noexcept
{
    return value >= '0' && value <= '9' ? value - '0' :
           value >= 'a' && value <= 'f' ? value - 'a' + 10 :
           value >= 'A' && value <= 'F' ? value - 'A' + 10 : -1;
}

enum class BackgroundPolicyStatus : uint8_t {
    Absent,
    Valid,
    Invalid
};

struct BackgroundPolicy {
    BackgroundPolicyStatus status { BackgroundPolicyStatus::Absent };
    SolverColorRGB         rgb { { 0.f, 0.f, 0.f } };
};

BackgroundPolicy rgba_facets_background_policy(const SurfaceColorData &data)
{
    const RgbaFacetsData *facets = data.rgba_facets();
    if (facets == nullptr)
        return {};

    // Match OrcaSlicer ImageMap's metadata wire contract without depending on
    // whitespace or member ordering. The stored value is #RRGGBBAA;
    // background alpha is intentionally treated as opaque.
    const nlohmann::json metadata =
        nlohmann::json::parse(facets->metadata_json, nullptr, false);
    if (metadata.is_discarded() || !metadata.is_object()) {
        return facets->metadata_json.find("\"background_color\"") == std::string::npos ?
            BackgroundPolicy{} :
            BackgroundPolicy{ BackgroundPolicyStatus::Invalid, {} };
    }
    const auto background = metadata.find("background_color");
    if (background == metadata.end())
        return {};
    if (!background->is_string())
        return { BackgroundPolicyStatus::Invalid, {} };
    const std::string encoded = background->get<std::string>();
    if (encoded.size() != 9 || encoded.front() != '#')
        return { BackgroundPolicyStatus::Invalid, {} };

    BackgroundPolicy policy;
    policy.status = BackgroundPolicyStatus::Valid;
    for (size_t channel = 0; channel < 4; ++channel) {
        const int high = texture_mapping_hex_digit(encoded[1 + channel * 2]);
        const int low = texture_mapping_hex_digit(encoded[1 + channel * 2 + 1]);
        if (high < 0 || low < 0)
            return { BackgroundPolicyStatus::Invalid, {} };
        if (channel < 3)
            policy.rgb[channel] = float((high << 4) | low) / 255.f;
    }
    return policy;
}

TextureMappingSampleError sampler_status_error(TextureMappingSurfaceSamplerStatus status) noexcept
{
    switch (status) {
    case TextureMappingSurfaceSamplerStatus::UnsupportedSurfaceSource:
        return TextureMappingSampleError::UnsupportedSource;
    case TextureMappingSurfaceSamplerStatus::ResourceLimitExceeded:
        return TextureMappingSampleError::ResourceLimitExceeded;
    case TextureMappingSurfaceSamplerStatus::Ready:
        return TextureMappingSampleError::None;
    case TextureMappingSurfaceSamplerStatus::InvalidArguments:
    case TextureMappingSurfaceSamplerStatus::LayerObjectMismatch:
        return TextureMappingSampleError::InvalidQuery;
    case TextureMappingSurfaceSamplerStatus::NoLayerIntersection:
        return TextureMappingSampleError::MissingRequiredSurface;
    case TextureMappingSurfaceSamplerStatus::NoModelObject:
    case TextureMappingSurfaceSamplerStatus::NoPrintObjectRegions:
    case TextureMappingSurfaceSamplerStatus::NoLayerRange:
    case TextureMappingSurfaceSamplerStatus::InvalidRegionOwnership:
    case TextureMappingSurfaceSamplerStatus::NoRegionSurfaceSource:
    case TextureMappingSurfaceSamplerStatus::NoActiveSurfaceColor:
    case TextureMappingSurfaceSamplerStatus::InvalidSurfaceSource:
        return TextureMappingSampleError::InvalidSource;
    }
    return TextureMappingSampleError::InvalidSource;
}

} // namespace

TextureMappingSurfaceSourceSelection select_texture_mapping_surface_sources(
    const PrintObjectRegions *print_object_regions,
    const PrintRegion        *target_region,
    double                    slice_z)
{
    TextureMappingSurfaceSourceSelection result;
    if (target_region == nullptr || !std::isfinite(slice_z))
        return result;
    if (print_object_regions == nullptr) {
        result.status = TextureMappingSurfaceSamplerStatus::NoPrintObjectRegions;
        return result;
    }

    const auto &layer_ranges = print_object_regions->layer_ranges;
    if (layer_ranges.empty()) {
        result.status = TextureMappingSurfaceSamplerStatus::NoLayerRange;
        return result;
    }

    // Keep this lookup in lockstep with PrintObjectSlice.cpp::layer_range_first:
    // a layer exactly on a shared boundary belongs to the following range.
    auto layer_range = lower_bound_by_predicate(
        layer_ranges.begin(), layer_ranges.end(),
        [slice_z](const PrintObjectRegions::LayerRangeRegions &range) {
            return range.layer_height_range.second < slice_z &&
                   std::abs(range.layer_height_range.second - slice_z) > EPSILON;
        });
    if (layer_range == layer_ranges.end() ||
        layer_range->layer_height_range.first > slice_z ||
        slice_z > layer_range->layer_height_range.second) {
        result.status = TextureMappingSurfaceSamplerStatus::NoLayerRange;
        return result;
    }
    if (slice_z == layer_range->layer_height_range.second) {
        auto next = layer_range;
        ++next;
        if (next != layer_ranges.end() && next->layer_height_range.first == slice_z)
            layer_range = next;
    }
    if (layer_range == layer_ranges.end() ||
        layer_range->layer_height_range.first > slice_z ||
        slice_z > layer_range->layer_height_range.second) {
        result.status = TextureMappingSurfaceSamplerStatus::NoLayerRange;
        return result;
    }

    const auto fail_ownership = [&result]() {
        result.model_part_volumes.clear();
        result.status = TextureMappingSurfaceSamplerStatus::InvalidRegionOwnership;
        return false;
    };
    const auto append_root = [&result, &layer_range, &fail_ownership](int volume_region_index) {
        const auto &volume_regions = layer_range->volume_regions;
        if (volume_region_index < 0 ||
            static_cast<size_t>(volume_region_index) >= volume_regions.size())
            return fail_ownership();

        std::vector<bool> visited(volume_regions.size(), false);
        size_t current = static_cast<size_t>(volume_region_index);
        for (;;) {
            if (current >= volume_regions.size() || visited[current])
                return fail_ownership();
            visited[current] = true;

            const PrintObjectRegions::VolumeRegion &volume_region = volume_regions[current];
            if (volume_region.model_volume == nullptr || volume_region.region == nullptr ||
                volume_region.bbox == nullptr)
                return fail_ownership();
            if (volume_region.parent == -1) {
                // The sampler validates that this structural root is a model
                // part owned by its ModelObject before touching color data.
                if (std::find(result.model_part_volumes.begin(),
                              result.model_part_volumes.end(),
                              volume_region.model_volume) == result.model_part_volumes.end())
                    result.model_part_volumes.push_back(volume_region.model_volume);
                return true;
            }
            if (volume_region.parent < -1)
                return fail_ownership();
            current = static_cast<size_t>(volume_region.parent);
        }
    };

    for (size_t index = 0; index < layer_range->volume_regions.size(); ++index) {
        const PrintObjectRegions::VolumeRegion &volume_region =
            layer_range->volume_regions[index];
        if (volume_region.region == target_region && !append_root(static_cast<int>(index)))
            return result;
    }

    for (const PrintObjectRegions::PaintedRegion &painted_region : layer_range->painted_regions) {
        if (painted_region.region == target_region && !append_root(painted_region.parent))
            return result;
    }

    using FuzzyParentType = PrintObjectRegions::FuzzySkinPaintedRegion::ParentType;
    for (const PrintObjectRegions::FuzzySkinPaintedRegion &fuzzy_region :
         layer_range->fuzzy_skin_painted_regions) {
        if (fuzzy_region.region != target_region)
            continue;
        if (fuzzy_region.parent_type == FuzzyParentType::VolumeRegion) {
            if (!append_root(fuzzy_region.parent))
                return result;
        } else if (fuzzy_region.parent_type == FuzzyParentType::PaintedRegion) {
            if (fuzzy_region.parent < 0 ||
                static_cast<size_t>(fuzzy_region.parent) >= layer_range->painted_regions.size()) {
                fail_ownership();
                return result;
            }
            const PrintObjectRegions::PaintedRegion &painted_parent =
                layer_range->painted_regions[static_cast<size_t>(fuzzy_region.parent)];
            if (painted_parent.region == nullptr || !append_root(painted_parent.parent))
                return result;
        } else {
            fail_ownership();
            return result;
        }
    }

    result.status = result.model_part_volumes.empty() ?
        TextureMappingSurfaceSamplerStatus::NoRegionSurfaceSource :
        TextureMappingSurfaceSamplerStatus::Ready;
    return result;
}

namespace detail {

TextureMappingSurfaceHitOrder classify_texture_mapping_surface_hit(
    double candidate_distance_sq,
    size_t candidate_source_index,
    double current_distance_sq,
    size_t current_source_index,
    double tie_epsilon) noexcept
{
    if (candidate_distance_sq < current_distance_sq - tie_epsilon)
        return TextureMappingSurfaceHitOrder::UseCandidate;
    if (std::abs(candidate_distance_sq - current_distance_sq) <= tie_epsilon &&
        candidate_source_index != current_source_index)
        return TextureMappingSurfaceHitOrder::Ambiguous;
    return TextureMappingSurfaceHitOrder::KeepCurrent;
}

} // namespace detail

struct TextureMappingSurfaceSamplerCache::Impl
{
    struct Geometry {
        struct Interval { double min_z; double max_z; size_t triangle_index; };
        struct Node {
            size_t begin;
            size_t end;
            size_t left { size_t(-1) };
            size_t right { size_t(-1) };
            double max_z { -std::numeric_limits<double>::infinity() };
        };
        bool valid { false };
        std::shared_ptr<const TriangleMesh> mesh;
        std::vector<Vec3d> world_vertices;
        std::vector<Interval> intervals;
        std::vector<Node> nodes;

        static void check_cancel(const Print &print) {
            if (print.canceled()) throw CanceledException();
        }
        size_t build_node(size_t begin, size_t end, const Print &print) {
            check_cancel(print);
            const size_t id = nodes.size();
            nodes.push_back({ begin, end });
            if (end - begin <= 64) {
                for (size_t i = begin; i < end; ++i)
                    nodes[id].max_z = std::max(nodes[id].max_z, intervals[i].max_z);
            } else {
                const size_t middle = begin + (end - begin) / 2;
                const size_t left = build_node(begin, middle, print);
                const size_t right = build_node(middle, end, print);
                nodes[id].left = left;
                nodes[id].right = right;
                nodes[id].max_z = std::max(nodes[left].max_z, nodes[right].max_z);
            }
            return id;
        }
        Geometry(std::shared_ptr<const TriangleMesh> source_mesh,
                 const Transform3d &transform, const Print &print) : mesh(std::move(source_mesh)) {
            check_cancel(print);
            const indexed_triangle_set &source = mesh->its;
            world_vertices.resize(source.vertices.size());
            std::vector<uint8_t> transformed(source.vertices.size(), 0);
            intervals.reserve(source.indices.size());
            // Validate every referenced corner before indexing. Invalid faces
            // outside the requested layer must not be hidden by the index.
            for (size_t i = 0; i < source.indices.size(); ++i) {
                if ((i & size_t(0x3ff)) == 0) check_cancel(print);
                if (!valid_triangle_indices(source, i)) return;
                const auto &triangle = source.indices[i];
                for (size_t corner = 0; corner < 3; ++corner) {
                    const size_t vertex = size_t(triangle[int(corner)]);
                    if (!transformed[vertex]) {
                        const Vec3d local = source.vertices[vertex].cast<double>();
                        if (!local.allFinite()) return;
                        world_vertices[vertex] = transform * local;
                        if (!world_vertices[vertex].allFinite()) return;
                        transformed[vertex] = 1;
                    }
                }
                const double a = world_vertices[size_t(triangle[0])].z();
                const double b = world_vertices[size_t(triangle[1])].z();
                const double c = world_vertices[size_t(triangle[2])].z();
                intervals.push_back({ std::min({a, b, c}), std::max({a, b, c}), i });
            }
            size_t comparisons = 0;
            std::sort(intervals.begin(), intervals.end(), [&](const Interval &a, const Interval &b) {
                if ((++comparisons & size_t(0x3fff)) == 0) check_cancel(print);
                return a.min_z < b.min_z || (a.min_z == b.min_z && a.triangle_index < b.triangle_index);
            });
            if (!intervals.empty()) build_node(0, intervals.size(), print);
            valid = true;
        }
        void query_node(size_t id, double z, double epsilon, const Print &print,
                        std::vector<size_t> &triangles) const {
            check_cancel(print);
            const Node &node = nodes[id];
            // Keep precisely the original min_z - epsilon / max_z + epsilon
            // comparisons, including their double rounding at the boundary.
            if (z < intervals[node.begin].min_z - epsilon || z > node.max_z + epsilon) return;
            if (node.left == size_t(-1)) {
                for (size_t i = node.begin; i < node.end; ++i) {
                    const Interval &entry = intervals[i];
                    if (z < entry.min_z - epsilon) break;
                    if (z <= entry.max_z + epsilon) triangles.push_back(entry.triangle_index);
                }
            } else {
                query_node(node.left, z, epsilon, print, triangles);
                query_node(node.right, z, epsilon, print, triangles);
            }
        }
        std::vector<size_t> candidates(double z, double epsilon, const Print &print) const {
            std::vector<size_t> triangles;
            if (!nodes.empty()) query_node(0, z, epsilon, print, triangles);
            // Source ownership and tie-breaking use the original mesh order.
            std::sort(triangles.begin(), triangles.end());
            return triangles;
        }
    };
    struct Entry {
        const PrintObject *object;
        const ModelVolume *volume;
        ObjectID object_id;
        ObjectID volume_id;
        Transform3d transform;
        std::shared_ptr<const Geometry> geometry;
    };
    const Print *owner { nullptr };
    ObjectID owner_id;
    TextureMappingTargetColorResolverCache target_colors;
    SurfaceColorSourceResolverCache surface_colors;
    std::vector<Entry> entries;
    struct RegionEntry {
        const ModelObject *object;
        const ModelVolume *volume;
        std::string signature;
        std::shared_ptr<const TextureMappingRegionBaseSnapshot> snapshot;
    };
    std::vector<RegionEntry> region_bases;

    void clear() noexcept {
        entries.clear(); region_bases.clear(); target_colors.clear(); surface_colors.clear(); owner = nullptr; owner_id = ObjectID();
    }
    void bind(const Print &print) {
        if (owner != &print || owner_id != print.id()) {
            clear(); owner = &print; owner_id = print.id();
        }
    }
    std::shared_ptr<const TextureMappingRegionBaseSnapshot> resolve_region_base(
        const PrintObject &object, const ModelVolume &volume, unsigned int default_runtime) {
        const Print &print = *object.print();
        const ModelObject &model = *object.model_object();
        const std::string signature = TextureMappingRegionBaseSnapshot::signature_for(
            model, volume, print.mixed_filament_manager(), print.config().filament_colour.values, default_runtime);
        for (RegionEntry &entry : region_bases)
            if (entry.object == &model && entry.volume == &volume) {
                if (entry.signature != signature) {
                    entry.snapshot = std::make_shared<const TextureMappingRegionBaseSnapshot>(
                        model, volume, print.mixed_filament_manager(), print.config().filament_colour.values, default_runtime);
                    entry.signature = signature;
                }
                return entry.snapshot;
            }
        auto snapshot = std::make_shared<const TextureMappingRegionBaseSnapshot>(
            model, volume, print.mixed_filament_manager(), print.config().filament_colour.values, default_runtime);
        region_bases.push_back({ &model, &volume, signature, snapshot });
        return snapshot;
    }
    std::shared_ptr<const Geometry> resolve_geometry(const PrintObject &object, const ModelVolume &volume,
                                                   const std::shared_ptr<const TriangleMesh> &mesh,
                                                   const Transform3d &transform) {
        for (const Entry &entry : entries)
            if (entry.object == &object && entry.volume == &volume && entry.object_id == object.id() &&
                entry.volume_id == volume.id() && entry.geometry->mesh == mesh &&
                (entry.transform.matrix().array() == transform.matrix().array()).all())
                return entry.geometry;
        auto geometry = std::make_shared<const Geometry>(mesh, transform, *object.print());
        if (geometry->valid)
            entries.push_back({ &object, &volume, object.id(), volume.id(), transform, geometry });
        return geometry;
    }
};

TextureMappingSurfaceSamplerCache::TextureMappingSurfaceSamplerCache() : m_impl(std::make_unique<Impl>()) {}
TextureMappingSurfaceSamplerCache::~TextureMappingSurfaceSamplerCache() = default;
void TextureMappingSurfaceSamplerCache::clear() noexcept { m_impl->clear(); }
size_t TextureMappingSurfaceSamplerCache::size() const noexcept { return m_impl->entries.size(); }

struct TextureMappingSurfaceSampler::Impl
{
    struct Source {
        const indexed_triangle_set *mesh { nullptr };
        std::shared_ptr<const SurfaceColorSourceResolver> resolver;
        std::optional<SolverColorRGB> background_rgb;
        const RawAtlasInput *raw_atlas { nullptr };
        std::shared_ptr<const TextureMappingTargetColorResolver> target_color;
        std::shared_ptr<const TextureMappingRegionBaseSnapshot> region_base;
    };

    struct Segment {
        Vec2d  a_mm { Vec2d::Zero() };
        Vec2d  b_mm { Vec2d::Zero() };
        Vec3d  local_a_mm { Vec3d::Zero() };
        Vec3d  local_b_mm { Vec3d::Zero() };
        Vec3d  barycentric_a { Vec3d::Zero() };
        Vec3d  barycentric_b { Vec3d::Zero() };
        size_t source_index { 0 };
        size_t triangle_index { 0 };
        size_t ordinal { 0 };
    };

    TextureMappingSurfaceSamplerStatus status { TextureMappingSurfaceSamplerStatus::InvalidArguments };
    double print_z_mm { 0.0 };
    size_t layer_index { 0 };
    double query_tolerance_mm { 0.0 };
    double grid_cell_size_mm { 0.0 };
    TextureMappingSurfaceSamplerOptions options;
    std::vector<Source> sources;
    std::vector<Segment> segments;
    std::unordered_map<GridCell, std::vector<size_t>, GridCellHash> grid;
    Vec2d bounds_min_mm { Vec2d::Constant(std::numeric_limits<double>::infinity()) };
    Vec2d bounds_max_mm { Vec2d::Constant(-std::numeric_limits<double>::infinity()) };


    void fail(TextureMappingSurfaceSamplerStatus failure)
    {
        status = failure;
        sources.clear();
        segments.clear();
        grid.clear();
        bounds_min_mm = Vec2d::Constant(std::numeric_limits<double>::infinity());
        bounds_max_mm = Vec2d::Constant(-std::numeric_limits<double>::infinity());
    }

    bool add_grid_entry(const GridCell &cell, size_t segment_index, size_t &entry_count)
    {
        if (entry_count >= options.max_grid_entries)
            return false;
        grid[cell].push_back(segment_index);
        ++entry_count;
        return true;
    }

    bool build_grid()
    {
        size_t entry_count = 0;
        for (size_t segment_index = 0; segment_index < segments.size(); ++segment_index) {
            const Segment &segment = segments[segment_index];
            const Vec2d expanded_min = segment.a_mm.cwiseMin(segment.b_mm) -
                                       Vec2d::Constant(query_tolerance_mm);
            const Vec2d expanded_max = segment.a_mm.cwiseMax(segment.b_mm) +
                                       Vec2d::Constant(query_tolerance_mm);
            int64_t min_x = 0;
            int64_t max_x = 0;
            int64_t min_y = 0;
            int64_t max_y = 0;
            if (!grid_coordinate(expanded_min.x(), grid_cell_size_mm, min_x) ||
                !grid_coordinate(expanded_max.x(), grid_cell_size_mm, max_x) ||
                !grid_coordinate(expanded_min.y(), grid_cell_size_mm, min_y) ||
                !grid_coordinate(expanded_max.y(), grid_cell_size_mm, max_y) ||
                max_x < min_x || max_y < min_y)
                return false;

            const long double cells_x = static_cast<long double>(max_x) - static_cast<long double>(min_x) + 1.0L;
            const long double cells_y = static_cast<long double>(max_y) - static_cast<long double>(min_y) + 1.0L;
            const long double cell_count = cells_x * cells_y;
            if (!std::isfinite(cell_count) || cell_count < 1.0L ||
                cell_count > static_cast<long double>(options.max_grid_entries - entry_count))
                return false;

            for (int64_t y = min_y;; ++y) {
                for (int64_t x = min_x;; ++x) {
                    if (!add_grid_entry({ x, y }, segment_index, entry_count))
                        return false;
                    if (x == max_x)
                        break;
                }
                if (y == max_y)
                    break;
            }
        }
        return true;
    }

    void build(const PrintObject &print_object,
               const std::vector<const ModelVolume *> &model_part_volumes,
               double             requested_print_z_mm,
               size_t             requested_layer_index,
               const TextureMappingSurfaceSamplerOptions &requested_options,
               SurfaceColorSourceResolverCache *resolver_cache,
               bool build_spatial_grid = true,
               TextureMappingSurfaceSamplerCache *export_cache = nullptr)
    {
        options = requested_options;
        print_z_mm = requested_print_z_mm;
        layer_index = requested_layer_index;
        if (!std::isfinite(print_z_mm) || !finite_positive(options.sampling_resolution_mm) ||
            !finite_positive(options.line_width_mm) || !finite_positive(options.plane_epsilon_mm) ||
            options.max_segments == 0 || (build_spatial_grid && options.max_grid_entries == 0)) {
            fail(TextureMappingSurfaceSamplerStatus::InvalidArguments);
            return;
        }

        query_tolerance_mm = std::max({ kMinimumQueryToleranceMm,
                                        options.sampling_resolution_mm * 0.5,
                                        options.line_width_mm * 0.5 });
        grid_cell_size_mm = std::max(query_tolerance_mm, options.sampling_resolution_mm);
        if (!finite_positive(query_tolerance_mm) || !finite_positive(grid_cell_size_mm)) {
            fail(TextureMappingSurfaceSamplerStatus::InvalidArguments);
            return;
        }

        const ModelObject *model_object = print_object.model_object();
        if (model_object == nullptr) {
            fail(TextureMappingSurfaceSamplerStatus::NoModelObject);
            return;
        }

        const Transform3d object_transform = print_object.trafo_centered();
        if (!object_transform.matrix().allFinite()) {
            fail(TextureMappingSurfaceSamplerStatus::InvalidArguments);
            return;
        }

        if (export_cache != nullptr)
            export_cache->m_impl->bind(*print_object.print());

        const bool object_mapping = active_texture_mapping_object_zone(
            *model_object, print_object.print()->texture_mapping_manager()) != nullptr;
        bool found_active_source = false;
        for (const ModelVolume *volume : model_part_volumes) {
            if (volume == nullptr || !volume->is_model_part() ||
                std::find(model_object->volumes.begin(), model_object->volumes.end(), volume) ==
                    model_object->volumes.end()) {
                fail(TextureMappingSurfaceSamplerStatus::InvalidRegionOwnership);
                return;
            }
            if (!object_mapping && !volume->surface_color_data.has_active_source()) {
                fail(TextureMappingSurfaceSamplerStatus::NoActiveSurfaceColor);
                return;
            }
            found_active_source = true;

            const std::shared_ptr<const TriangleMesh> mesh_ptr = volume->mesh_ptr();
            if (!mesh_ptr) {
                fail(TextureMappingSurfaceSamplerStatus::InvalidSurfaceSource);
                return;
            }
            const indexed_triangle_set &mesh = mesh_ptr->its;
            const RawAtlasInput *raw_atlas = volume->surface_color_data.raw_atlas();
            std::shared_ptr<const SurfaceColorSourceResolver> resolver;
            std::shared_ptr<const TextureMappingTargetColorResolver> target_color;
            std::shared_ptr<const TextureMappingRegionBaseSnapshot> region_base;
            if (object_mapping) {
                const unsigned int default_runtime = unsigned(std::max(
                    0, print_object.print()->default_region_config().wall_filament.value));
                target_color = export_cache != nullptr ? export_cache->m_impl->target_colors.resolve(
                    *model_object, *volume, print_object.print()->mixed_filament_manager(),
                    print_object.print()->config().filament_colour.values, default_runtime) :
                    std::make_shared<const TextureMappingTargetColorResolver>(
                        *model_object, *volume, print_object.print()->mixed_filament_manager(),
                        print_object.print()->config().filament_colour.values, default_runtime);
                region_base = export_cache != nullptr ?
                    export_cache->m_impl->resolve_region_base(print_object, *volume, default_runtime) :
                    std::make_shared<const TextureMappingRegionBaseSnapshot>(
                        *model_object, *volume, print_object.print()->mixed_filament_manager(),
                        print_object.print()->config().filament_colour.values, default_runtime);
                if (!target_color->valid() || !region_base->valid()) {
                    fail(TextureMappingSurfaceSamplerStatus::InvalidSurfaceSource);
                    return;
                }
            } else if (raw_atlas != nullptr) {
                if (!raw_atlas->valid() || raw_atlas->triangle_uvs.size() != mesh.indices.size()) {
                    fail(TextureMappingSurfaceSamplerStatus::InvalidSurfaceSource);
                    return;
                }
            } else {
                resolver = resolver_cache != nullptr ?
                    resolver_cache->resolve(volume->surface_color_data, mesh) :
                    export_cache != nullptr ?
                        export_cache->m_impl->surface_colors.resolve(volume->surface_color_data, mesh) :
                        std::make_shared<const SurfaceColorSourceResolver>(volume->surface_color_data, mesh);
                if (!resolver->valid()) {
                    fail(TextureMappingSurfaceSamplerStatus::InvalidSurfaceSource);
                    return;
                }
            }

            const Transform3d volume_transform = object_transform * volume->get_matrix();
            if (!volume_transform.matrix().allFinite()) {
                fail(TextureMappingSurfaceSamplerStatus::InvalidSurfaceSource);
                return;
            }

            const size_t source_index = sources.size();
            const BackgroundPolicy background = rgba_facets_background_policy(volume->surface_color_data);
            if (background.status == BackgroundPolicyStatus::Invalid) {
                fail(TextureMappingSurfaceSamplerStatus::InvalidSurfaceSource);
                return;
            }
            sources.push_back({ &mesh, std::move(resolver),
                                background.status == BackgroundPolicyStatus::Valid ?
                                    std::optional<SolverColorRGB>(background.rgb) : std::nullopt,
                                raw_atlas, std::move(target_color), std::move(region_base) });
            std::shared_ptr<const TextureMappingSurfaceSamplerCache::Impl::Geometry> cached_geometry;
            std::vector<size_t> candidate_triangles;
            if (export_cache != nullptr) {
                cached_geometry = export_cache->m_impl->resolve_geometry(print_object, *volume, mesh_ptr, volume_transform);
                if (!cached_geometry->valid) {
                    fail(TextureMappingSurfaceSamplerStatus::InvalidSurfaceSource);
                    return;
                }
                candidate_triangles = cached_geometry->candidates(print_z_mm, options.plane_epsilon_mm, *print_object.print());
            }
            const size_t triangle_count = cached_geometry ? candidate_triangles.size() : mesh.indices.size();
            for (size_t candidate_index = 0; candidate_index < triangle_count; ++candidate_index) {
                const size_t triangle_index = cached_geometry ? candidate_triangles[candidate_index] : candidate_index;
                if (!cached_geometry && !valid_triangle_indices(mesh, triangle_index)) {
                    fail(TextureMappingSurfaceSamplerStatus::InvalidSurfaceSource);
                    return;
                }

                const auto &indices = mesh.indices[triangle_index];
                const std::array<Vec3d, 3> local { {
                    mesh.vertices[static_cast<size_t>(indices[0])].cast<double>(),
                    mesh.vertices[static_cast<size_t>(indices[1])].cast<double>(),
                    mesh.vertices[static_cast<size_t>(indices[2])].cast<double>()
                } };
                const std::array<Vec3d, 3> world { {
                    cached_geometry ? cached_geometry->world_vertices[size_t(indices[0])] : Vec3d(volume_transform * local[0]),
                    cached_geometry ? cached_geometry->world_vertices[size_t(indices[1])] : Vec3d(volume_transform * local[1]),
                    cached_geometry ? cached_geometry->world_vertices[size_t(indices[2])] : Vec3d(volume_transform * local[2])
                } };
                if (!local[0].allFinite() || !local[1].allFinite() || !local[2].allFinite() ||
                    !world[0].allFinite() || !world[1].allFinite() || !world[2].allFinite()) {
                    fail(TextureMappingSurfaceSamplerStatus::InvalidSurfaceSource);
                    return;
                }

                PlaneIntersectionPoint a;
                PlaneIntersectionPoint b;
                if (!triangle_plane_segment(world, local, print_z_mm, options.plane_epsilon_mm, a, b))
                    continue;
                if (segments.size() >= options.max_segments) {
                    fail(TextureMappingSurfaceSamplerStatus::ResourceLimitExceeded);
                    return;
                }

                Segment segment;
                segment.a_mm = a.world_xy_mm;
                segment.b_mm = b.world_xy_mm;
                segment.local_a_mm = a.mesh_local_mm;
                segment.local_b_mm = b.mesh_local_mm;
                segment.barycentric_a = a.barycentric;
                segment.barycentric_b = b.barycentric;
                segment.source_index = source_index;
                segment.triangle_index = triangle_index;
                segment.ordinal = segments.size();
                bounds_min_mm = bounds_min_mm.cwiseMin(segment.a_mm).cwiseMin(segment.b_mm);
                bounds_max_mm = bounds_max_mm.cwiseMax(segment.a_mm).cwiseMax(segment.b_mm);
                segments.push_back(std::move(segment));
            }
        }

        if (!found_active_source) {
            fail(TextureMappingSurfaceSamplerStatus::NoActiveSurfaceColor);
            return;
        }
        if (segments.empty()) {
            fail(TextureMappingSurfaceSamplerStatus::NoLayerIntersection);
            return;
        }
        if (!bounds_min_mm.allFinite() || !bounds_max_mm.allFinite() || (build_spatial_grid && !build_grid())) {
            fail(TextureMappingSurfaceSamplerStatus::ResourceLimitExceeded);
            return;
        }
        status = TextureMappingSurfaceSamplerStatus::Ready;
    }

    TextureMappingRgbSampleResult sample(const Point &local_point_scaled) const
    {
        if (status != TextureMappingSurfaceSamplerStatus::Ready)
            return TextureMappingRgbSampleResult::failure(sampler_status_error(status));
        const Vec2d query_mm(unscale<double>(local_point_scaled.x()),
                             unscale<double>(local_point_scaled.y()));
        if (!query_mm.allFinite())
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
        if (query_mm.x() < bounds_min_mm.x() - query_tolerance_mm ||
            query_mm.y() < bounds_min_mm.y() - query_tolerance_mm ||
            query_mm.x() > bounds_max_mm.x() + query_tolerance_mm ||
            query_mm.y() > bounds_max_mm.y() + query_tolerance_mm) {
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::MissingRequiredSurface);
        }

        int64_t cell_x = 0;
        int64_t cell_y = 0;
        if (!grid_coordinate(query_mm.x(), grid_cell_size_mm, cell_x) ||
            !grid_coordinate(query_mm.y(), grid_cell_size_mm, cell_y))
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
        const auto cell_it = grid.find({ cell_x, cell_y });
        if (cell_it == grid.end()) {
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::MissingRequiredSurface);
        }

        const double maximum_distance_sq = query_tolerance_mm * query_tolerance_mm;
        const double tie_epsilon = std::max(1e-18, maximum_distance_sq * kDistanceTieFactor);
        const Segment *best_segment = nullptr;
        double best_distance_sq = std::numeric_limits<double>::infinity();
        double best_t = 0.0;
        bool ambiguous_best_source = false;
        for (size_t segment_index : cell_it->second) {
            if (segment_index >= segments.size())
                return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
            const Segment &segment = segments[segment_index];
            const Vec2d delta = segment.b_mm - segment.a_mm;
            const double length_sq = delta.squaredNorm();
            if (!std::isfinite(length_sq) || length_sq <= 0.0)
                return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
            const double t = std::clamp((query_mm - segment.a_mm).dot(delta) / length_sq, 0.0, 1.0);
            const double distance_sq = (query_mm - (segment.a_mm + delta * t)).squaredNorm();
            if (!std::isfinite(distance_sq))
                return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
            if (distance_sq > maximum_distance_sq + tie_epsilon)
                continue;

            bool choose = best_segment == nullptr;
            if (!choose) {
                const detail::TextureMappingSurfaceHitOrder order =
                    detail::classify_texture_mapping_surface_hit(
                        distance_sq, segment.source_index,
                        best_distance_sq, best_segment->source_index,
                        tie_epsilon);
                if (order == detail::TextureMappingSurfaceHitOrder::UseCandidate) {
                    choose = true;
                    ambiguous_best_source = false;
                } else if (order == detail::TextureMappingSurfaceHitOrder::Ambiguous) {
                    ambiguous_best_source = true;
                } else if (std::abs(distance_sq - best_distance_sq) <= tie_epsilon &&
                           segment.source_index == best_segment->source_index) {
                    choose = segment.triangle_index < best_segment->triangle_index ||
                             (segment.triangle_index == best_segment->triangle_index &&
                              segment.ordinal < best_segment->ordinal);
                }
            }
            if (choose) {
                best_segment = &segment;
                best_distance_sq = distance_sq;
                best_t = t;
            }
        }

        if (best_segment == nullptr) {
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::MissingRequiredSurface);
        }
        if (ambiguous_best_source)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::AmbiguousSurface);
        if (best_segment->source_index >= sources.size())
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
        const Source &source = sources[best_segment->source_index];
        if (source.mesh == nullptr || (source.raw_atlas == nullptr && !source.resolver && !source.target_color))
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
        const Vec3d mesh_local_point = best_segment->local_a_mm +
                                       (best_segment->local_b_mm - best_segment->local_a_mm) * best_t;
        if (!mesh_local_point.allFinite())
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);

        if (source.target_color) {
            // Compatible regions share one perimeter collection. Its owner is
            // not the regional color at every point along that merged path.
            const Vec3d weights = best_segment->barycentric_a +
                (best_segment->barycentric_b - best_segment->barycentric_a) * best_t;
            return source.region_base ?
                source.target_color->sample_barycentric(best_segment->triangle_index, weights, *source.region_base, print_z_mm) :
                source.target_color->sample_barycentric(best_segment->triangle_index, weights);
        }

        if (source.raw_atlas != nullptr)
            return sample_projected_raw_atlas(*source.raw_atlas, *source.mesh,
                                              best_segment->triangle_index, mesh_local_point.cast<float>());

        const SurfaceColorSample color = source.resolver->sample_rgb(
            best_segment->triangle_index, mesh_local_point.cast<float>());
        if (!color.has_color()) {
            switch (color.status) {
            case SurfaceColorSampleStatus::NoColorAtPoint:
                return source.background_rgb ? TextureMappingRgbSampleResult::hit(*source.background_rgb) :
                                               TextureMappingRgbSampleResult::miss();
            case SurfaceColorSampleStatus::TriangleOutOfRange:
                return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::TriangleOutOfRange);
            case SurfaceColorSampleStatus::InvalidSamplePoint:
                return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
            case SurfaceColorSampleStatus::UnsupportedSource:
                return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::UnsupportedSource);
            case SurfaceColorSampleStatus::NoActiveSource:
            case SurfaceColorSampleStatus::InvalidSource:
                return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
            case SurfaceColorSampleStatus::Ok:
                break;
            }
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
        }
        if (!color.rgb.allFinite() || !std::isfinite(color.alpha) ||
            color.rgb.minCoeff() < 0.f || color.rgb.maxCoeff() > 1.f)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::NonFiniteColor);
        if (color.alpha < 0.f || color.alpha > 1.f)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::NonFiniteColor);

        const float alpha = color.alpha;
        if (alpha <= 0.f)
            return source.background_rgb ? TextureMappingRgbSampleResult::hit(*source.background_rgb) :
                                           TextureMappingRgbSampleResult::miss();
        if (alpha < 1.f && !source.background_rgb)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::MissingBackground);
        if (alpha >= 1.f) {
            const SolverColorRGB opaque { {
                color.rgb.x(), color.rgb.y(), color.rgb.z()
            } };
            return TextureMappingRgbSampleResult::hit(opaque);
        }

        const SolverColorRGB &background = *source.background_rgb;
        SolverColorRGB result { {
            color.rgb.x() * alpha + background[0] * (1.f - alpha),
            color.rgb.y() * alpha + background[1] * (1.f - alpha),
            color.rgb.z() * alpha + background[2] * (1.f - alpha)
        } };
        if (!std::isfinite(result[0]) || !std::isfinite(result[1]) || !std::isfinite(result[2]))
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::NonFiniteColor);
        return TextureMappingRgbSampleResult::hit(result);
    }
};

TextureMappingSurfaceSampler::TextureMappingSurfaceSampler(
    const PrintObject &object, const LayerRegion &region,
    const TextureMappingSurfaceSamplerOptions &options, SurfaceColorSourceResolverCache *resolver_cache)
    : TextureMappingSurfaceSampler(object, region, options, resolver_cache, nullptr) {}

TextureMappingSurfaceSampler::TextureMappingSurfaceSampler(
    const PrintObject                         &print_object,
    const LayerRegion                         &layer_region,
    const TextureMappingSurfaceSamplerOptions &options,
    SurfaceColorSourceResolverCache           *resolver_cache,
    TextureMappingSurfaceSamplerCache         *export_cache)
{
    auto impl = std::make_shared<Impl>();
    const Layer *layer = layer_region.layer();
    if (layer == nullptr || layer->object() != &print_object) {
        impl->fail(TextureMappingSurfaceSamplerStatus::LayerObjectMismatch);
    } else {
        // Perimeters are generated from meshes sliced at Layer::slice_z. Using
        // print_z would sample the wrong plane whenever raft/Z scheduling adds
        // an output-height offset.
        const TextureMappingSurfaceSourceSelection selection =
            select_texture_mapping_surface_sources(print_object.shared_regions(),
                                                    &layer_region.region(),
                                                    layer->slice_z);
        if (!selection.ready())
            impl->fail(selection.status);
        else
            impl->build(print_object, selection.model_part_volumes,
                        layer->slice_z, layer->id(), options, resolver_cache, true, export_cache);
    }
    m_impl = std::move(impl);
}

TextureMappingSurfaceSamplerStatus TextureMappingSurfaceSampler::status() const noexcept
{
    return m_impl ? m_impl->status : TextureMappingSurfaceSamplerStatus::InvalidArguments;
}

double TextureMappingSurfaceSampler::print_z_mm() const noexcept
{
    return m_impl ? m_impl->print_z_mm : 0.0;
}

double TextureMappingSurfaceSampler::query_tolerance_mm() const noexcept
{
    return m_impl ? m_impl->query_tolerance_mm : 0.0;
}

size_t TextureMappingSurfaceSampler::source_count() const noexcept
{
    return m_impl ? m_impl->sources.size() : 0;
}

size_t TextureMappingSurfaceSampler::segment_count() const noexcept
{
    return m_impl ? m_impl->segments.size() : 0;
}

TextureMappingRgbSampleResult TextureMappingSurfaceSampler::sample(const Point &local_point_scaled) const
{
    return m_impl ? m_impl->sample(local_point_scaled) :
                    TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady);
}

TextureMappingRgbSampleResult TextureMappingSurfaceSampler::sample(
    const TextureMappingSurfaceSample &surface_sample) const
{
    return sample(surface_sample.local_point_scaled);
}

TextureMappingRgbSampler TextureMappingSurfaceSampler::rgb_sampler() const
{
    const std::shared_ptr<const Impl> impl = m_impl;
    return [impl](const TextureMappingSurfaceSample &surface_sample) -> TextureMappingRgbSampleResult {
        return impl ? impl->sample(surface_sample.local_point_scaled) :
                      TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady);
    };
}

struct TextureMappingLineWidthWeightField::Impl
{
    using Geometry = TextureMappingSurfaceSampler::Impl;

    // A balanced immutable bounding-volume index supports exact nearest-source
    // queries and local sample neighborhoods without unbounded empty grid rings.
    struct SpatialIndex {
        struct Entry {
            Vec2d min;
            Vec2d max;
            size_t index { 0 };
        };
        struct Node {
            Vec2d min { Vec2d::Zero() };
            Vec2d max { Vec2d::Zero() };
            size_t begin { 0 };
            size_t end { 0 };
            size_t left { size_t(-1) };
            size_t right { size_t(-1) };
        };
        std::vector<Entry> entries;
        std::vector<Node> nodes;

        static double bounds_distance_sq(const Vec2d &query, const Vec2d &min, const Vec2d &max)
        {
            const Vec2d delta = (min - query).cwiseMax(Vec2d::Zero()).cwiseMax(query - max);
            return delta.squaredNorm();
        }

        size_t build_node(size_t begin, size_t end)
        {
            Node node;
            node.min = entries[begin].min;
            node.max = entries[begin].max;
            node.begin = begin;
            node.end = end;
            for (size_t i = begin + 1; i < end; ++i) {
                node.min = node.min.cwiseMin(entries[i].min);
                node.max = node.max.cwiseMax(entries[i].max);
            }
            const size_t node_index = nodes.size();
            nodes.push_back(node);
            if (end - begin > 8) {
                const int axis = node.max.x() - node.min.x() >= node.max.y() - node.min.y() ? 0 : 1;
                const size_t middle = begin + (end - begin) / 2;
                std::nth_element(entries.begin() + begin, entries.begin() + middle, entries.begin() + end,
                    [axis](const Entry &a, const Entry &b) {
                        const double ca = a.min[axis] * 0.5 + a.max[axis] * 0.5;
                        const double cb = b.min[axis] * 0.5 + b.max[axis] * 0.5;
                        return ca < cb || (ca == cb && a.index < b.index);
                    });
                const size_t left = build_node(begin, middle);
                const size_t right = build_node(middle, end);
                nodes[node_index].left = left;
                nodes[node_index].right = right;
            }
            return node_index;
        }

        void build()
        {
            nodes.clear();
            if (!entries.empty())
                build_node(0, entries.size());
        }

        template<class Consider>
        void nearest_node(size_t node_index, const Vec2d &query, double &best_distance_sq,
                          double tie_epsilon, const Consider &consider) const
        {
            const Node &node = nodes[node_index];
            if (bounds_distance_sq(query, node.min, node.max) > best_distance_sq + tie_epsilon)
                return;
            if (node.left == size_t(-1)) {
                for (size_t i = node.begin; i < node.end; ++i)
                    consider(entries[i].index, best_distance_sq);
                return;
            }
            const Node &left = nodes[node.left];
            const Node &right = nodes[node.right];
            const double dl = bounds_distance_sq(query, left.min, left.max);
            const double dr = bounds_distance_sq(query, right.min, right.max);
            const size_t first = dl <= dr ? node.left : node.right;
            const size_t second = dl <= dr ? node.right : node.left;
            nearest_node(first, query, best_distance_sq, tie_epsilon, consider);
            nearest_node(second, query, best_distance_sq, tie_epsilon, consider);
        }

        template<class Consider>
        void nearest(const Vec2d &query, double &best_distance_sq, double tie_epsilon,
                     const Consider &consider) const
        {
            if (!nodes.empty())
                nearest_node(0, query, best_distance_sq, tie_epsilon, consider);
        }

        template<class Visit>
        void radius_node(size_t node_index, const Vec2d &query, double radius_sq, const Visit &visit) const
        {
            const Node &node = nodes[node_index];
            if (bounds_distance_sq(query, node.min, node.max) > radius_sq)
                return;
            if (node.left == size_t(-1)) {
                for (size_t i = node.begin; i < node.end; ++i)
                    if (bounds_distance_sq(query, entries[i].min, entries[i].max) <= radius_sq)
                        visit(entries[i].index);
            } else {
                radius_node(node.left, query, radius_sq, visit);
                radius_node(node.right, query, radius_sq, visit);
            }
        }

        template<class Visit>
        void radius(const Vec2d &query, double radius_sq, const Visit &visit) const
        {
            if (!nodes.empty())
                radius_node(0, query, radius_sq, visit);
        }
    };

    struct WeightedSample {
        Vec2d xy_mm { Vec2d::Zero() };
        double weight { 0.0 };
        TextureMappingRgbSampleResult color;
    };

    TextureMappingSurfaceSamplerStatus status { TextureMappingSurfaceSamplerStatus::InvalidArguments };
    std::shared_ptr<const Geometry> geometry;
    SpatialIndex segment_index;
    std::vector<SpatialIndex> sample_indices;
    std::vector<WeightedSample> samples;
    double smoothing_radius_mm { 0.0 };
    double tie_epsilon { 0.0 };
    bool dithering_enabled { false };

    void fail(TextureMappingSurfaceSamplerStatus reason)
    {
        status = reason;
        segment_index = {};
        sample_indices.clear();
        samples.clear();
    }

    static TextureMappingRgbSampleResult source_color(const Geometry::Source &source,
                                                       size_t triangle_index,
                                                       const Vec3d &weights, double slice_z)
    {
        if (source.target_color)
            return source.region_base ?
                source.target_color->sample_barycentric(triangle_index, weights, *source.region_base, slice_z) :
                source.target_color->sample_barycentric(triangle_index, weights);
        if (source.mesh == nullptr)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
        if (source.raw_atlas != nullptr)
            return sample_projected_raw_atlas_barycentric(*source.raw_atlas, *source.mesh, triangle_index, weights);
        if (!source.resolver)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);

        const SurfaceColorSample color = source.resolver->sample_rgb_barycentric(triangle_index, weights);
        if (!color.has_color()) {
            switch (color.status) {
            case SurfaceColorSampleStatus::NoColorAtPoint:
                return source.background_rgb ? TextureMappingRgbSampleResult::hit(*source.background_rgb) :
                                               TextureMappingRgbSampleResult::miss();
            case SurfaceColorSampleStatus::TriangleOutOfRange:
                return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::TriangleOutOfRange);
            case SurfaceColorSampleStatus::InvalidSamplePoint:
                return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
            case SurfaceColorSampleStatus::UnsupportedSource:
                return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::UnsupportedSource);
            case SurfaceColorSampleStatus::NoActiveSource:
            case SurfaceColorSampleStatus::InvalidSource:
            case SurfaceColorSampleStatus::Ok:
                return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
            }
        }
        if (!color.rgb.allFinite() || !std::isfinite(color.alpha) ||
            color.rgb.minCoeff() < 0.f || color.rgb.maxCoeff() > 1.f || color.alpha < 0.f || color.alpha > 1.f)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::NonFiniteColor);
        if (color.alpha <= 0.f)
            return source.background_rgb ? TextureMappingRgbSampleResult::hit(*source.background_rgb) :
                                           TextureMappingRgbSampleResult::miss();
        if (color.alpha < 1.f && !source.background_rgb)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::MissingBackground);
        SolverColorRGB rgb { { color.rgb.x(), color.rgb.y(), color.rgb.z() } };
        if (color.alpha < 1.f) {
            for (size_t channel = 0; channel < rgb.size(); ++channel)
                rgb[channel] = rgb[channel] * color.alpha + (*source.background_rgb)[channel] * (1.f - color.alpha);
        }
        return TextureMappingRgbSampleResult::hit(rgb);
    }

    void build(std::shared_ptr<const Geometry> source_geometry, const TextureMappingOffsetContext &context,
               const TextureMappingSurfaceSamplerOptions &options, const Print *print)
    {
        geometry = std::move(source_geometry);
        if (!geometry || geometry->status != TextureMappingSurfaceSamplerStatus::Ready) {
            fail(geometry ? geometry->status : TextureMappingSurfaceSamplerStatus::InvalidArguments);
            return;
        }
        if (context.mode != TextureMappingSidewallExecutionMode::LineWidth || options.max_weight_field_samples == 0) {
            fail(TextureMappingSurfaceSamplerStatus::InvalidArguments);
            return;
        }
        if (print != nullptr && print->canceled())
            throw CanceledException();
        TextureMappingMaterialWeightResolver material_weights(context);
        if (!material_weights.valid()) {
            fail(TextureMappingSurfaceSamplerStatus::InvalidArguments);
            return;
        }
        dithering_enabled = context.solver_options.dithering_enabled;
        smoothing_radius_mm = std::max(options.sampling_resolution_mm * 2.5, options.line_width_mm * 0.5);
        if (!finite_positive(smoothing_radius_mm)) {
            fail(TextureMappingSurfaceSamplerStatus::InvalidArguments);
            return;
        }
        tie_epsilon = std::max(1e-18, options.sampling_resolution_mm * options.sampling_resolution_mm * kDistanceTieFactor);
        sample_indices.resize(geometry->sources.size());
        segment_index.entries.reserve(geometry->segments.size());

        // Count before any source solve or allocation. Long edges are sampled
        // at the requested pitch rather than silently reducing their density.
        size_t total_samples = 0;
        for (const Geometry::Segment &segment : geometry->segments) {
            const double length = (segment.b_mm - segment.a_mm).norm();
            const double requested_count = std::max(1.0, std::ceil(length / options.sampling_resolution_mm));
            if (!finite_positive(length) || !std::isfinite(requested_count) ||
                requested_count > double(options.max_weight_field_samples - total_samples)) {
                fail(TextureMappingSurfaceSamplerStatus::ResourceLimitExceeded);
                return;
            }
            total_samples += static_cast<size_t>(requested_count);
        }
        samples.reserve(total_samples);
        for (size_t i = 0; i < geometry->segments.size(); ++i) {
            const Geometry::Segment &segment = geometry->segments[i];
            if (segment.source_index >= geometry->sources.size()) {
                fail(TextureMappingSurfaceSamplerStatus::InvalidSurfaceSource);
                return;
            }
            segment_index.entries.push_back({ segment.a_mm.cwiseMin(segment.b_mm),
                                               segment.a_mm.cwiseMax(segment.b_mm), i });
            const Geometry::Source &source = geometry->sources[segment.source_index];
            const double length = (segment.b_mm - segment.a_mm).norm();
            const size_t count = static_cast<size_t>(std::max(1.0, std::ceil(length / options.sampling_resolution_mm)));
            const double sample_weight = length / double(count);
            for (size_t j = 0; j < count; ++j) {
                if ((samples.size() & size_t(0x3f)) == 0 && print != nullptr && print->canceled())
                    throw CanceledException();
                const double t = (double(j) + 0.5) / double(count);
                const Vec2d xy = segment.a_mm + (segment.b_mm - segment.a_mm) * t;
                const Vec3d weights = segment.barycentric_a + (segment.barycentric_b - segment.barycentric_a) * t;
                const TextureMappingRgbSampleResult color = material_weights.resolve(source_color(source, segment.triangle_index, weights, geometry->print_z_mm));
                const size_t sample_index = samples.size();
                // Store Miss and Error as first-class samples. Dropping either
                // would let adjacent colored samples fill a masked/broken source.
                samples.push_back({ xy, sample_weight, color });
                sample_indices[segment.source_index].entries.push_back({ xy, xy, sample_index });
            }
        }
        segment_index.build();
        for (SpatialIndex &index : sample_indices)
            index.build();
        status = TextureMappingSurfaceSamplerStatus::Ready;
    }

    TextureMappingRgbSampleResult sample(const Point &local_point_scaled) const
    {
        if (status != TextureMappingSurfaceSamplerStatus::Ready)
            return TextureMappingRgbSampleResult::failure(sampler_status_error(status));
        const Vec2d query(unscale<double>(local_point_scaled.x()), unscale<double>(local_point_scaled.y()));
        if (!query.allFinite())
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);

        size_t source_index = size_t(-1);
        double source_distance_sq = std::numeric_limits<double>::infinity();
        bool ambiguous_source = false;
        segment_index.nearest(query, source_distance_sq, tie_epsilon,
            [&](size_t segment_id, double &best_distance_sq) {
                const Geometry::Segment &segment = geometry->segments[segment_id];
                const Vec2d delta = segment.b_mm - segment.a_mm;
                const double t = std::clamp((query - segment.a_mm).dot(delta) / delta.squaredNorm(), 0.0, 1.0);
                const double distance_sq = (query - (segment.a_mm + delta * t)).squaredNorm();
                const detail::TextureMappingSurfaceHitOrder order = detail::classify_texture_mapping_surface_hit(
                    distance_sq, segment.source_index, best_distance_sq, source_index, tie_epsilon);
                if (source_index == size_t(-1) || order == detail::TextureMappingSurfaceHitOrder::UseCandidate) {
                    source_index = segment.source_index;
                    best_distance_sq = distance_sq;
                    ambiguous_source = false;
                } else if (order == detail::TextureMappingSurfaceHitOrder::Ambiguous) {
                    ambiguous_source = true;
                }
            });
        if (source_index == size_t(-1) || source_index >= sample_indices.size())
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::MissingRequiredSurface);
        if (ambiguous_source)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::AmbiguousSurface);

        const SpatialIndex &index = sample_indices[source_index];
        size_t nearest_sample = size_t(-1);
        double nearest_distance_sq = std::numeric_limits<double>::infinity();
        index.nearest(query, nearest_distance_sq, tie_epsilon,
            [&](size_t sample_id, double &best_distance_sq) {
                const double distance_sq = (query - samples[sample_id].xy_mm).squaredNorm();
                if (nearest_sample == size_t(-1) || distance_sq < best_distance_sq - tie_epsilon ||
                    (std::abs(distance_sq - best_distance_sq) <= tie_epsilon && sample_id < nearest_sample)) {
                    nearest_sample = sample_id;
                    best_distance_sq = distance_sq;
                }
            });
        if (nearest_sample == size_t(-1))
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::MissingRequiredSurface);
        const TextureMappingRgbSampleResult &nearest = samples[nearest_sample].color;
        if (nearest.outcome != TextureMappingSampleOutcome::Hit)
            return nearest;
        // Ordered Bayer still evaluates visibility at the actual path point.
        // Interpolating RGB first would alter the discrete dither decision.
        if (dithering_enabled && nearest.raw_channels == 0 && nearest.component_channels == 0)
            return nearest;

        double total_weight = 0.0;
        std::array<double, 3> rgb_sum { { 0.0, 0.0, 0.0 } };
        std::array<double, 4> value_sum { { 0.0, 0.0, 0.0, 0.0 } };
        const double radius_sq = smoothing_radius_mm * smoothing_radius_mm;
        const double inverse_two_sigma_sq = 1.0 / (radius_sq * 0.32);
        index.radius(query, radius_sq, [&](size_t sample_id) {
            const WeightedSample &sample = samples[sample_id];
            const TextureMappingRgbSampleResult &color = sample.color;
            if (color.outcome != TextureMappingSampleOutcome::Hit ||
                color.raw_channels != nearest.raw_channels || color.component_channels != nearest.component_channels)
                return;
            const double distance_sq = (query - sample.xy_mm).squaredNorm();
            const double weight = sample.weight * std::exp(-distance_sq * inverse_two_sigma_sq);
            if (!finite_positive(weight))
                return;
            total_weight += weight;
            for (size_t channel = 0; channel < rgb_sum.size(); ++channel)
                rgb_sum[channel] += double(color.rgb[channel]) * weight;
            const uint8_t channels = nearest.raw_channels != 0 ? nearest.raw_channels : nearest.component_channels;
            for (size_t channel = 0; channel < channels && channel < value_sum.size(); ++channel)
                value_sum[channel] += double(nearest.raw_channels != 0 ? color.raw_weights[channel] :
                                                                        color.component_weights[channel]) * weight;
        });
        if (!finite_positive(total_weight))
            return nearest;
        TextureMappingRgbSampleResult result = nearest;
        for (size_t channel = 0; channel < rgb_sum.size(); ++channel)
            result.rgb[channel] = float(std::clamp(rgb_sum[channel] / total_weight, 0.0, 1.0));
        const uint8_t channels = nearest.raw_channels != 0 ? nearest.raw_channels : nearest.component_channels;
        for (size_t channel = 0; channel < channels && channel < value_sum.size(); ++channel) {
            const float value = float(std::clamp(value_sum[channel] / total_weight, 0.0, 1.0));
            if (nearest.raw_channels != 0)
                result.raw_weights[channel] = value;
            else
                result.component_weights[channel] = value;
        }
        return result;
    }
};

TextureMappingLineWidthWeightField::TextureMappingLineWidthWeightField(
    const PrintObject &object, const LayerRegion &region, const TextureMappingOffsetContext &context,
    const TextureMappingSurfaceSamplerOptions &options, SurfaceColorSourceResolverCache *resolver_cache)
    : TextureMappingLineWidthWeightField(object, region, context, options, resolver_cache, nullptr) {}

TextureMappingLineWidthWeightField::TextureMappingLineWidthWeightField(
    const PrintObject &print_object, const LayerRegion &layer_region,
    const TextureMappingOffsetContext &context, const TextureMappingSurfaceSamplerOptions &options,
    SurfaceColorSourceResolverCache *resolver_cache, TextureMappingSurfaceSamplerCache *export_cache)
{
    auto geometry = std::make_shared<TextureMappingSurfaceSampler::Impl>();
    const Layer *layer = layer_region.layer();
    if (layer == nullptr || layer->object() != &print_object) {
        geometry->fail(TextureMappingSurfaceSamplerStatus::LayerObjectMismatch);
    } else {
        const TextureMappingSurfaceSourceSelection selection = select_texture_mapping_surface_sources(
            print_object.shared_regions(), &layer_region.region(), layer->slice_z);
        if (!selection.ready())
            geometry->fail(selection.status);
        else
            geometry->build(print_object, selection.model_part_volumes, layer->slice_z, layer->id(), options, resolver_cache, false, export_cache);
    }
    auto impl = std::make_shared<Impl>();
    impl->build(std::move(geometry), context, options, print_object.print());
    m_impl = std::move(impl);
}

TextureMappingSurfaceSamplerStatus TextureMappingLineWidthWeightField::status() const noexcept
{
    return m_impl ? m_impl->status : TextureMappingSurfaceSamplerStatus::InvalidArguments;
}

double TextureMappingLineWidthWeightField::print_z_mm() const noexcept
{
    return m_impl && m_impl->geometry ? m_impl->geometry->print_z_mm : 0.0;
}

double TextureMappingLineWidthWeightField::query_tolerance_mm() const noexcept
{
    return m_impl ? m_impl->smoothing_radius_mm : 0.0;
}

size_t TextureMappingLineWidthWeightField::source_count() const noexcept
{
    return m_impl && m_impl->geometry ? m_impl->geometry->sources.size() : 0;
}

size_t TextureMappingLineWidthWeightField::segment_count() const noexcept
{
    return m_impl && m_impl->geometry ? m_impl->geometry->segments.size() : 0;
}

size_t TextureMappingLineWidthWeightField::sample_count() const noexcept
{
    return m_impl ? m_impl->samples.size() : 0;
}

TextureMappingRgbSampleResult TextureMappingLineWidthWeightField::sample(const Point &local_point_scaled) const
{
    return m_impl ? m_impl->sample(local_point_scaled) :
                    TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady);
}

TextureMappingRgbSampleResult TextureMappingLineWidthWeightField::sample(const TextureMappingSurfaceSample &sample) const
{
    return this->sample(sample.local_point_scaled);
}

TextureMappingRgbSampler TextureMappingLineWidthWeightField::rgb_sampler() const
{
    const std::shared_ptr<const Impl> impl = m_impl;
    return [impl](const TextureMappingSurfaceSample &sample) {
        return impl ? impl->sample(sample.local_point_scaled) :
                      TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady);
    };
}

} // namespace Slic3r
