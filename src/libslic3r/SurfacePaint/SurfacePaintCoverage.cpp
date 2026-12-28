#include "SurfacePaintCoverage.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <iomanip>
#include <limits>
#include <sstream>
#include <tuple>

namespace Slic3r {

namespace {

template<class T>
void hash_combine(uint64_t& seed, T value)
{
    const uint64_t v = static_cast<uint64_t>(std::hash<T>{}(value));
    seed ^= v + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
}

bool finite_vector(const std::array<float, 3>& value)
{
    return std::isfinite(value[0]) && std::isfinite(value[1]) && std::isfinite(value[2]);
}

uint32_t float_bits(float value)
{
    uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value), "float and uint32_t must have equal size");
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

const char* primitive_name(PaintBrushPrimitive primitive)
{
    switch (primitive) {
    case PaintBrushPrimitive::Circle: return "Circle";
    case PaintBrushPrimitive::Sphere: return "Sphere";
    case PaintBrushPrimitive::Capsule: return "Capsule";
    case PaintBrushPrimitive::ProjectedCapsule: return "ProjectedCapsule";
    case PaintBrushPrimitive::Invalid: break;
    }
    return "Invalid";
}

} // namespace

bool SurfacePaintCellKey::operator==(const SurfacePaintCellKey& other) const
{
    return facet_id == other.facet_id && level == other.level && child_path == other.child_path;
}

bool SurfacePaintCellKey::operator<(const SurfacePaintCellKey& other) const
{
    return std::tie(facet_id, level, child_path) <
           std::tie(other.facet_id, other.level, other.child_path);
}

bool surface_paint_cell_key_is_valid(const SurfacePaintCellKey& key)
{
    if (key.level > kSurfacePaintMaxLevel)
        return false;
    if (key.level == 0)
        return key.child_path == 0;
    const uint32_t bits = 2u * key.level;
    return (key.child_path >> bits) == 0;
}

std::string surface_paint_cell_key_debug_string(const SurfacePaintCellKey& key)
{
    std::ostringstream out;
    out << "facet=" << key.facet_id << ",level=" << key.level
        << ",child_path=0x" << std::hex << key.child_path;
    return out.str();
}

uint64_t surface_paint_cell_key_hash(const SurfacePaintCellKey& key)
{
    uint64_t result = 0;
    hash_combine(result, key.facet_id);
    hash_combine(result, key.level);
    hash_combine(result, key.child_path);
    return result;
}

bool surface_paint_state_is_valid(SurfacePaintState state)
{
    const auto code = static_cast<uint8_t>(state);
    return surface_paint_state_code_is_valid(code);
}

bool surface_paint_hierarchy_state_is_valid(SurfacePaintState state)
{
    return surface_paint_state_is_valid(state) ||
           state == SurfacePaintState::Inherited;
}

const char* surface_paint_state_name(SurfacePaintState state)
{
    switch (state) {
    case SurfacePaintState::Unpainted: return "Unpainted";
    case SurfacePaintState::Material1: return "Material1";
    case SurfacePaintState::Material2: return "Material2";
    case SurfacePaintState::Material3: return "Material3";
    case SurfacePaintState::Material4: return "Material4";
    case SurfacePaintState::Material5: return "Material5";
    case SurfacePaintState::Inherited: return "Inherited";
    case SurfacePaintState::Invalid: break;
    }
    if (surface_paint_state_is_valid(state)) {
        static const auto names = [] {
            std::array<std::string, kSurfacePaintMaterialCount + 1u> values;
            for (uint32_t code = 1; code <= kSurfacePaintMaterialCount; ++code)
                values[code] = "Material" + std::to_string(code);
            return values;
        }();
        return names[static_cast<uint8_t>(state)].c_str();
    }
    return "Invalid";
}

bool SurfacePaintRevision::operator==(const SurfacePaintRevision& other) const
{
    return std::tie(mesh_revision, domain_revision, commit_revision, stroke_id) ==
           std::tie(other.mesh_revision, other.domain_revision, other.commit_revision, other.stroke_id);
}

bool SurfacePaintRevision::operator<(const SurfacePaintRevision& other) const
{
    return std::tie(mesh_revision, domain_revision, commit_revision, stroke_id) <
           std::tie(other.mesh_revision, other.domain_revision, other.commit_revision, other.stroke_id);
}

std::string surface_paint_revision_debug_string(const SurfacePaintRevision& revision)
{
    std::ostringstream out;
    out << "mesh=" << revision.mesh_revision << ",domain=" << revision.domain_revision
        << ",commit=" << revision.commit_revision << ",stroke=" << revision.stroke_id;
    return out.str();
}

uint64_t surface_paint_revision_hash(const SurfacePaintRevision& revision)
{
    uint64_t result = 0;
    hash_combine(result, revision.mesh_revision);
    hash_combine(result, revision.domain_revision);
    hash_combine(result, revision.commit_revision);
    hash_combine(result, revision.stroke_id);
    return result;
}

bool PaintBrushFootprint::operator==(const PaintBrushFootprint& other) const
{
    return primitive == other.primitive && start_world == other.start_world &&
           end_world == other.end_world && normal_world == other.normal_world &&
           radius_world == other.radius_world;
}

bool PaintBrushFootprint::operator<(const PaintBrushFootprint& other) const
{
    return std::tie(primitive, start_world, end_world, normal_world, radius_world) <
           std::tie(other.primitive, other.start_world, other.end_world,
                    other.normal_world, other.radius_world);
}

bool surface_paint_brush_footprint_is_valid(const PaintBrushFootprint& footprint)
{
    if (footprint.primitive == PaintBrushPrimitive::Invalid ||
        !finite_vector(footprint.start_world) || !finite_vector(footprint.end_world) ||
        !finite_vector(footprint.normal_world) ||
        !(footprint.radius_world >= 0.f) || !std::isfinite(footprint.radius_world))
        return false;
    const float normal_length_sq = footprint.normal_world[0] * footprint.normal_world[0] +
                                   footprint.normal_world[1] * footprint.normal_world[1] +
                                   footprint.normal_world[2] * footprint.normal_world[2];
    return normal_length_sq > 1e-12f && std::isfinite(normal_length_sq);
}

uint64_t surface_paint_brush_footprint_hash(const PaintBrushFootprint& footprint)
{
    uint64_t result = 0;
    hash_combine(result, static_cast<uint8_t>(footprint.primitive));
    for (const auto vector : {footprint.start_world, footprint.end_world, footprint.normal_world})
        for (float component : vector)
            hash_combine(result, float_bits(component));
    hash_combine(result, float_bits(footprint.radius_world));
    return result;
}

std::string surface_paint_brush_footprint_debug_string(const PaintBrushFootprint& footprint)
{
    std::ostringstream out;
    out << primitive_name(footprint.primitive) << "[start=(" << footprint.start_world[0]
        << "," << footprint.start_world[1] << "," << footprint.start_world[2]
        << "),end=(" << footprint.end_world[0] << "," << footprint.end_world[1]
        << "," << footprint.end_world[2] << "),radius=" << footprint.radius_world << "]";
    return out.str();
}

const char* paint_footprint_relation_name(PaintFootprintRelation relation)
{
    switch (relation) {
    case PaintFootprintRelation::Outside: return "Outside";
    case PaintFootprintRelation::Inside: return "Inside";
    case PaintFootprintRelation::Boundary: return "Boundary";
    case PaintFootprintRelation::Invalid: break;
    }
    return "Invalid";
}

bool paint_footprint_relation_is_valid(PaintFootprintRelation relation)
{
    return relation == PaintFootprintRelation::Outside ||
           relation == PaintFootprintRelation::Inside ||
           relation == PaintFootprintRelation::Boundary;
}

bool PaintCoverageEstimate::operator==(const PaintCoverageEstimate& other) const
{
    return coverage_u16 == other.coverage_u16 && error_bound_u16 == other.error_bound_u16 &&
           relation == other.relation;
}

bool PaintCoverageEstimate::operator<(const PaintCoverageEstimate& other) const
{
    return std::tie(coverage_u16, error_bound_u16, relation) <
           std::tie(other.coverage_u16, other.error_bound_u16, other.relation);
}

float PaintCoverageEstimate::coverage_fraction() const
{
    return surface_paint_dequantize_coverage(coverage_u16);
}

float PaintCoverageEstimate::error_fraction() const
{
    return surface_paint_dequantize_coverage(error_bound_u16);
}

std::string paint_coverage_estimate_debug_string(const PaintCoverageEstimate& estimate)
{
    std::ostringstream out;
    out << "coverage_u16=" << estimate.coverage_u16 << ",error_u16="
        << estimate.error_bound_u16 << ",relation=" << paint_footprint_relation_name(estimate.relation);
    return out.str();
}

uint64_t paint_coverage_estimate_hash(const PaintCoverageEstimate& estimate)
{
    uint64_t result = 0;
    hash_combine(result, estimate.coverage_u16);
    hash_combine(result, estimate.error_bound_u16);
    hash_combine(result, static_cast<uint8_t>(estimate.relation));
    return result;
}

bool PaintPrecisionContract::operator==(const PaintPrecisionContract& other) const
{
    return std::tie(contract_version, epsilon_abs, quality_divisor,
                    coverage_commit_threshold, coverage_tie_epsilon, max_lod, max_cells) ==
           std::tie(other.contract_version, other.epsilon_abs, other.quality_divisor,
                    other.coverage_commit_threshold, other.coverage_tie_epsilon,
                    other.max_lod, other.max_cells);
}

bool PaintPrecisionContract::operator<(const PaintPrecisionContract& other) const
{
    return std::tie(contract_version, epsilon_abs, quality_divisor,
                    coverage_commit_threshold, coverage_tie_epsilon, max_lod, max_cells) <
           std::tie(other.contract_version, other.epsilon_abs, other.quality_divisor,
                    other.coverage_commit_threshold, other.coverage_tie_epsilon,
                    other.max_lod, other.max_cells);
}

PaintPrecisionContract surface_paint_default_precision_contract()
{
    return {};
}

bool surface_paint_precision_contract_is_valid(const PaintPrecisionContract& contract)
{
    return contract.contract_version == kSurfacePaintContractVersion &&
           std::isfinite(contract.epsilon_abs) && contract.epsilon_abs > 0.f &&
           std::isfinite(contract.quality_divisor) && contract.quality_divisor > 0.f &&
           std::isfinite(contract.coverage_commit_threshold) &&
           contract.coverage_commit_threshold >= 0.f && contract.coverage_commit_threshold <= 1.f &&
           std::isfinite(contract.coverage_tie_epsilon) && contract.coverage_tie_epsilon >= 0.f &&
           contract.max_lod <= kSurfacePaintMaxLevel && contract.max_cells > 0;
}

std::string surface_paint_precision_contract_debug_string(const PaintPrecisionContract& contract)
{
    std::ostringstream out;
    out << "version=" << contract.contract_version << ",epsilon_abs=" << contract.epsilon_abs
        << ",q=" << contract.quality_divisor << ",threshold=" << contract.coverage_commit_threshold
        << ",tie_epsilon=" << contract.coverage_tie_epsilon << ",max_lod=" << contract.max_lod
        << ",max_cells=" << contract.max_cells;
    return out.str();
}

uint64_t surface_paint_precision_contract_hash(const PaintPrecisionContract& contract)
{
    uint64_t result = 0;
    hash_combine(result, contract.contract_version);
    hash_combine(result, float_bits(contract.epsilon_abs));
    hash_combine(result, float_bits(contract.quality_divisor));
    hash_combine(result, float_bits(contract.coverage_commit_threshold));
    hash_combine(result, float_bits(contract.coverage_tie_epsilon));
    hash_combine(result, contract.max_lod);
    hash_combine(result, contract.max_cells);
    return result;
}

float surface_paint_target_cell_size(float radius_world, const PaintPrecisionContract& contract)
{
    if (!surface_paint_precision_contract_is_valid(contract) ||
        !(radius_world > 0.f) || !std::isfinite(radius_world))
        return 0.f;
    return std::min(contract.epsilon_abs, radius_world / contract.quality_divisor);
}

bool surface_paint_validate_precision_contract(const PaintPrecisionContract& contract,
                                               std::string* reason)
{
    if (surface_paint_precision_contract_is_valid(contract)) {
        if (reason)
            reason->clear();
        return true;
    }
    if (reason)
        *reason = "contract version, finite positive precision, threshold, LOD, or cell budget is invalid";
    return false;
}

uint16_t surface_paint_quantize_coverage(float fraction)
{
    if (!std::isfinite(fraction) || fraction <= 0.f)
        return 0;
    if (fraction >= 1.f)
        return std::numeric_limits<uint16_t>::max();
    const float scaled = fraction * static_cast<float>(std::numeric_limits<uint16_t>::max());
    return static_cast<uint16_t>(std::floor(scaled + 0.5f));
}

float surface_paint_dequantize_coverage(uint16_t value)
{
    return static_cast<float>(value) / static_cast<float>(std::numeric_limits<uint16_t>::max());
}

PaintCoverageEstimate surface_paint_make_coverage_estimate(float coverage_fraction,
                                                            float error_fraction,
                                                            PaintFootprintRelation relation)
{
    PaintCoverageEstimate result;
    result.coverage_u16 = surface_paint_quantize_coverage(coverage_fraction);
    result.error_bound_u16 = surface_paint_quantize_coverage(error_fraction);
    result.relation = paint_footprint_relation_is_valid(relation) ? relation : PaintFootprintRelation::Invalid;
    return result;
}

bool surface_paint_coverage_meets_commit_threshold(const PaintCoverageEstimate& estimate,
                                                   const PaintPrecisionContract& contract)
{
    if (!surface_paint_precision_contract_is_valid(contract) ||
        !paint_footprint_relation_is_valid(estimate.relation))
        return false;
    if (estimate.relation == PaintFootprintRelation::Outside)
        return false;
    if (estimate.relation == PaintFootprintRelation::Inside)
        return true;
    const float lower_bound = estimate.coverage_fraction() - estimate.error_fraction();
    const float distance_to_threshold = lower_bound - contract.coverage_commit_threshold;
    if (std::fabs(distance_to_threshold) <= contract.coverage_tie_epsilon)
        return estimate.coverage_u16 >= surface_paint_quantize_coverage(contract.coverage_commit_threshold);
    return lower_bound >= contract.coverage_commit_threshold;
}

float surface_paint_estimated_painted_area(float triangle_area,
                                           const PaintCoverageEstimate& estimate)
{
    if (!(triangle_area >= 0.f) || !std::isfinite(triangle_area) ||
        !paint_footprint_relation_is_valid(estimate.relation))
        return std::numeric_limits<float>::max();
    return triangle_area * estimate.coverage_fraction();
}

float surface_paint_painted_area_relative_error(float reference_area,
                                                float estimated_area)
{
    if (!(reference_area >= 0.f) || !(estimated_area >= 0.f) ||
        !std::isfinite(reference_area) || !std::isfinite(estimated_area))
        return std::numeric_limits<float>::max();
    if (reference_area == 0.f)
        return estimated_area == 0.f ? 0.f : 1.f;
    return std::fabs(estimated_area - reference_area) / reference_area;
}

float surface_paint_boundary_hausdorff_error(const std::vector<Vec3f>& first,
                                             const std::vector<Vec3f>& second)
{
    if (first.empty() && second.empty())
        return 0.f;
    if (first.empty() || second.empty())
        return std::numeric_limits<float>::max();

    const auto directed = [](const std::vector<Vec3f>& source,
                             const std::vector<Vec3f>& target) {
        float maximum = 0.f;
        for (const Vec3f& point : source) {
            float nearest = std::numeric_limits<float>::max();
            for (const Vec3f& candidate : target)
                nearest = std::min(nearest, (point - candidate).norm());
            maximum = std::max(maximum, nearest);
        }
        return maximum;
    };
    return std::max(directed(first, second), directed(second, first));
}

} // namespace Slic3r
