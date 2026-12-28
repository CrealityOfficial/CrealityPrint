#include "Layer.hpp"
#include "ZaaPathGeometry.hpp"
#include "BridgeDetector.hpp"
#include "Color.hpp"
#include "ClipperUtils.hpp"
#include "Geometry.hpp"
#include "PerimeterGenerator.hpp"
#include "Print.hpp"
#include "Surface.hpp"
#include "TextureMappingExterior.hpp"
#include "TextureMappingOffset.hpp"
#include "TextureMappingSurfaceSampler.hpp"
#include "BoundingBox.hpp"
#include "SVG.hpp"
#include "Algorithm/RegionExpansion.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <string>

#include <boost/log/trivial.hpp>
#include <boost/algorithm/clamp.hpp>

namespace Slic3r {

// Other entity types may emit open paths, which do not use loop clipping.
static bool perimeter_survives_seam_gap(const ExtrusionEntity &entity, double gap)
{
    if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity))
        return loop->length() > gap;
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity))
        return std::any_of(collection->entities.begin(), collection->entities.end(), [gap](const ExtrusionEntity *child) {
            return perimeter_survives_seam_gap(*child, gap);
        });
    return true;
}

bool LayerRegion::has_printable_perimeters() const
{
    if (perimeters.empty())
        return false;
    const auto &config = layer()->object()->print()->config();
    const auto &region_config = region().config();
    if (config.enable_prime_tower || config.spiral_mode || region_config.seam_slope_type.value != SeamScarfType::None ||
        region_config.seam_gap.value <= 0. || config.nozzle_diameter.values.empty())
        return true;

    // A wipe override can select a different nozzle. Only skip a region if
    // every loop disappears even with the smallest possible seam gap.
    const auto &diameters = config.nozzle_diameter.values;
    const double gap = scale_(region_config.seam_gap.get_abs_value(*std::min_element(diameters.begin(), diameters.end())));
    return perimeter_survives_seam_gap(perimeters, gap);
}

Flow LayerRegion::flow(FlowRole role) const
{
    return this->flow(role, m_layer->height);
}

Flow LayerRegion::flow(FlowRole role, double layer_height) const
{
    // General slicing, repair and support logic use the ordinary process flow.
    return m_region->flow(*m_layer->object(), role, layer_height,
                          m_layer->id() == 0, m_layer->outer_perimeter_width());
}

namespace {

Flow texture_mapping_external_perimeter_flow(const LayerRegion &layer_region)
{
    Flow result = layer_region.flow(frExternalPerimeter);
    // A native repair has no surface at this layer's source plane. Preserve its
    // ordinary, printable wall geometry rather than reserving a Mapping wall.
    if (layer_region.native_slices_repaired)
        return result;
    const double layer_height = layer_region.layer()->height;
    const PrintObject *print_object = layer_region.layer()->object();
    const Print *print = print_object != nullptr ? print_object->print() : nullptr;
    if (print == nullptr)
        return result;
    const PrintRegionConfig &region_config = layer_region.region().config();
    const int wall_filament = region_config.wall_filament.value;
    const TextureMappingZone *zone = wall_filament > 0 ?
        print->texture_mapping_manager().zone_from_runtime_id(static_cast<unsigned int>(wall_filament)) : nullptr;
    if (region_config.wall_loops.value <= 0 ||
        zone == nullptr || !zone->ready_for_assignment() ||
        zone->component_ids.size() <= 1 ||
        (zone->sidewall_options.modulation_mode != TextureMappingModulationMode::LineWidth &&
         zone->sidewall_options.modulation_mode != TextureMappingModulationMode::PerimeterPathV2))
        return result;

    const auto parameters = texture_mapping_process_parameters(
        print->config(), zone->sidewall_options.modulation_mode,
        &print_object->model_object()->config.get());
    const double minimum_width = parameters.minimum_outer_width_mm;
    const double maximum_width = parameters.maximum_outer_width_mm;
    const double strength = parameters.strength_percent;
    constexpr double geometry_epsilon_mm = 0.0001;
    if (!std::isfinite(layer_height) || layer_height <= 0.0 ||
        !std::isfinite(minimum_width) || !std::isfinite(maximum_width) ||
        !std::isfinite(strength) || strength < 0.0 || strength > 100.0 ||
        minimum_width < 0.05 || maximum_width > 2.0 ||
        minimum_width <= layer_height * (1.0 - PI / 4.0) + geometry_epsilon_mm ||
        maximum_width < minimum_width)
        throw SlicingError("Texture Mapping process width settings are invalid for the current layer height.");
    // Keep the natural Wmax spacing. Line-width postprocessing moves narrower outer paths inward
    // while keeping their inner envelope at Wmax, so inner walls and fills must reserve it.
    return result.with_width(static_cast<float>(maximum_width));
}

} // namespace

Flow LayerRegion::bridging_flow(FlowRole role, bool thick_bridge) const
{
    const PrintRegion       &region         = this->region();
    const PrintRegionConfig &region_config  = region.config();
    const PrintObject       &print_object   = *this->layer()->object();
    Flow bridge_flow;
    auto nozzle_diameter = float(get_physical_nozzle_diameter(print_object.print()->config(), region.extruder(role) - 1));
    if (thick_bridge) {
        // The old Slic3r way (different from all other slicers): Use rounded extrusions.
        // Get the configured nozzle_diameter for the extruder associated to the flow role requested.
        // Here this->extruder(role) - 1 may underflow to MAX_INT, but then the get_at() will follback to zero'th element, so everything is all right.
        // Applies default bridge spacing.
        bridge_flow = Flow::bridging_flow(float(sqrt(region_config.bridge_flow)) * nozzle_diameter, nozzle_diameter);
    } else {
        // The same way as other slicers: Use normal extrusions. Apply bridge_flow while maintaining the original spacing.
        bridge_flow = this->flow(role).with_flow_ratio(region_config.bridge_flow);
    }
    return bridge_flow;

}

// Fill in layerm->fill_surfaces by trimming the layerm->slices by the cummulative layerm->fill_surfaces.
void LayerRegion::slices_to_fill_surfaces_clipped()
{
    // Note: this method should be idempotent, but fill_surfaces gets modified 
    // in place. However we're now only using its boundaries (which are invariant)
    // so we're safe. This guarantees idempotence of prepare_infill() also in case
    // that combine_infill() turns some fill_surface into VOID surfaces.
    // Collect polygons per surface type.
    std::array<SurfacesPtr, size_t(stCount)> by_surface;
    for (Surface &surface : this->slices.surfaces)
        by_surface[size_t(surface.surface_type)].emplace_back(&surface);
    // Trim surfaces by the fill_boundaries.
    this->fill_surfaces.surfaces.clear();
    for (size_t surface_type = 0; surface_type < size_t(stCount); ++ surface_type) {
        const SurfacesPtr &this_surfaces = by_surface[surface_type];
        if (! this_surfaces.empty())
            this->fill_surfaces.append(intersection_ex(this_surfaces, this->fill_expolygons), SurfaceType(surface_type));
    }
}

static int wall_filament_group(const ExtrusionEntity &wall)
{
    if (!is_inner_wall_extrusion(wall))
        return 0;
    return wall.inset_idx > 0 ? wall.inset_idx : 1;
}

static void split_perimeters_for_inner_wall_filaments(ExtrusionEntityCollection &perimeters)
{
    ExtrusionEntitiesPtr separated;
    separated.reserve(perimeters.entities.size() * 2);

    for (ExtrusionEntity *&entity : perimeters.entities) {
        auto *island = dynamic_cast<ExtrusionEntityCollection *>(entity);
        if (island == nullptr) {
            separated.emplace_back(entity);
            entity = nullptr;
            continue;
        }

        ExtrusionEntityCollection *current = nullptr;
        int current_group = -1;
        for (ExtrusionEntity *&wall : island->entities) {
            const int wall_group = wall_filament_group(*wall);
            if (current == nullptr || current_group != wall_group) {
                current = new ExtrusionEntityCollection();
                current->inset_idx = wall_group;
                current->no_sort = island->no_sort;
                current->loop_node_range = island->loop_node_range;
                if (!island->no_sort && !island->can_reverse())
                    current->set_reverse();
                separated.emplace_back(current);
                current_group = wall_group;
            }
            current->entities.emplace_back(wall);
            wall = nullptr;
        }
        island->entities.clear();
        delete island;
        entity = nullptr;
    }

    perimeters.entities.clear();
    perimeters.entities = std::move(separated);
}

namespace {

bool texture_mapping_checked_point(double x, double y, Point &out) noexcept
{
    if (!std::isfinite(x) || !std::isfinite(y) ||
        x < double(std::numeric_limits<coord_t>::lowest()) ||
        x > double(std::numeric_limits<coord_t>::max()) ||
        y < double(std::numeric_limits<coord_t>::lowest()) ||
        y > double(std::numeric_limits<coord_t>::max()))
        return false;
    out = Point(coord_t(std::llround(x)), coord_t(std::llround(y)));
    return true;
}

TextureMappingSurfaceSample texture_mapping_boundary_midpoint_sample(
    const Point &a, const Point &b)
{
    TextureMappingSurfaceSample sample;
    const double dx = double(b.x()) - double(a.x());
    const double dy = double(b.y()) - double(a.y());
    const double length = std::hypot(dx, dy);
    if (!std::isfinite(length) || length <= 0.0 ||
        !texture_mapping_checked_point(0.5 * (double(a.x()) + double(b.x())),
                                       0.5 * (double(a.y()) + double(b.y())),
                                       sample.local_point_scaled)) {
        sample.inward_unit = Vec2d::Zero();
        return sample;
    }
    sample.local_position_mm = Vec2d(
        unscale<double>(sample.local_point_scaled.x()),
        unscale<double>(sample.local_point_scaled.y()));
    sample.inward_unit = Vec2d(-dy / length, dx / length);
    return sample;
}

bool texture_mapping_valid_probe(double probe_distance_mm) noexcept
{
    return std::isfinite(probe_distance_mm) && probe_distance_mm > 0.0 &&
           probe_distance_mm <= 1.0;
}

} // namespace

TextureMappingLayerExteriorFilter::TextureMappingLayerExteriorFilter(
    ExPolygons layer_material)
    : m_layer_material(std::move(layer_material))
{
    m_bounding_boxes.reserve(m_layer_material.size());
    for (const ExPolygon &expolygon : m_layer_material)
        m_bounding_boxes.emplace_back(get_extents(expolygon));
}

bool TextureMappingLayerExteriorFilter::valid() const noexcept
{
    return !m_layer_material.empty() &&
           m_layer_material.size() == m_bounding_boxes.size() &&
           std::all_of(m_layer_material.begin(), m_layer_material.end(),
                       [](const ExPolygon &expolygon) {
                           return !expolygon.empty() && expolygon.is_valid();
                       });
}

bool TextureMappingLayerExteriorFilter::contains_strict(const Point &point) const
{
    for (size_t idx = 0; idx < m_layer_material.size(); ++idx)
        if (m_bounding_boxes[idx].contains(point) &&
            m_layer_material[idx].contains(point, false))
            return true;
    return false;
}

TextureMappingProtectionDecision TextureMappingLayerExteriorFilter::classify_sample(
    const TextureMappingSurfaceSample &sample,
    double                             probe_distance_mm) const
{
    if (!this->valid() || !texture_mapping_valid_probe(probe_distance_mm) ||
        !std::isfinite(sample.inward_unit.x()) ||
        !std::isfinite(sample.inward_unit.y()))
        return TextureMappingProtectionDecision::Invalid;

    const double normal_length = sample.inward_unit.norm();
    if (!std::isfinite(normal_length) || normal_length <= 1e-9)
        return TextureMappingProtectionDecision::Invalid;
    const Vec2d inward = sample.inward_unit / normal_length;
    const Vec2d tangent(inward.y(), -inward.x());
    const double probe_scaled = scale_(probe_distance_mm);
    const double tangent_probe_scaled =
        std::max(1.0, std::min(0.25 * probe_scaled, scale_(0.001)));
    const double base_x = double(sample.local_point_scaled.x()) +
                          tangent.x() * tangent_probe_scaled;
    const double base_y = double(sample.local_point_scaled.y()) +
                          tangent.y() * tangent_probe_scaled;

    Point inward_point;
    Point outward_point;
    if (!texture_mapping_checked_point(base_x + inward.x() * probe_scaled,
                                       base_y + inward.y() * probe_scaled,
                                       inward_point) ||
        !texture_mapping_checked_point(base_x - inward.x() * probe_scaled,
                                       base_y - inward.y() * probe_scaled,
                                       outward_point))
        return TextureMappingProtectionDecision::Invalid;

    const bool inward_is_material = this->contains_strict(inward_point);
    const bool outward_is_material = this->contains_strict(outward_point);
    return inward_is_material && !outward_is_material ?
        TextureMappingProtectionDecision::Allow :
        TextureMappingProtectionDecision::Protect;
}

TextureMappingProtectionDecision TextureMappingLayerExteriorFilter::classify_region(
    const SurfaceCollection &region_slices,
    double                   probe_distance_mm) const
{
    if (!this->valid() || region_slices.empty() ||
        !texture_mapping_valid_probe(probe_distance_mm))
        return TextureMappingProtectionDecision::Invalid;

    bool saw_valid_segment = false;
    const auto classify_boundary = [this, probe_distance_mm, &saw_valid_segment]
        (const Polygon &boundary) {
            if (boundary.points.size() < 3)
                return TextureMappingProtectionDecision::Invalid;
            for (size_t idx = 0; idx < boundary.points.size(); ++idx) {
                const Point &a = boundary.points[idx];
                const Point &b = boundary.points[(idx + 1) % boundary.points.size()];
                if (a == b)
                    continue;
                saw_valid_segment = true;
                const TextureMappingProtectionDecision decision =
                    this->classify_sample(
                        texture_mapping_boundary_midpoint_sample(a, b),
                        probe_distance_mm);
                if (decision != TextureMappingProtectionDecision::Protect)
                    return decision;
            }
            return TextureMappingProtectionDecision::Protect;
        };

    for (const Surface &surface : region_slices.surfaces) {
        TextureMappingProtectionDecision decision =
            classify_boundary(surface.expolygon.contour);
        if (decision != TextureMappingProtectionDecision::Protect)
            return decision;
        for (const Polygon &hole : surface.expolygon.holes) {
            decision = classify_boundary(hole);
            if (decision != TextureMappingProtectionDecision::Protect)
                return decision;
        }
    }
    return saw_valid_segment ? TextureMappingProtectionDecision::Protect :
                               TextureMappingProtectionDecision::Invalid;
}

namespace {

void set_texture_mapping_physical_tool(ExtrusionEntityCollection &collection, int physical_tool_0based)
{
    collection.texture_mapping_extruder_override = physical_tool_0based;
    for (ExtrusionEntity *entity : collection.entities)
        if (auto *nested = dynamic_cast<ExtrusionEntityCollection *>(entity))
            set_texture_mapping_physical_tool(*nested, physical_tool_0based);
}

std::vector<SolverColorRGB> texture_mapping_component_colors(const TextureMappingZone &zone,
                                                              const PrintConfig         &print_config)
{
    std::vector<SolverColorRGB> result;
    result.reserve(zone.component_ids.size());
    for (const unsigned int physical_id_1based : zone.component_ids) {
        if (physical_id_1based == 0 || physical_id_1based > print_config.filament_colour.values.size())
            throw SlicingError("Texture Mapping zone references an unavailable physical filament color.");
        ColorRGB color;
        if (!decode_color(print_config.filament_colour.values[physical_id_1based - 1], color))
            throw SlicingError("Texture Mapping zone references an invalid physical filament color.");
        result.push_back({ { color.r(), color.g(), color.b() } });
    }
    return result;
}

unsigned int texture_mapping_physical_component(const TextureMappingManager &texture_manager,
                                                unsigned int                 texture_runtime_id,
                                                size_t                       layer_id,
                                                const PrintConfig           &print_config)
{
    const std::optional<unsigned int> physical_id =
        texture_manager.resolve_zone_component(texture_runtime_id, static_cast<int>(layer_id));
    if (!physical_id || *physical_id == 0 ||
        *physical_id > print_config.filament_diameter.values.size())
        throw SlicingError("Texture Mapping could not resolve a physical component for this layer.");
    return *physical_id;
}

bool texture_mapping_all_boundaries_are_small(const SurfaceCollection &slices,
                                              double                   threshold_mm)
{
    if (!std::isfinite(threshold_mm) || threshold_mm <= 0.0)
        return false;

    bool saw_boundary = false;
    const auto boundary_is_small = [threshold_mm, &saw_boundary](const Polygon &boundary) {
        const double length_mm = unscale<double>(boundary.length());
        saw_boundary = true;
        return std::isfinite(length_mm) && length_mm > 0.0 &&
               length_mm <= threshold_mm;
    };

    for (const Surface &surface : slices.surfaces) {
        if (!boundary_is_small(surface.expolygon.contour))
            return false;
        for (const Polygon &hole : surface.expolygon.holes)
            if (!boundary_is_small(hole))
                return false;
    }
    return saw_boundary;
}

} // namespace

void Layer::apply_perimeter_path_modulation_v2(
    SurfaceColorSourceResolverCache *resolver_cache,
    TextureMappingCandidateSetCache *candidate_set_cache)
{
    PrintObject *print_object = this->object();
    if (print_object == nullptr || print_object->print() == nullptr)
        return;

    const Print                 &print           = *print_object->print();
    const PrintConfig           &print_config    = print.config();
    const TextureMappingManager &texture_manager = print.texture_mapping_manager();

    bool needs_geometry_update = false;
    for (const LayerRegion *layerm : m_regions) {
        if (layerm == nullptr)
            continue;
        const int wall_filament = layerm->region().config().wall_filament.value;
        const unsigned int texture_runtime_id =
            wall_filament > 0 ? static_cast<unsigned int>(wall_filament) : 0u;
        const TextureMappingZone *zone = texture_manager.zone_from_runtime_id(texture_runtime_id);
        if (layerm->perimeter_path_modulation_v2_applied ||
            (layerm->region().config().wall_loops.value > 0 &&
             zone != nullptr &&
             zone->sidewall_options.modulation_mode == TextureMappingModulationMode::PerimeterPathV2)) {
            needs_geometry_update = true;
            break;
        }
    }
    if (!needs_geometry_update)
        return;

    // Always restart from the post-slice geometry. This makes the prepass safe
    // to repeat and also removes stale modulation when a zone is disabled.
    for (LayerRegion *layerm : m_regions) {
        if (layerm == nullptr)
            continue;
        if (layerm->unmodulated_raw_slices.empty() && !layerm->raw_slices.empty())
            layerm->unmodulated_raw_slices = layerm->raw_slices;
        if (layerm->unmodulated_raw_slices.empty() && !layerm->slices.empty())
            layerm->unmodulated_raw_slices = to_expolygons(layerm->slices.surfaces);

        if (!layerm->unmodulated_raw_slices.empty() || !layerm->slices.empty()) {
            layerm->slices.set(layerm->unmodulated_raw_slices, stInternal);
            layerm->raw_slices = layerm->unmodulated_raw_slices;
        } else {
            layerm->raw_slices.clear();
        }
        layerm->perimeter_path_modulation_v2_applied = false;
        layerm->perimeter_path_modulation_v2_recovered_material.clear();
    }

    std::unique_ptr<TextureMappingLayerExteriorFilter> layer_exterior_filter;
    const auto resolve_layer_exterior_filter = [&]()
        -> const TextureMappingLayerExteriorFilter & {
        if (layer_exterior_filter)
            return *layer_exterior_filter;

        Polygons layer_material_polygons;
        for (const LayerRegion *candidate : m_regions)
            if (candidate != nullptr && !candidate->slices.empty())
                polygons_append(layer_material_polygons,
                                to_polygons(candidate->slices.surfaces));
        if (layer_material_polygons.empty())
            throw SlicingError(
                "Texture Mapping could not derive the unmodulated layer material boundary.");

        ExPolygons layer_material;
        try {
            // Use the exact union here. Layer::make_slices() intentionally adds
            // a Clipper safety offset, which would move the classification
            // boundary away from the source region edges.
            layer_material = union_ex(layer_material_polygons);
        } catch (const std::bad_alloc &) {
            throw;
        } catch (...) {
            throw SlicingError(
                "Texture Mapping could not union the unmodulated layer regions for exterior-wall classification.");
        }
        layer_exterior_filter =
            std::make_unique<TextureMappingLayerExteriorFilter>(
                std::move(layer_material));
        if (!layer_exterior_filter->valid())
            throw SlicingError(
                "Texture Mapping produced an invalid layer exterior classification boundary.");
        return *layer_exterior_filter;
    };

    std::optional<ExPolygons> upper_unmodulated_slices;
    const auto resolve_upper_unmodulated_slices = [&]() -> const ExPolygons & {
        if (!upper_unmodulated_slices) {
            ExPolygons slices;
            for (const LayerRegion *upper_region : this->upper_layer->regions()) {
                if (upper_region == nullptr)
                    continue;
                if (!upper_region->unmodulated_raw_slices.empty())
                    append(slices, upper_region->unmodulated_raw_slices);
                else if (!upper_region->raw_slices.empty())
                    append(slices, upper_region->raw_slices);
                else
                    append(slices, to_expolygons(upper_region->slices.surfaces));
            }
            // Match Layer::make_slices() when merging multiple process regions.
            upper_unmodulated_slices = this->upper_layer->regions().size() == 1 ?
                std::move(slices) : union_safety_offset_ex(to_polygons(slices));
        }
        return *upper_unmodulated_slices;
    };

    for (LayerRegion *layerm : m_regions) {
        if (layerm == nullptr || layerm->slices.empty())
            continue;

        const PrintRegionConfig &region_config = layerm->region().config();
        if (region_config.wall_loops.value <= 0)
            continue;
        const unsigned int texture_runtime_id = region_config.wall_filament.value > 0 ?
            static_cast<unsigned int>(region_config.wall_filament.value) : 0u;
        const TextureMappingZone *texture_zone =
            texture_manager.zone_from_runtime_id(texture_runtime_id);
        if (texture_zone == nullptr)
            continue;
        if (texture_zone->sidewall_options.modulation_mode != TextureMappingModulationMode::PerimeterPathV2)
            continue;

        const ModelObject *model_object = print_object->model_object();
        const std::string object_name = model_object != nullptr ?
            model_object->name : std::string("N/A");
        const std::string diagnostic_prefix =
            std::string("Texture Mapping execution failed: mode=perimeter_path_v2") +
            ", zone_stable_id=" + std::to_string(texture_zone->stable_id) +
            ", zone_runtime_id=" + std::to_string(texture_runtime_id) +
            ", object=" + object_name +
            ", region=" + std::to_string(layerm->region().print_object_region_id()) +
            ", layer=" + std::to_string(this->id()) +
            ", slice_z=" + std::to_string(this->slice_z);
        const char *execution_stage = "zone readiness";

        try {
        if (!texture_zone->ready_for_assignment())
            throw SlicingError("A disabled or broken Texture Mapping zone reached wall geometry preparation.");

        execution_stage = "exterior-wall eligibility";
        // Keep native repairs and a protected top layer at their source geometry.
        if (layerm->native_slices_repaired ||
            (texture_zone->sidewall_options.protect_top_visible_walls &&
             this->upper_layer == nullptr)) {
            layerm->perimeter_path_modulation_v2_applied = true;
            continue;
        }

        const Flow external_perimeter_flow = texture_mapping_external_perimeter_flow(*layerm);
        TextureMappingProtection protection;
        protection.small_perimeter_threshold_mm =
            std::max(2.0, 5.0 * static_cast<double>(external_perimeter_flow.width()));
        if (texture_zone->sidewall_options.protect_small_perimeters &&
            texture_mapping_all_boundaries_are_small(
                layerm->slices, protection.small_perimeter_threshold_mm)) {
            layerm->perimeter_path_modulation_v2_applied = true;
            continue;
        }

        const double exterior_probe_mm = std::clamp(
            0.05 * double(texture_zone->sidewall_options.sampling_resolution_mm),
            0.001, 0.01);
        const TextureMappingLayerExteriorFilter *exterior_filter =
            &resolve_layer_exterior_filter();
        const TextureMappingProtectionDecision region_eligibility =
            exterior_filter->classify_region(layerm->slices,
                                              exterior_probe_mm);
        if (region_eligibility == TextureMappingProtectionDecision::Invalid)
            throw SlicingError(
                "Texture Mapping could not classify a region boundary against the layer exterior.");
        if (region_eligibility == TextureMappingProtectionDecision::Protect) {
            // An all-internal modifier/process region has no printable model
            // sidewall. Do not even construct its surface sampler.
            layerm->perimeter_path_modulation_v2_applied = true;
            continue;
        }
        protection.predicate =
            [exterior_filter, exterior_probe_mm]
            (const TextureMappingSurfaceSample &sample) {
                return exterior_filter->classify_sample(sample,
                                                        exterior_probe_mm);
            };

        ExPolygons top_visible_mask;
        if (texture_zone->sidewall_options.protect_top_visible_walls) {
            const ExPolygons current = to_expolygons(layerm->slices.surfaces);
            // Match LineWidth's original external-wall centerline coverage.
            // A shrinking upper slice may expose the model edge while still
            // covering this centerline, so a thin terrace must keep mapping.
            protection.top_visible_wall_centerline_offset_mm =
                0.5 * double(external_perimeter_flow.width());
            // The upper layer may already be texture-modulated by this prepass.
            // Only the original model can define a top-facing surface: using
            // its modulated outline would suppress the next layer's color
            // wherever the image itself caused an inset on the upper layer.
            // Adjacent slices are simplified independently (0.0025 mm in
            // slice_volumes_inner). Their chord differences are not top faces.
            // Account for both simplification budgets and integer clipping
            // before classifying a boundary as an exposed ledge.
            const double comparison_tolerance_scaled = ClipperSafetyOffset +
                (print_config.resolution.value <= 0.001 ? 0.0 : scale_(2.0 * 0.0025));
            top_visible_mask = diff_ex(current, offset_ex(
                resolve_upper_unmodulated_slices(), float(comparison_tolerance_scaled)));
            // Boolean clipping may leave zero-area fragments with valid winding.
            // Keep all other results for the strict protection-mask validation.
            top_visible_mask.erase(std::remove_if(top_visible_mask.begin(), top_visible_mask.end(),
                [](const ExPolygon &mask) { return mask.is_valid() && mask.area() == 0.0; }),
                top_visible_mask.end());
            protection.top_visible_wall_mask = &top_visible_mask;
        }

        execution_stage = "thin-region support inheritance";
        ExPolygons inherited_thin_material;
        if (this->upper_layer != nullptr) {
            for (const LayerRegion *upper_region : this->upper_layer->regions()) {
                if (upper_region == nullptr || !upper_region->perimeter_path_modulation_v2_applied ||
                    upper_region->region().config().wall_filament.value != static_cast<int>(texture_runtime_id))
                    continue;
                const ExPolygons &retained = upper_region->perimeter_path_modulation_v2_recovered_material;
                inherited_thin_material.insert(inherited_thin_material.end(), retained.begin(), retained.end());
            }
            if (!inherited_thin_material.empty()) {
                inherited_thin_material = intersection_ex(union_ex(inherited_thin_material),
                                                          to_expolygons(layerm->slices.surfaces));
                // Unchanged source geometry already supports this footprint.
                // Only material actually added to a modulated candidate may
                // create a support obligation for the following layer.
            }
        }

        execution_stage = "physical component routing";
        const unsigned int texture_physical_id =
            texture_mapping_physical_component(texture_manager,
                                               texture_runtime_id,
                                               this->id(),
                                               print_config);
        execution_stage = "surface sampler construction";
        TextureMappingSurfaceSamplerOptions sampler_options;
        sampler_options.sampling_resolution_mm = texture_zone->sidewall_options.sampling_resolution_mm;
        sampler_options.line_width_mm = external_perimeter_flow.width();
        TextureMappingSurfaceSampler sampler(*print_object, *layerm, sampler_options, resolver_cache);
        execution_stage = "surface sampler readiness";
        if (!sampler.ready()) {
            const char *failure = "unknown failure";
            switch (sampler.status()) {
            case TextureMappingSurfaceSamplerStatus::Ready:
                failure = "unexpected ready state";
                break;
            case TextureMappingSurfaceSamplerStatus::InvalidArguments:
                failure = "invalid sampling arguments";
                break;
            case TextureMappingSurfaceSamplerStatus::LayerObjectMismatch:
                failure = "layer/object mismatch";
                break;
            case TextureMappingSurfaceSamplerStatus::NoModelObject:
                failure = "missing model object";
                break;
            case TextureMappingSurfaceSamplerStatus::NoPrintObjectRegions:
                failure = "missing print-object region ownership";
                break;
            case TextureMappingSurfaceSamplerStatus::NoLayerRange:
                failure = "no region ownership range covers this layer";
                break;
            case TextureMappingSurfaceSamplerStatus::InvalidRegionOwnership:
                failure = "invalid or cyclic region ownership";
                break;
            case TextureMappingSurfaceSamplerStatus::NoRegionSurfaceSource:
                failure = "the layer region has no model-part surface source";
                break;
            case TextureMappingSurfaceSamplerStatus::NoActiveSurfaceColor:
                failure = "no active surface-color source";
                break;
            case TextureMappingSurfaceSamplerStatus::InvalidSurfaceSource:
                failure = "surface-color source is invalid for the mesh";
                break;
            case TextureMappingSurfaceSamplerStatus::UnsupportedSurfaceSource:
                failure = "surface-color source is unsupported";
                break;
            case TextureMappingSurfaceSamplerStatus::NoLayerIntersection:
                failure = "surface-color mesh has no intersection with this layer";
                break;
            case TextureMappingSurfaceSamplerStatus::ResourceLimitExceeded:
                failure = "surface sampling resource limit exceeded";
                break;
            }
            throw SlicingError(std::string("Texture Mapping surface sampler is not ready: ") +
                               failure + ".");
        }

        execution_stage = "solver and TD context construction";
        TextureMappingOffsetContext context;
        context.throw_if_canceled = [&print] {
            if (print.canceled())
                throw CanceledException();
        };
        context.mode = TextureMappingSidewallExecutionMode::PerimeterPathV2;
        context.sidewall_options = texture_zone->sidewall_options;
        context.solver_options = texture_zone->solver_options;
        context.component_colors = texture_mapping_component_colors(*texture_zone, print_config);
        context.candidate_set_cache = candidate_set_cache;
        const auto active = std::find(texture_zone->component_ids.begin(),
                                      texture_zone->component_ids.end(),
                                      texture_physical_id);
        if (active == texture_zone->component_ids.end())
            throw SlicingError("Texture Mapping resolved a component outside its zone definition.");
        context.active_component_index = static_cast<size_t>(
            std::distance(texture_zone->component_ids.begin(), active));
        if (texture_zone->sidewall_options.td_calibration_mode ==
                TextureMappingTDCalibrationMode::Neighbor &&
            this->lower_layer != nullptr) {
            const bool lower_layer_uses_same_zone = std::any_of(
                this->lower_layer->regions().begin(),
                this->lower_layer->regions().end(),
                [texture_runtime_id](const LayerRegion *candidate) {
                    return candidate != nullptr && !candidate->slices.empty() &&
                           candidate->region().config().wall_filament.value ==
                               static_cast<int>(texture_runtime_id);
                });
            if (lower_layer_uses_same_zone) {
                const std::optional<unsigned int> previous_physical_id =
                    texture_manager.resolve_zone_component(
                        texture_runtime_id,
                        static_cast<int>(this->lower_layer->id()));
                if (!previous_physical_id || *previous_physical_id == 0)
                    throw SlicingError(
                        "Texture Mapping could not resolve the previous printed layer's physical component for Neighbor TD.");
                const auto previous = std::find(
                    texture_zone->component_ids.begin(),
                    texture_zone->component_ids.end(),
                    *previous_physical_id);
                if (previous == texture_zone->component_ids.end())
                    throw SlicingError(
                        "Texture Mapping resolved the previous printed layer's component outside its zone definition.");
                context.previous_component_index = static_cast<size_t>(
                    std::distance(texture_zone->component_ids.begin(), previous));
            }
        }
        context.layer_index = this->id();
        context.base_outer_width_mm = external_perimeter_flow.width();
        context.layer_height_mm = this->height;
        const auto parameters = texture_mapping_process_parameters(
            print_config, texture_zone->sidewall_options.modulation_mode,
            &print_object->model_object()->config.get());
        context.global_strength = parameters.strength_percent / 100.0;
        context.maximum_outer_width_mm = parameters.maximum_outer_width_mm;
        context.minimum_outer_width_mm = parameters.minimum_outer_width_mm;
        // Preserve narrow source features using this layer's actual external
        // flow, including first-layer overrides, rather than a nominal width.
        context.printable_guard_distance_mm =
            0.5 * double(external_perimeter_flow.width()) + 0.0001;
        context.inherited_thin_recovery = inherited_thin_material.empty() ? nullptr : &inherited_thin_material;
        if (texture_zone->solver_options.dithering_enabled) {
            TextureMappingOrderedBayerOptions bayer;
            bayer.cell_size_mm =
                double(texture_zone->sidewall_options.sampling_resolution_mm) *
                (texture_zone->sidewall_options.high_resolution_sampling ? 0.5 : 1.0);
            const BoundingBox object_bbox = print_object->bounding_box();
            bayer.origin_x_mm = unscale<double>(object_bbox.min.x());
            bayer.origin_y_mm = unscale<double>(object_bbox.min.y());
            bayer.advance_y_with_layer = false;
            context.ordered_bayer = bayer;
        }

        TextureMappingRgbSampler sampled_rgb = sampler.rgb_sampler();
        const TextureMappingRgbSampler cancelable_rgb_sampler =
            [&print, sampled_rgb = std::move(sampled_rgb), query_count = size_t(0)]
            (const TextureMappingSurfaceSample &sample) mutable {
                if ((query_count++ & size_t(0x3f)) == 0 && print.canceled())
                    throw CanceledException();
                return sampled_rgb(sample);
            };

        // Protection masks were prepared before sampler construction.

        execution_stage = "wall geometry modulation";
        TextureMappingSurfaceCollectionResult mapped = texture_mapping_modulate_surfaces_perimeter_path_v2(
            layerm->slices, context, cancelable_rgb_sampler, protection);
        if (print.canceled())
            throw CanceledException();
        execution_stage = "modulated geometry validation";
        const TextureMappingGeometryReport &report = mapped.report;
        const size_t source_surface_count = layerm->slices.surfaces.size();
        const bool report_counts_fit =
            report.modulated_surface_count <= report.input_surface_count &&
            report.unchanged_surface_count <=
                report.input_surface_count - report.modulated_surface_count &&
            report.fallback_surface_count <=
                report.input_surface_count - report.modulated_surface_count -
                    report.unchanged_surface_count;
        const size_t accounted_surface_count = report_counts_fit ?
            report.modulated_surface_count + report.unchanged_surface_count +
                report.fallback_surface_count : 0;
        const bool complete_output = report_counts_fit &&
            report.input_surface_count == source_surface_count &&
            accounted_surface_count == source_surface_count &&
            mapped.surfaces.surfaces.size() >= source_surface_count;
        const bool printable_output = complete_output &&
            std::all_of(mapped.surfaces.surfaces.begin(),
                        mapped.surfaces.surfaces.end(),
                        [](const Surface &surface) {
                            const double surface_area = surface.area();
                            return !surface.empty() && surface.expolygon.is_valid() &&
                                   std::isfinite(surface_area) &&
                                   std::abs(surface_area) > 0.0;
                        });
        if (!printable_output)
            throw SlicingError(
                "Texture Mapping sidewall modulation returned incomplete or unprintable geometry.");

        if (report.used_fallback() && report.outcome != TextureMappingGeometryOutcome::GeometryRejected)
            throw SlicingError(
                "Texture Mapping sidewall modulation attempted a non-geometric fallback.");

        // Validated local recovery is expected for narrow features and stays
        // silent. Sampling, configuration and solver errors still propagate.
        layerm->slices = std::move(mapped.surfaces);
        layerm->raw_slices = to_expolygons(layerm->slices.surfaces);
        layerm->perimeter_path_modulation_v2_recovered_material = std::move(mapped.thin_recovery_material);
        layerm->perimeter_path_modulation_v2_applied = true;
        } catch (const CanceledException &) {
            throw;
        } catch (const std::bad_alloc &) {
            throw;
        } catch (const SlicingError &error) {
            throw SlicingError(diagnostic_prefix +
                               ", stage=" + execution_stage +
                               "; " + error.what());
        } catch (const std::exception &error) {
            throw SlicingError(diagnostic_prefix +
                               ", stage=" + execution_stage +
                               "; unexpected exception: " + error.what());
        } catch (...) {
            throw SlicingError(diagnostic_prefix +
                               ", stage=" + execution_stage +
                               "; unknown exception.");
        }
    }

    this->make_slices();
    this->lslices_bboxes.clear();
    this->lslices_bboxes.reserve(this->lslices.size());
    for (const ExPolygon &expoly : this->lslices)
        this->lslices_bboxes.emplace_back(get_extents(expoly));
}

void LayerRegion::make_perimeters(const SurfaceCollection &slices, const LayerRegionPtrs &compatible_regions, SurfaceCollection* fill_surfaces, ExPolygons* fill_no_overlap, std::vector<LoopNode> &loop_nodes, double extrusion_height, const Layer *lower_layer_override)
{
    this->perimeters.clear();
    this->thin_fills.clear();
    this->single_wall_top_regions.clear();

    const PrintObject       &print_object  = *this->layer()->object();
    const Print             &print         = *print_object.print();
    const PrintConfig       &print_config  = print.config();
    PrintRegionConfig        region_config = this->region().config();
    if (has_nozzle_type_parameters(print_config) &&
        multi_nozzle_diameter_mode_enabled(print_config) && !print.uses_per_object_vase_layering()) {
        const double diameter = get_physical_nozzle_diameter(print_config, region_config.wall_filament.value - 1);
        region_config.wall_loops.value = multi_nozzle_wall_loops(print_config, diameter, region_config.wall_loops.value);
    }
    const double height = extrusion_height > 0. ? extrusion_height : this->layer()->height;
    const PrintObjectConfig &object_config = print_object.config();
    const Flow               external_perimeter_flow = extrusion_height > 0. ? this->flow(frExternalPerimeter, height) :
                                               texture_mapping_external_perimeter_flow(*this);

    // Geometry sampling remains gated by wall_loops in the reverse V2 prepass.
    // Physical routing is independent: a zero-wall Texture region may still
    // generate infill, and every body path must use this layer's component.
    const unsigned int texture_runtime_id = region_config.wall_filament.value > 0 ?
        static_cast<unsigned int>(region_config.wall_filament.value) : 0u;
    const TextureMappingManager &texture_manager = print.texture_mapping_manager();
    const TextureMappingZone *texture_zone =
        texture_manager.zone_from_runtime_id(texture_runtime_id);
    std::optional<unsigned int> texture_physical_id;
    if (texture_zone != nullptr) {
        if (!texture_zone->ready_for_assignment())
            throw SlicingError("A disabled or broken Texture Mapping zone reached perimeter generation.");
        texture_physical_id = texture_mapping_physical_component(
            texture_manager, texture_runtime_id, this->layer()->id(), print_config);
    }

    // This needs to be in sync with PrintObject::_slice() slicing_mode_normal_below_layer!
    bool spiral_mode = print_config.spiral_mode &&
        //FIXME account for raft layers.
        (this->layer()->id() >= size_t(region_config.bottom_shell_layers.value) &&
         this->layer()->print_z >= region_config.bottom_shell_thickness - EPSILON);

    const auto process_slices = [&](const SurfaceCollection &source_slices, const Flow &external_flow,
                                    ExtrusionEntityCollection &perimeters, ExtrusionEntityCollection &thin_fills,
                                    SurfaceCollection *output_fill_surfaces, ExPolygons *output_fill_no_overlap) {
        PerimeterGenerator g(
            // input:
            &source_slices,
            &compatible_regions,
            height,
            this->layer()->slice_z,
            this->flow(frPerimeter, height),
            &region_config,
            &object_config,
            &print_config,
            spiral_mode,

            // output:
            &perimeters,
            &thin_fills,
            output_fill_surfaces,
            //BBS
            output_fill_no_overlap,
            &loop_nodes
        );

    const Layer *lower_layer = lower_layer_override == nullptr ? this->layer()->lower_layer : lower_layer_override;
    if (lower_layer != nullptr)
        // Cummulative sum of polygons over all the regions.
        g.lower_slices = &lower_layer->lslices;
        if (this->layer()->upper_layer != NULL)
            g.upper_slices = &this->layer()->upper_layer->lslices;

        if (region_config.only_one_wall_top) {
            const MixedFilament* recipe = print.mixed_filament_manager().mixed_filament_from_id(
                region_config.wall_filament.value, print_config.filament_diameter.size());
            if (recipe != nullptr && recipe->has_inner_wall_overrides())
                g.single_wall_top_regions = &this->single_wall_top_regions;
        }

        g.layer_id              = (int)this->layer()->id();
        g.ext_perimeter_flow    = external_flow;
        g.overhang_flow         = this->bridging_flow(frPerimeter, object_config.thick_bridges);
        g.solid_infill_flow     = this->flow(frSolidInfill, height);

        if (this->layer()->object()->config().wall_generator.value == PerimeterGeneratorType::Arachne && !spiral_mode)
            g.process_arachne();
        else
            g.process_classic();
    };

    const Flow nominal_external_flow = this->flow(frExternalPerimeter, height);
    SurfaceCollection mapping_surfaces, narrow_surfaces;
    if (!spiral_mode && texture_zone != nullptr &&
        texture_zone->sidewall_options.modulation_mode == TextureMappingModulationMode::PerimeterPathV2 &&
        external_perimeter_flow.width() > nominal_external_flow.width() + 0.0001f) {
        // Local recovery retains the source material; it does not make a narrow
        // island wide enough for Wmax. Return such islands to the ordinary wall
        // generator at nominal flow, keeping neighboring Mapping islands wide.
        for (const Surface &surface : slices.surfaces) {
            if (offset_ex(surface.expolygon, -0.5f * external_perimeter_flow.scaled_width()).empty())
                narrow_surfaces.surfaces.push_back(surface);
            else
                mapping_surfaces.surfaces.push_back(surface);
        }
    }
    if (narrow_surfaces.empty() || mapping_surfaces.empty()) {
        const bool use_nominal_flow = !narrow_surfaces.empty();
        process_slices(use_nominal_flow ? narrow_surfaces : slices,
                       use_nominal_flow ? nominal_external_flow : external_perimeter_flow,
                       this->perimeters, this->thin_fills, fill_surfaces, fill_no_overlap);
    } else {
        const auto append_group = [&](const SurfaceCollection &group, const Flow &flow) {
            // Extra-perimeter processing may rewrite all passed fill surfaces.
            // Isolate each group until native generation has finished.
            ExtrusionEntityCollection group_perimeters, group_thin_fills;
            SurfaceCollection group_fills;
            ExPolygons group_fill_no_overlap;
            process_slices(group, flow, group_perimeters, group_thin_fills,
                           &group_fills, &group_fill_no_overlap);
            this->perimeters.append(std::move(group_perimeters.entities));
            this->thin_fills.append(std::move(group_thin_fills.entities));
            fill_surfaces->append(std::move(group_fills));
            if (fill_no_overlap != nullptr)
                append(*fill_no_overlap, std::move(group_fill_no_overlap));
        };
        append_group(mapping_surfaces, external_perimeter_flow);
        append_group(narrow_surfaces, nominal_external_flow);
    }

    const size_t num_physical_filaments = print_config.filament_diameter.size();
    const MixedFilamentManager &mixed_mgr = this->layer()->object()->print()->mixed_filament_manager();
    const unsigned int configured_wall = region_config.wall_filament.value;
    const size_t inner_wall_count = region_config.wall_loops.value > 1 ?
                                    size_t(region_config.wall_loops.value - 1) : 0;
    bool has_per_wall_override = false;
    for (size_t inner_idx = 0; inner_idx < inner_wall_count; ++inner_idx) {
        if (mixed_mgr.resolve_inner_wall_filament(configured_wall, num_physical_filaments, inner_idx) != configured_wall) {
            has_per_wall_override = true;
            break;
        }
    }
    if (has_per_wall_override)
        split_perimeters_for_inner_wall_filaments(this->perimeters);

    if (texture_physical_id) {
        const int physical_tool_0based = static_cast<int>(*texture_physical_id - 1);
        // Compatible regions share one generated perimeter tree, but each keeps
        // its own fill tree. Preserve the resolved layer tool on every region
        // root so later fill generation can enforce the same component.
        for (LayerRegion *compatible_region : compatible_regions) {
            set_texture_mapping_physical_tool(
                compatible_region->perimeters, physical_tool_0based);
            set_texture_mapping_physical_tool(
                compatible_region->thin_fills, physical_tool_0based);
        }
    }
}

#if 1

// Extract surfaces of given type from surfaces, extract fill (layer) thickness of one of the surfaces.
static ExPolygons fill_surfaces_extract_expolygons(Surfaces &surfaces, std::initializer_list<SurfaceType> surface_types, double &thickness)
{
    size_t cnt = 0;
    for (const Surface &surface : surfaces)
        if (std::find(surface_types.begin(), surface_types.end(), surface.surface_type) != surface_types.end()) {
            ++cnt;
            thickness = surface.thickness;
        }
    if (cnt == 0)
        return {};

    ExPolygons out;
    out.reserve(cnt);
    for (Surface &surface : surfaces)
        if (std::find(surface_types.begin(), surface_types.end(), surface.surface_type) != surface_types.end())
            out.emplace_back(std::move(surface.expolygon));
    return out;
}

struct ExpansionZone
{
    ExPolygons                           expolygons;
    Algorithm::RegionExpansionParameters parameters;
    bool                                 expanded_into = false;
};

// Cache for detecting bridge orientation and merging regions with overlapping expansions.
struct Bridge_ {
    ExPolygon expolygon;
    uint32_t group_id;
    std::vector<Algorithm::RegionExpansionEx>::const_iterator bridge_expansion_begin;
    std::optional<double> angle{std::nullopt};
};

// Group the bridge surfaces by overlaps.
uint32_t group_id(std::vector<Bridge_> &bridges, uint32_t src_id) {
    uint32_t group_id = bridges[src_id].group_id;
    while (group_id != src_id) {
        src_id = group_id;
        group_id = bridges[src_id].group_id;
    }
    bridges[src_id].group_id = group_id;
    return group_id;
};

std::vector<Bridge_> get_grouped_bridges(
    ExPolygons&& bridge_expolygons,
    const std::vector<Algorithm::RegionExpansionEx>& bridge_expansions
) {
    using namespace Algorithm;

    std::vector<Bridge_> result;
    {
        result.reserve(bridge_expansions.size());
        uint32_t group_id = 0;
        using std::move_iterator;
        for (ExPolygon& expolygon : bridge_expolygons)
            result.push_back({ std::move(expolygon), group_id ++, bridge_expansions.end() });
    }


    // Detect overlaps of bridge anchors inside their respective shell regions.
    // bridge_expansions are sorted by boundary id and source id.
    for (auto expansion_iterator = bridge_expansions.begin(); expansion_iterator != bridge_expansions.end();) {
		auto boundary_region_begin = expansion_iterator;
		auto boundary_region_end = std::find_if(
			next(expansion_iterator),
			bridge_expansions.end(),
			[&](const RegionExpansionEx& expansion) {
				return expansion.boundary_id != expansion_iterator->boundary_id;
			}
		);

		// Cache of bboxes per expansion boundary.
		std::vector<BoundingBox> bounding_boxes;
		bounding_boxes.reserve(std::distance(boundary_region_begin, boundary_region_end));
		std::transform(
			boundary_region_begin,
			boundary_region_end,
			std::back_inserter(bounding_boxes),
			[](const RegionExpansionEx& expansion) {
				return get_extents(expansion.expolygon.contour);
			}
		);

		// For each bridge anchor of the current source:
		for (; expansion_iterator != boundary_region_end; ++expansion_iterator) {
			auto candidate_iterator = std::next(expansion_iterator);
			for (; candidate_iterator != boundary_region_end; ++candidate_iterator) {
				const BoundingBox& current_bounding_box{
					bounding_boxes[expansion_iterator - boundary_region_begin]
				};
				const BoundingBox& candidate_bounding_box{
					bounding_boxes[candidate_iterator - boundary_region_begin]
				};
				if (
					expansion_iterator->src_id != candidate_iterator->src_id
					&& current_bounding_box.overlap(candidate_bounding_box)
					// One may ignore holes, they are irrelevant for intersection test.
					&& !intersection(expansion_iterator->expolygon.contour, candidate_iterator->expolygon.contour).empty()
					) {
					// The two bridge regions intersect. Give them the same (lower) group id.
					uint32_t id = group_id(result, expansion_iterator->src_id);
					uint32_t id2 = group_id(result, candidate_iterator->src_id);
					if (id < id2)
						result[id2].group_id = id;
					else
						result[id].group_id = id2;
				}
			}
		}
	}
	return result;
}

void detect_bridge_directions(
	const Algorithm::WaveSeeds& bridge_anchors,
	std::vector<Bridge_>& bridges,
	const std::vector<ExpansionZone>& expansion_zones
) {
	if (expansion_zones.empty()) {
		throw std::runtime_error("At least one expansion zone must exist!");
	}
	auto it_bridge_anchor = bridge_anchors.begin();
	for (uint32_t bridge_id = 0; bridge_id < uint32_t(bridges.size()); ++bridge_id) {
		Bridge_& bridge = bridges[bridge_id];
		Polygons anchor_areas;
		int32_t last_anchor_id = -1;
		for (; it_bridge_anchor != bridge_anchors.end() && it_bridge_anchor->src == bridge_id; ++it_bridge_anchor) {
			if (last_anchor_id != int(it_bridge_anchor->boundary)) {
				last_anchor_id = int(it_bridge_anchor->boundary);

				unsigned start_index{};
				unsigned end_index{};
				for (const ExpansionZone& expansion_zone : expansion_zones) {
					end_index += expansion_zone.expolygons.size();
					if (last_anchor_id < static_cast<int64_t>(end_index)) {
						append(anchor_areas, to_polygons(expansion_zone.expolygons[last_anchor_id - start_index]));
						break;
					}
					start_index += expansion_zone.expolygons.size();
				}
			}
		}
		Lines lines{ to_lines(diff_pl(to_polylines(bridge.expolygon), expand(anchor_areas, float(SCALED_EPSILON)))) };
		auto [bridging_dir, unsupported_dist] = detect_bridging_direction(lines, to_polygons(bridge.expolygon));
		bridge.angle = M_PI + std::atan2(bridging_dir.y(), bridging_dir.x());

		if constexpr (false) {
			coordf_t    stroke_width = scale_(0.06);
			BoundingBox bbox = get_extents(anchor_areas);
			bbox.merge(get_extents(bridge.expolygon));
			bbox.offset(scale_(1.));
			::Slic3r::SVG
				svg(debug_out_path(("bridge" + std::to_string(*bridge.angle) + "_" /* + std::to_string(this->layer()->bottom_z())*/).c_str()),
					bbox);
			svg.draw(bridge.expolygon, "cyan");
			svg.draw(lines, "green", stroke_width);
			svg.draw(anchor_areas, "red");
		}
	}
}

Surfaces merge_bridges(
	std::vector<Bridge_>& bridges,
	const std::vector<Algorithm::RegionExpansionEx>& bridge_expansions,
	const float closing_radius
) {
	for (auto it = bridge_expansions.begin(); it != bridge_expansions.end(); ) {
		bridges[it->src_id].bridge_expansion_begin = it;
		uint32_t src_id = it->src_id;
		for (++it; it != bridge_expansions.end() && it->src_id == src_id; ++it);
	}

	Surfaces result;
	for (uint32_t bridge_id = 0; bridge_id < uint32_t(bridges.size()); ++bridge_id) {
		if (group_id(bridges, bridge_id) == bridge_id) {
			// Head of the group.
			Polygons acc;
			for (uint32_t bridge_id2 = bridge_id; bridge_id2 < uint32_t(bridges.size()); ++bridge_id2)
				if (group_id(bridges, bridge_id2) == bridge_id) {
					append(acc, to_polygons(std::move(bridges[bridge_id2].expolygon)));
					auto it_bridge_expansion = bridges[bridge_id2].bridge_expansion_begin;
					assert(it_bridge_expansion == bridge_expansions.end() || it_bridge_expansion->src_id == bridge_id2);
					for (; it_bridge_expansion != bridge_expansions.end() && it_bridge_expansion->src_id == bridge_id2; ++it_bridge_expansion)
						append(acc, to_polygons(it_bridge_expansion->expolygon));
				}
			//FIXME try to be smart and pick the best bridging angle for all?
			if (!bridges[bridge_id].angle) {
				assert(false && "Bridge angle must be pre-calculated!");
			}
			Surface templ{ stBottomBridge, {} };
			templ.bridge_angle = bridges[bridge_id].angle ? *bridges[bridge_id].angle : -1;
			//NOTE: The current regularization of the shells can create small unasigned regions in the object (E.G. benchy)
			// without the following closing operation, those regions will stay unfilled and cause small holes in the expanded surface.
			// look for narrow_ensure_vertical_wall_thickness_region_radius filter.
			ExPolygons final = closing_ex(acc, closing_radius);
			// without safety offset, artifacts are generated (GH #2494)
			// union_safety_offset_ex(acc)
			for (ExPolygon& ex : final)
				result.emplace_back(templ, std::move(ex));
		}
	}
	return result;
}

struct ExpansionResult {
	Algorithm::WaveSeeds anchors;
	std::vector<Algorithm::RegionExpansionEx> expansions;
};

ExpansionResult expand_expolygons(
	const ExPolygons& expolygons,
	std::vector<ExpansionZone>& expansion_zones
) {
	using namespace Algorithm;
	WaveSeeds bridge_anchors;
	std::vector<RegionExpansionEx> bridge_expansions;

	unsigned processed_bridges_count = 0;
	for (ExpansionZone& expansion_zone : expansion_zones) {
		WaveSeeds seeds{ wave_seeds(
			expolygons,
			expansion_zone.expolygons,
			expansion_zone.parameters.tiny_expansion,
			true
		) };
		std::vector<RegionExpansionEx> expansions{ propagate_waves_ex(
			seeds,
			expansion_zone.expolygons,
			expansion_zone.parameters
		) };

		for (WaveSeed& seed : seeds)
			seed.boundary += processed_bridges_count;
		for (RegionExpansionEx& expansion : expansions)
			expansion.boundary_id += processed_bridges_count;

		expansion_zone.expanded_into = !expansions.empty();

		append(bridge_anchors, std::move(seeds));
		append(bridge_expansions, std::move(expansions));

		processed_bridges_count += expansion_zone.expolygons.size();
	}
	return { bridge_anchors, bridge_expansions };
}

// Extract bridging surfaces from "surfaces", expand them into "shells" using expansion_params,
// detect bridges.
// Trim "shells" by the expanded bridges.
Surfaces expand_bridges_detect_orientations(
	Surfaces& surfaces,
	std::vector<ExpansionZone>& expansion_zones,
	const float closing_radius
)
{
	using namespace Slic3r::Algorithm;

	double thickness;
	ExPolygons bridge_expolygons = fill_surfaces_extract_expolygons(surfaces, { stBottomBridge }, thickness);
	if (bridge_expolygons.empty())
		return {};

	// Calculate bridge anchors and their expansions in their respective shell region.
	ExpansionResult expansion_result{ expand_expolygons(
		bridge_expolygons,
		expansion_zones
	) };

	std::vector<Bridge_> bridges{ get_grouped_bridges(
		std::move(bridge_expolygons),
		expansion_result.expansions
	) };
	bridge_expolygons.clear();

	std::sort(expansion_result.anchors.begin(), expansion_result.anchors.end(), Algorithm::lower_by_src_and_boundary);
	detect_bridge_directions(expansion_result.anchors, bridges, expansion_zones);

	// Merge the groups with the same group id, produce surfaces by merging source overhangs with their newly expanded anchors.
	std::sort(expansion_result.expansions.begin(), expansion_result.expansions.end(), [](auto& l, auto& r) {
		return l.src_id < r.src_id || (l.src_id == r.src_id && l.boundary_id < r.boundary_id);
		});
	Surfaces out{ merge_bridges(bridges, expansion_result.expansions, closing_radius) };

	// Clip by the expanded bridges.
	for (ExpansionZone& expansion_zone : expansion_zones)
		if (expansion_zone.expanded_into)
			expansion_zone.expolygons = diff_ex(expansion_zone.expolygons, out);
	return out;
}

// Extract bridging surfaces from "surfaces", expand them into "shells" using expansion_params.
// Trim "shells" by the expanded bridges.
Surfaces expand_merge_surfaces(
	Surfaces& surfaces,
	SurfaceType surface_type,
	std::vector<ExpansionZone>& expansion_zones,
	const float closing_radius,
	const double bridge_angle = -1
)
{
	using namespace Slic3r::Algorithm;

	double thickness;
	ExPolygons src = fill_surfaces_extract_expolygons(surfaces, { surface_type }, thickness);
	if (src.empty())
		return {};

	unsigned processed_expolygons_count = 0;
	std::vector<RegionExpansion> expansions;
	for (ExpansionZone& expansion_zone : expansion_zones) {
		std::vector<RegionExpansion> zone_expansions = propagate_waves(src, expansion_zone.expolygons, expansion_zone.parameters);
		expansion_zone.expanded_into = !zone_expansions.empty();

		for (RegionExpansion& expansion : zone_expansions)
			expansion.boundary_id += processed_expolygons_count;

		processed_expolygons_count += expansion_zone.expolygons.size();
		append(expansions, std::move(zone_expansions));
	}

	std::vector<ExPolygon> expanded = merge_expansions_into_expolygons(std::move(src), std::move(expansions));
	//NOTE: The current regularization of the shells can create small unasigned regions in the object (E.G. benchy)
	// without the following closing operation, those regions will stay unfilled and cause small holes in the expanded surface.
	// look for narrow_ensure_vertical_wall_thickness_region_radius filter.
	expanded = closing_ex(expanded, closing_radius);
	// Trim the zones by the expanded expolygons.
	for (ExpansionZone& expansion_zone : expansion_zones)
		if (expansion_zone.expanded_into)
			expansion_zone.expolygons = diff_ex(expansion_zone.expolygons, expanded);

	Surface templ{ surface_type, {} };
	templ.bridge_angle = bridge_angle;
	Surfaces out;
	out.reserve(expanded.size());
	for (auto& expoly : expanded)
		out.emplace_back(templ, std::move(expoly));
	return out;
}

void LayerRegion::process_external_surfaces(const Layer *lower_layer, const Polygons *lower_layer_covered)
{
    using namespace Slic3r::Algorithm;

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    export_region_fill_surfaces_to_svg_debug("4_process_external_surfaces-initial");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

    const double infill_density = this->region().config().sparse_infill_density.value;
    float        shell_width    = 0;
    float        expansion_min  = 0;
    float        max_margin     = 0;
    float        default_margin = 0;
    if (int num_perimeters = this->region().config().wall_loops; num_perimeters > 0) {
        const Flow external_perimeter_flow = this->flow(frExternalPerimeter);
        const Flow perimeter_flow          = this->flow(frPerimeter);
        shell_width  = 0.5f * external_perimeter_flow.scaled_width() + external_perimeter_flow.scaled_spacing();
        shell_width += perimeter_flow.scaled_spacing() * (num_perimeters - 1);
        expansion_min = perimeter_flow.scaled_spacing();
        max_margin     = shell_width * float(std::sqrt(2.));
        default_margin = max_margin;
        if (std::abs(infill_density - 100.) < EPSILON) {
            // Keep C3's smaller automatic margin for fully solid models. There is no
            // sparse infill to anchor into, so a larger value only reclassifies
            // internal-solid regions as top surfaces (bug 17500).
            default_margin = 0.5f * (external_perimeter_flow.scaled_width() + perimeter_flow.scaled_spacing()) +
                             perimeter_flow.scaled_spacing() * (num_perimeters - 1);
        }
    } else {
        // TODO: Maybe there is better solution when printing with zero perimeters, but this works reasonably well, given the situation
        shell_width   = float(SCALED_EPSILON);
        expansion_min = float(SCALED_EPSILON);
        max_margin = default_margin = float(SCALED_EPSILON);
    }

    float configured_margin = float(scale_(this->region().config().external_infill_margin.get_abs_value(unscaled(max_margin))));
    if (infill_density <= 0.)
        configured_margin = std::min(configured_margin, max_margin);

    // A zero configured value means automatic expansion for top and bottom surfaces,
    // but it still disables the optional internal-solid to sparse-infill expansion.
    const float solid_infill_expansion    = configured_margin;
    const float external_surface_expansion = configured_margin < SCALED_EPSILON ? default_margin : configured_margin;
    const float expansion_top             = external_surface_expansion;
    const float expansion_bottom          = external_surface_expansion;
    const float expansion_bottom_bridge   = max_margin;
    // Expand by waves of expansion_step size (expansion_step is scaled), but with no more steps than max_nr_expansion_steps.
    const float                     expansion_step          = scaled<float>(0.1);
    // Don't take more than max_nr_steps for small expansion_step.
    static constexpr const size_t   max_nr_expansion_steps  = 5;
    // Radius (with added epsilon) to absorb empty regions emering from regularization of ensuring, viz  const float narrow_ensure_vertical_wall_thickness_region_radius = 0.5f * 0.65f * min_perimeter_infill_spacing;
    const float closing_radius = 0.55f * 0.65f * 1.05f * this->flow(frSolidInfill).scaled_spacing();

    // Expand the top / bottom / bridge surfaces into the shell thickness solid infills.
    double     layer_thickness;
    ExPolygons shells = union_ex(fill_surfaces_extract_expolygons(this->fill_surfaces.surfaces, { stInternalSolid }, layer_thickness));
    ExPolygons sparse = union_ex(fill_surfaces_extract_expolygons(this->fill_surfaces.surfaces, {stInternal}, layer_thickness));
    ExPolygons top_expolygons = union_ex(fill_surfaces_extract_expolygons(this->fill_surfaces.surfaces, {stTop}, layer_thickness));
    const auto expansion_params_into_sparse_infill = RegionExpansionParameters::build(expansion_min, expansion_step, max_nr_expansion_steps);
    const auto expansion_params_into_solid_infill  = RegionExpansionParameters::build(expansion_bottom_bridge, expansion_step, max_nr_expansion_steps);

    std::vector<ExpansionZone> expansion_zones{
        ExpansionZone{std::move(shells), expansion_params_into_solid_infill},
        ExpansionZone{std::move(sparse), expansion_params_into_sparse_infill},
        ExpansionZone{std::move(top_expolygons), expansion_params_into_solid_infill},
    };

    SurfaceCollection bridges;
    {
        BOOST_LOG_TRIVIAL(trace) << "Processing external surface, detecting bridges. layer" << this->layer()->print_z;
        const double custom_angle = this->region().config().bridge_angle.value;
        bridges.surfaces = custom_angle > 0 ?
            expand_merge_surfaces(this->fill_surfaces.surfaces, stBottomBridge, expansion_zones, closing_radius, Geometry::deg2rad(custom_angle)) :
            expand_bridges_detect_orientations(this->fill_surfaces.surfaces, expansion_zones, closing_radius);
        BOOST_LOG_TRIVIAL(trace) << "Processing external surface, detecting bridges - done";
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
        {
            static int iRun = 0;
            bridges.export_to_svg(debug_out_path("bridges-after-grouping-%d.svg", iRun++).c_str(), true);
        }
#endif
    }

    this->fill_surfaces.remove_types({stTop});
    {
        Surface top_templ(stTop, {});
        top_templ.thickness = layer_thickness;
        this->fill_surfaces.append(std::move(expansion_zones.back().expolygons), top_templ);
    }

    expansion_zones.pop_back();

    expansion_zones.at(0).parameters = RegionExpansionParameters::build(expansion_bottom, expansion_step, max_nr_expansion_steps);
    expansion_zones.at(1).parameters = RegionExpansionParameters::build(expansion_bottom, expansion_step, max_nr_expansion_steps);
    Surfaces bottoms = expand_merge_surfaces(this->fill_surfaces.surfaces, stBottom, expansion_zones, closing_radius);

    // Preserve C3's explicit "external_infill_margin" behavior for internal
    // solid infill. A value of zero intentionally skips this expansion.
    if (solid_infill_expansion >= SCALED_EPSILON &&
        !expansion_zones[0].expolygons.empty() && !expansion_zones[1].expolygons.empty()) {
        const auto params = RegionExpansionParameters::build(solid_infill_expansion, expansion_step, max_nr_expansion_steps);
        std::vector<RegionExpansion> solid_expansions =
            propagate_waves(expansion_zones[0].expolygons, expansion_zones[1].expolygons, params);
        if (!solid_expansions.empty()) {
            expansion_zones[0].expolygons =
                merge_expansions_into_expolygons(std::move(expansion_zones[0].expolygons), std::move(solid_expansions));
            expansion_zones[0].expolygons = closing_ex(expansion_zones[0].expolygons, closing_radius);
            expansion_zones[1].expolygons = diff_ex(expansion_zones[1].expolygons, expansion_zones[0].expolygons);
        }
    }

    expansion_zones.at(0).parameters = RegionExpansionParameters::build(expansion_top, expansion_step, max_nr_expansion_steps);
    expansion_zones.at(1).parameters = RegionExpansionParameters::build(expansion_top, expansion_step, max_nr_expansion_steps);
    Surfaces tops = expand_merge_surfaces(this->fill_surfaces.surfaces, stTop, expansion_zones, closing_radius);

    // turn too small internal regions into solid regions according to the user setting
    if (!this->layer()->object()->print()->config().spiral_mode && this->region().config().sparse_infill_density.value > 0) {
        // scaling an area requires two calls!
        double min_area = scale_(scale_(this->region().config().minimum_sparse_infill_area.value));
        ExPolygons small_regions{};
        expansion_zones[1].expolygons.erase(std::remove_if(expansion_zones[1].expolygons.begin(), expansion_zones[1].expolygons.end(), [min_area, &small_regions](ExPolygon& ex_polygon) {
            if (ex_polygon.area() <= min_area) {
                small_regions.push_back(ex_polygon);
                return true;
            }
            return false;
        }), expansion_zones[1].expolygons.end());

        if (!small_regions.empty()) {
            expansion_zones[0].expolygons = union_ex(expansion_zones[0].expolygons, small_regions);
        }
    }

//    this->fill_surfaces.remove_types({ stBottomBridge, stBottom, stTop, stInternal, stInternalSolid });
    this->fill_surfaces.clear();
    unsigned zones_expolygons_count = 0;
    for (const ExpansionZone& zone : expansion_zones)
        zones_expolygons_count += zone.expolygons.size();
    reserve_more(this->fill_surfaces.surfaces, zones_expolygons_count + bridges.size() + bottoms.size() + tops.size());
    {
        Surface solid_templ(stInternalSolid, {});
        solid_templ.thickness = layer_thickness;
        this->fill_surfaces.append(std::move(expansion_zones[0].expolygons), solid_templ);
    }
    {
        Surface sparse_templ(stInternal, {});
        sparse_templ.thickness = layer_thickness;
        this->fill_surfaces.append(std::move(expansion_zones[1].expolygons), sparse_templ);
    }
    this->fill_surfaces.append(std::move(bridges.surfaces));
    this->fill_surfaces.append(std::move(bottoms));
    this->fill_surfaces.append(std::move(tops));

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    export_region_fill_surfaces_to_svg_debug("4_process_external_surfaces-final");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
}
#else

//#define EXTERNAL_SURFACES_OFFSET_PARAMETERS ClipperLib::jtMiter, 3.
//#define EXTERNAL_SURFACES_OFFSET_PARAMETERS ClipperLib::jtMiter, 1.5
#define EXTERNAL_SURFACES_OFFSET_PARAMETERS ClipperLib::jtSquare, 0.

void LayerRegion::process_external_surfaces(const Layer *lower_layer, const Polygons *lower_layer_covered)
{
    const double infill_density = this->region().config().sparse_infill_density.value;
    coord_t      max_margin     = 0;
    coord_t      default_margin = 0;
    if (int wall_loops = this->region().config().wall_loops; wall_loops > 0) {
        const Flow  external_perimeter_flow = this->flow(frExternalPerimeter);
        const Flow  perimeter_flow          = this->flow(frPerimeter);
        const float shell_width             = 0.5f * external_perimeter_flow.scaled_width() + external_perimeter_flow.scaled_spacing() +
                                  perimeter_flow.scaled_spacing() * (wall_loops - 1);
        max_margin     = coord_t(shell_width * sqrt(2.));
        default_margin = max_margin;
        if (fabs(infill_density - 100.) < EPSILON) {
            // A fully solid region has no sparse infill to anchor the external surfaces into. Keep the
            // smaller legacy default here to avoid reclassifying large internal-solid areas as top surfaces.
            default_margin = (external_perimeter_flow.scaled_width() + perimeter_flow.scaled_spacing()) / 2 +
                             perimeter_flow.scaled_spacing() * (wall_loops - 1);
        }
    } else {
        max_margin = default_margin = SCALED_EPSILON;
    }
    const bool has_infill = infill_density > 0.;
    //BBS
    auto nozzle_diameter = this->region().nozzle_dmr_avg(this->layer()->object()->print()->config());
    coord_t margin = float(scale_(this->region().config().external_infill_margin.get_abs_value(unscaled(max_margin))));
    coord_t bridge_margin = std::min(float(scale_(BRIDGE_INFILL_MARGIN)), float(scale_(nozzle_diameter * BRIDGE_INFILL_MARGIN / 0.4)));
    // if no infill, reduce the margin for everything to only the perimeter
    if (!has_infill) {
        margin         = std::min(margin, max_margin);
        bridge_margin = std::min(bridge_margin, max_margin);
    }
    coord_t infill_margin = margin;
    if (margin < SCALED_EPSILON) {
        margin = default_margin;
    }

    // BBS
    const PrintObjectConfig& object_config = this->layer()->object()->config();

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    export_region_fill_surfaces_to_svg_debug("3_process_external_surfaces-initial");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

    // 1) Collect bottom and bridge surfaces, each of them grown by a fixed 3mm offset
    // for better anchoring.
    // Bottom surfaces, grown.
    Surfaces                    bottom;
    // Bridge surfaces, initialy not grown.
    Surfaces                    bridges;
    // Top surfaces, grown.
    Surfaces                    top;
    // Internal surfaces, not grown.
    Surfaces                    internal;
    // Areas, where an infill of various types (top, bottom, bottom bride, sparse, void) could be placed.
    Polygons                    fill_boundaries = to_polygons(this->fill_expolygons);
    Polygons  					lower_layer_covered_tmp;

    // Collect top surfaces and internal surfaces.
    // Collect fill_boundaries: If we're slicing with no infill, we can't extend external surfaces over non-existent infill.
    // This loop destroys the surfaces (aliasing this->fill_surfaces.surfaces) by moving into top/internal/fill_boundaries!

    {
        // Voids are sparse infills if infill rate is zero.
        Polygons voids;

        double max_grid_area = -1;
        if (this->layer()->lower_layer != nullptr)
            max_grid_area = this->layer()->lower_layer->get_sparse_infill_max_void_area();
        for (const Surface &surface : this->fill_surfaces.surfaces) {
            if (surface.is_top()) {
                // Collect the top surfaces, inflate them and trim them by the bottom surfaces.
                // This gives the priority to bottom surfaces.
                if (max_grid_area < 0 || surface.expolygon.area() < max_grid_area)
                    surfaces_append(top, offset_ex(surface.expolygon, margin, EXTERNAL_SURFACES_OFFSET_PARAMETERS), surface);
                else
                    //BBS: Don't need to expand too much in this situation. Expand 3mm to eliminate hole and 1mm for contour
                    surfaces_append(top, intersection_ex(offset(surface.expolygon.contour, margin, EXTERNAL_SURFACES_OFFSET_PARAMETERS),
                                                         offset_ex(surface.expolygon, margin, EXTERNAL_SURFACES_OFFSET_PARAMETERS)), surface);
            } else if (surface.surface_type == stBottom || (surface.surface_type == stBottomBridge && lower_layer == nullptr)) {
                // Grown by 3mm.
                surfaces_append(bottom, offset_ex(surface.expolygon, margin, EXTERNAL_SURFACES_OFFSET_PARAMETERS), surface);
            } else if (surface.surface_type == stBottomBridge) {
                if (! surface.empty())
                    bridges.emplace_back(surface);
            }
            if (surface.is_internal()) {
            	assert(surface.surface_type == stInternal || surface.surface_type == stInternalSolid);
//             	if (! has_infill && lower_layer != nullptr)
//             		polygons_append(voids, surface.expolygon);
                if (surface.surface_type == stInternalSolid)
                    surfaces_append(internal,
                                    intersection_ex(offset(surface.expolygon.contour, infill_margin, EXTERNAL_SURFACES_OFFSET_PARAMETERS),
                                                    offset_ex(surface.expolygon, infill_margin, EXTERNAL_SURFACES_OFFSET_PARAMETERS)),
                                    surface);
                else
                    internal.emplace_back(std::move(surface));
            }
        }
        if (! has_infill && lower_layer != nullptr && ! voids.empty()) {
        	// Remove voids from fill_boundaries, that are not supported by the layer below.
            if (lower_layer_covered == nullptr) {
            	lower_layer_covered = &lower_layer_covered_tmp;
            	lower_layer_covered_tmp = to_polygons(lower_layer->lslices);
            }
            if (! lower_layer_covered->empty())
            	voids = diff(voids, *lower_layer_covered);
            fill_boundaries = diff(fill_boundaries, voids);
        }
    }

#if 0
    {
        static int iRun = 0;
        bridges.export_to_svg(debug_out_path("bridges-before-grouping-%d.svg", iRun ++), true);
    }
#endif

    if (bridges.empty())
    {
        fill_boundaries = union_safety_offset(fill_boundaries);
    } else
    {
        // 1) Calculate the inflated bridge regions, each constrained to its island.
        ExPolygons               fill_boundaries_ex = union_safety_offset_ex(fill_boundaries);
        std::vector<Polygons>    bridges_grown;
        std::vector<BoundingBox> bridge_bboxes;

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
        {
            static int iRun = 0;
            SVG svg(debug_out_path("3_process_external_surfaces-fill_regions-%d.svg", iRun ++).c_str(), get_extents(fill_boundaries_ex));
            svg.draw(fill_boundaries_ex);
            svg.draw_outline(fill_boundaries_ex, "black", "blue", scale_(0.05)); 
            svg.Close();
        }

//        export_region_fill_surfaces_to_svg_debug("3_process_external_surfaces-initial");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
 
        {
            // Bridge expolygons, grown, to be tested for intersection with other bridge regions.
            std::vector<BoundingBox> fill_boundaries_ex_bboxes = get_extents_vector(fill_boundaries_ex);
            bridges_grown.reserve(bridges.size());
            bridge_bboxes.reserve(bridges.size());
            for (size_t i = 0; i < bridges.size(); ++ i) {
                // Find the island of this bridge.
                const Point pt = bridges[i].expolygon.contour.points.front();
                int idx_island = -1;
                for (int j = 0; j < int(fill_boundaries_ex.size()); ++ j)
                    if (fill_boundaries_ex_bboxes[j].contains(pt) && 
                        fill_boundaries_ex[j].contains(pt)) {
                        idx_island = j;
                        break;
                    }
                // Grown by 3mm.
                //BBS: eliminate too narrow area to avoid generating bridge on top layer when wall loop is 1
                //Polygons polys = offset(bridges[i].expolygon, bridge_margin, EXTERNAL_SURFACES_OFFSET_PARAMETERS);
                Polygons polys = offset2({ bridges[i].expolygon }, -scale_(nozzle_diameter * 0.1), bridge_margin, EXTERNAL_SURFACES_OFFSET_PARAMETERS);
                if (idx_island == -1) {
				    BOOST_LOG_TRIVIAL(trace) << "Bridge did not fall into the source region!";
                } else {
                    // Found an island, to which this bridge region belongs. Trim it,
                    polys = intersection(polys, fill_boundaries_ex[idx_island]);
                }
                bridge_bboxes.push_back(get_extents(polys));
                bridges_grown.push_back(std::move(polys));
            }
        }

        // 2) Group the bridge surfaces by overlaps.
        std::vector<size_t> bridge_group(bridges.size(), (size_t)-1);
        size_t n_groups = 0; 
        for (size_t i = 0; i < bridges.size(); ++ i) {
            // A grup id for this bridge.
            size_t group_id = (bridge_group[i] == size_t(-1)) ? (n_groups ++) : bridge_group[i];
            bridge_group[i] = group_id;
            // For all possibly overlaping bridges:
            for (size_t j = i + 1; j < bridges.size(); ++ j) {
                if (! bridge_bboxes[i].overlap(bridge_bboxes[j]))
                    continue;
                if (intersection(bridges_grown[i], bridges_grown[j]).empty())
                    continue;
                // The two bridge regions intersect. Give them the same group id.
                if (bridge_group[j] != size_t(-1)) {
                    // The j'th bridge has been merged with some other bridge before.
                    size_t group_id_new = bridge_group[j];
                    for (size_t k = 0; k < j; ++ k)
                        if (bridge_group[k] == group_id)
                            bridge_group[k] = group_id_new;
                    group_id = group_id_new;
                }
                bridge_group[j] = group_id;
            }
        }

        // 3) Merge the groups with the same group id, detect bridges.
        {
			BOOST_LOG_TRIVIAL(trace) << "Processing external surface, detecting bridges. layer" << this->layer()->print_z << ", bridge groups: " << n_groups;
            for (size_t group_id = 0; group_id < n_groups; ++ group_id) {
                size_t n_bridges_merged = 0;
                size_t idx_last = (size_t)-1;
                for (size_t i = 0; i < bridges.size(); ++ i) {
                    if (bridge_group[i] == group_id) {
                        ++ n_bridges_merged;
                        idx_last = i;
                    }
                }
                if (n_bridges_merged == 0)
                    // This group has no regions assigned as these were moved into another group.
                    continue;
                // Collect the initial ungrown regions and the grown polygons.
                ExPolygons  initial;
                Polygons    grown;
                for (size_t i = 0; i < bridges.size(); ++ i) {
                    if (bridge_group[i] != group_id)
                        continue;
                    initial.push_back(std::move(bridges[i].expolygon));
                    polygons_append(grown, bridges_grown[i]);
                }
                // detect bridge direction before merging grown surfaces otherwise adjacent bridges
                // would get merged into a single one while they need different directions
                // also, supply the original expolygon instead of the grown one, because in case
                // of very thin (but still working) anchors, the grown expolygon would go beyond them
                double custom_angle = Geometry::deg2rad(this->region().config().bridge_angle.value);
                if (custom_angle > 0.0) {
                    bridges[idx_last].bridge_angle = custom_angle;
                } else {
                    auto [bridging_dir, unsupported_dist] = detect_bridging_direction(to_polygons(initial), to_polygons(lower_layer->lslices));
                    bridges[idx_last].bridge_angle = PI + std::atan2(bridging_dir.y(), bridging_dir.x());
                }

                /*
                BridgeDetector bd(initial, lower_layer->lslices, this->bridging_flow(frInfill, object_config.thick_bridges).scaled_width());
                #ifdef SLIC3R_DEBUG
                printf("Processing bridge at layer %zu:\n", this->layer()->id());
                #endif
                //BBS: use 0 as custom angle to enable auto detection all the time
                double custom_angle = Geometry::deg2rad(this->region().config().bridge_angle.value);
                if(custom_angle > 0)
                        bridges[idx_last].bridge_angle = custom_angle;
				else if (bd.detect_angle(custom_angle)) {
                    bridges[idx_last].bridge_angle = bd.angle;
                    if (this->layer()->object()->has_support()) {
//                        polygons_append(this->bridged, bd.coverage());
                        append(this->unsupported_bridge_edges, bd.unsupported_edges());
                    }
				} else if (custom_angle > 0) {
					// Bridge was not detected (likely it is only supported at one side). Still it is a surface filled in
					// using a bridging flow, therefore it makes sense to respect the custom bridging direction.
					bridges[idx_last].bridge_angle = custom_angle;
				}
                */
                // without safety offset, artifacts are generated (GH #2494)
                surfaces_append(bottom, union_safety_offset_ex(grown), bridges[idx_last]);
            }

            fill_boundaries = to_polygons(fill_boundaries_ex);
			BOOST_LOG_TRIVIAL(trace) << "Processing external surface, detecting bridges - done";
		}

    #if 0
        {
            static int iRun = 0;
            bridges.export_to_svg(debug_out_path("bridges-after-grouping-%d.svg", iRun ++), true);
        }
    #endif
    }

    Surfaces new_surfaces;
    {
        // Intersect the grown surfaces with the actual fill boundaries.
        Polygons bottom_polygons = to_polygons(bottom);
        // Merge top and bottom in a single collection.
        surfaces_append(top, std::move(bottom));
        for (size_t i = 0; i < top.size(); ++ i) {
            Surface &s1 = top[i];
            if (s1.empty())
                continue;
            Polygons polys;
            polygons_append(polys, to_polygons(std::move(s1)));
            for (size_t j = i + 1; j < top.size(); ++ j) {
                Surface &s2 = top[j];
                if (! s2.empty() && surfaces_could_merge(s1, s2)) {
                    polygons_append(polys, to_polygons(std::move(s2)));
                    s2.clear();
                }
            }
            if (s1.is_top())
                // Trim the top surfaces by the bottom surfaces. This gives the priority to the bottom surfaces.
                polys = diff(polys, bottom_polygons);
            surfaces_append(
                new_surfaces,
                // Don't use a safety offset as fill_boundaries were already united using the safety offset.
                intersection_ex(polys, fill_boundaries),
                s1);
        }
    }
    
    // Subtract the new top surfaces from the other non-top surfaces and re-add them.
    Polygons new_polygons = to_polygons(new_surfaces);
    auto     it           = std::find_if(internal.begin(), internal.end(), [](const Surface& s) { return s.surface_type == stInternalSolid; });
    if (it != internal.end() && it != internal.begin())
        std::swap(*internal.begin(), *it);
    for (size_t i = 0; i < internal.size(); ++ i) {
        Surface &s1 = internal[i];
        if (s1.empty())
            continue;
        Polygons polys;
        polygons_append(polys, to_polygons(std::move(s1)));
        for (size_t j = i + 1; j < internal.size(); ++ j) {
            Surface &s2 = internal[j];
            if (! s2.empty() && surfaces_could_merge(s1, s2)) {
                polygons_append(polys, to_polygons(std::move(s2)));
                s2.clear();
            }
        }
        ExPolygons new_expolys = diff_ex(polys, new_polygons);
        polygons_append(new_polygons, to_polygons(new_expolys));
        surfaces_append(new_surfaces, intersection_ex(new_expolys, fill_boundaries), s1);
    }
    
    this->fill_surfaces.surfaces = std::move(new_surfaces);

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    export_region_fill_surfaces_to_svg_debug("3_process_external_surfaces-final");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
}
#endif

void LayerRegion::prepare_fill_surfaces()
{
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    export_region_slices_to_svg_debug("2_prepare_fill_surfaces-initial");
    export_region_fill_surfaces_to_svg_debug("2_prepare_fill_surfaces-initial");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */ 

    /*  Note: in order to make the psPrepareInfill step idempotent, we should never
        alter fill_surfaces boundaries on which our idempotency relies since that's
        the only meaningful information returned by psPerimeters. */
    
    bool spiral_mode = this->layer()->object()->print()->config().spiral_mode;

    // if no solid layers are requested, turn top/bottom surfaces to internal
    if (! spiral_mode && this->region().config().top_shell_layers == 0) {
        for (Surface &surface : this->fill_surfaces.surfaces)
            if (surface.is_top())
                //BBS
                //surface.surface_type = this->layer()->object()->config().infill_only_where_needed ? stInternalVoid : stInternal;
                surface.surface_type = PrintObject::infill_only_where_needed ? stInternalVoid : stInternal;
    }
    if (this->region().config().bottom_shell_layers == 0) {
        for (Surface &surface : this->fill_surfaces.surfaces)
            if (surface.is_bottom()) // (surface.surface_type == stBottom)
                surface.surface_type = stInternal;
    }

}

void LayerRegion::classify_internal_fill_surfaces(const ExPolygons &sparse_internal_components)
{
    const bool spiral_mode = this->layer()->object()->print()->config().spiral_mode;
    if (!spiral_mode && this->region().config().sparse_infill_density.value > 0) {
        // Turn too small internal regions into solid regions according to the user setting
        // scaling an area requires two calls!
        const double min_area = scale_(scale_(this->region().config().minimum_sparse_infill_area.value));
        const bool fully_solid = fabs(this->region().config().sparse_infill_density.value - 100.) < EPSILON;
        // Turn all internal sparse infill into solid infill, if sparse_infill_density is 100%
        for (Surface &surface : this->fill_surfaces.surfaces) {
            if (surface.surface_type != stInternal)
                continue;

            if (fully_solid) {
                surface.surface_type = stInternalSolid;
                continue;
            }

            bool is_small_component = surface.area() <= min_area;
            if (is_small_component && !sparse_internal_components.empty() && !surface.empty()) {
                const Point &sample = surface.expolygon.contour.points.front();
                const auto sparse_component = std::find_if(sparse_internal_components.begin(), sparse_internal_components.end(),
                    [&sample](const ExPolygon &expolygon) { return expolygon.contains(sample); });
                if (sparse_component != sparse_internal_components.end())
                    is_small_component = sparse_component->area() <= min_area;
            }

            if (is_small_component)
                surface.surface_type = stInternalSolid;
        }
    }

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    export_region_slices_to_svg_debug("2_prepare_fill_surfaces-final");
    export_region_fill_surfaces_to_svg_debug("2_prepare_fill_surfaces-final");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
}

double LayerRegion::infill_area_threshold() const
{
    double ss = this->flow(frSolidInfill).scaled_spacing();
    return ss*ss;
}

void LayerRegion::trim_surfaces(const Polygons &trimming_polygons)
{
#ifndef NDEBUG
    for (const Surface &surface : this->slices.surfaces)
        assert(surface.surface_type == stInternal);
#endif /* NDEBUG */
	this->slices.set(intersection_ex(this->slices.surfaces, trimming_polygons), stInternal);
}

void LayerRegion::elephant_foot_compensation_step(const float elephant_foot_compensation_perimeter_step, const Polygons &trimming_polygons)
{
#ifndef NDEBUG
    for (const Surface &surface : this->slices.surfaces)
        assert(surface.surface_type == stInternal);
#endif /* NDEBUG */
    Polygons tmp = intersection(this->slices.surfaces, trimming_polygons);
    append(tmp, diff(this->slices.surfaces, opening(this->slices.surfaces, elephant_foot_compensation_perimeter_step)));
    this->slices.set(union_ex(tmp), stInternal);
}

void LayerRegion::export_region_slices_to_svg(const char *path) const
{
    BoundingBox bbox;
    for (Surfaces::const_iterator surface = this->slices.surfaces.begin(); surface != this->slices.surfaces.end(); ++surface)
        bbox.merge(get_extents(surface->expolygon));
    Point legend_size = export_surface_type_legend_to_svg_box_size();
    Point legend_pos(bbox.min(0), bbox.max(1));
    bbox.merge(Point(std::max(bbox.min(0) + legend_size(0), bbox.max(0)), bbox.max(1) + legend_size(1)));

    SVG svg(path, bbox);
    const float transparency = 0.5f;
    for (Surfaces::const_iterator surface = this->slices.surfaces.begin(); surface != this->slices.surfaces.end(); ++surface)
        svg.draw(surface->expolygon, surface_type_to_color_name(surface->surface_type), transparency);
    for (Surfaces::const_iterator surface = this->fill_surfaces.surfaces.begin(); surface != this->fill_surfaces.surfaces.end(); ++surface)
        svg.draw(surface->expolygon.lines(), surface_type_to_color_name(surface->surface_type));
    export_surface_type_legend_to_svg(svg, legend_pos);
    svg.Close();
}

// Export to "out/LayerRegion-name-%d.svg" with an increasing index with every export.
void LayerRegion::export_region_slices_to_svg_debug(const char *name) const
{
    static std::map<std::string, size_t> idx_map;
    size_t &idx = idx_map[name];
    this->export_region_slices_to_svg(debug_out_path("LayerRegion-slices-%s-%d.svg", name, idx ++).c_str());
}

void LayerRegion::export_region_fill_surfaces_to_svg(const char *path) const
{
    BoundingBox bbox;
    for (Surfaces::const_iterator surface = this->fill_surfaces.surfaces.begin(); surface != this->fill_surfaces.surfaces.end(); ++surface)
        bbox.merge(get_extents(surface->expolygon));
    Point legend_size = export_surface_type_legend_to_svg_box_size();
    Point legend_pos(bbox.min(0), bbox.max(1));
    bbox.merge(Point(std::max(bbox.min(0) + legend_size(0), bbox.max(0)), bbox.max(1) + legend_size(1)));

    SVG svg(path, bbox);
    const float transparency = 0.5f;
    for (const Surface &surface : this->fill_surfaces.surfaces) {
        svg.draw(surface.expolygon, surface_type_to_color_name(surface.surface_type), transparency);
        svg.draw_outline(surface.expolygon, "black", "blue", scale_(0.05)); 
    }
    export_surface_type_legend_to_svg(svg, legend_pos);
    svg.Close();
}

// Export to "out/LayerRegion-name-%d.svg" with an increasing index with every export.
void LayerRegion::export_region_fill_surfaces_to_svg_debug(const char *name) const
{
    static std::map<std::string, size_t> idx_map;
    size_t &idx = idx_map[name];
    this->export_region_fill_surfaces_to_svg(debug_out_path("LayerRegion-fill_surfaces-%s-%d.svg", name, idx ++).c_str());
}

void LayerRegion::simplify_entity_collection(ExtrusionEntityCollection* entity_collection)
{
    for (size_t i = 0; i < entity_collection->entities.size(); i++) {
        if (ExtrusionEntityCollection* collection = dynamic_cast<ExtrusionEntityCollection*>(entity_collection->entities[i]))
            this->simplify_entity_collection(collection);
        else if (ExtrusionPath* path = dynamic_cast<ExtrusionPath*>(entity_collection->entities[i]))
            this->simplify_path(path);
        else if (ExtrusionMultiPath* multipath = dynamic_cast<ExtrusionMultiPath*>(entity_collection->entities[i]))
            this->simplify_multi_path(multipath);
        else if (ExtrusionLoop* loop = dynamic_cast<ExtrusionLoop*>(entity_collection->entities[i]))
            this->simplify_loop(loop);
        else
            throw Slic3r::InvalidArgument("Invalid extrusion entity supplied to simplify_entity_collection()");
    }
    if (this->layer()->object()->zaa_layer_uses_offset_plane(*this->layer()))
        zaa_prune_no_motion_paths(*entity_collection);
}

static double scaled_linear_infill_resolution(const PrintConfig &print_config,
                                             const PrintRegionConfig &region_config,
                                             ExtrusionRole role)
{
    // Use the region's pattern so object and modifier overrides are respected.
    if (role == erInternalInfill) {
        switch (region_config.sparse_infill_pattern.value) {
        case ipGyroid:
            return scaled<double>(0.0495);
        case ipGradualTpmsG:
        case ipGradualTpmsD:
        case ipGradualTpmsFK:
            // Keep the original global resolution for gradual TPMS infill.
            break;
        default:
            return scaled<double>(3. * print_config.resolution.value);
        }
    }
    return scaled<double>(print_config.resolution.value);
}

void LayerRegion::simplify_path(ExtrusionPath* path) const
{
    const auto& print_config = this->layer()->object()->print()->config();
    const bool spiral_mode = print_config.spiral_mode;
    const bool enable_arc_fitting = print_config.enable_arc_fitting;
    const auto scaled_resolution = scaled<double>(print_config.resolution.value);
    const auto scaled_linear_resolution = scaled_linear_infill_resolution(print_config, m_region->config(), path->role());
    const bool requires_zaa_linear_simplification =
        this->layer()->object()->zaa_layer_uses_offset_plane(*this->layer()) && zaa_role_is_eligible(path->role());
    path->set_zaa_path_policy(ZaaPathPolicy::Conventional);
    // Simplification runs before the next plan. A conventional layer must not
    // retain a sidecar created by an earlier ZAA planning pass.
    path->clear_path3();

    if (requires_zaa_linear_simplification) {
        zaa_simplify_path(*path, scaled_linear_resolution);
    } else if (enable_arc_fitting &&
        !spiral_mode) {
        if (this->layer()->object()->print()->calib_params().mode == CalibMode::Calib_Arc2Lerance) {
            path->simplify_by_fitting_arc(this->m_region->config().arc_tolerance * 1000);
        }
        else if (path->role() == erInternalInfill)
            path->simplify_by_fitting_arc(SCALED_SPARSE_INFILL_RESOLUTION);
        else
            path->simplify_by_fitting_arc(scaled_resolution);
    } else {
        path->simplify(scaled_linear_resolution);
    }
}

void LayerRegion::simplify_multi_path(ExtrusionMultiPath* multipath)
{
    const auto& print_config = this->layer()->object()->print()->config();
    const bool spiral_mode = print_config.spiral_mode;
    const bool enable_arc_fitting = print_config.enable_arc_fitting;
    const auto scaled_resolution = scaled<double>(print_config.resolution.value);
    const bool zaa_layer_uses_offset_plane =
        this->layer()->object()->zaa_layer_uses_offset_plane(*this->layer());

    for (ExtrusionPath &path : multipath->paths) {
        const auto scaled_linear_resolution = scaled_linear_infill_resolution(print_config, m_region->config(), path.role());
        const bool requires_zaa_linear_simplification =
            zaa_layer_uses_offset_plane && zaa_role_is_eligible(path.role());
        path.set_zaa_path_policy(ZaaPathPolicy::Conventional);
        path.clear_path3();
        if (requires_zaa_linear_simplification) {
            zaa_simplify_path(path, scaled_linear_resolution);
        } else if (enable_arc_fitting &&
            !spiral_mode) {
            if (this->layer()->object()->print()->calib_params().mode == CalibMode::Calib_Arc2Lerance) {
                path.simplify_by_fitting_arc(this->m_region->config().arc_tolerance * 1000);
            }
            else if(path.role() == erInternalInfill)
                path.simplify_by_fitting_arc(SCALED_SPARSE_INFILL_RESOLUTION);
            else
                path.simplify_by_fitting_arc(scaled_resolution);
        } else {
            path.simplify(scaled_linear_resolution);
        }
    }
}

void LayerRegion::simplify_loop(ExtrusionLoop* loop)
{
    const auto& print_config = this->layer()->object()->print()->config();
    const bool spiral_mode = print_config.spiral_mode;
    const bool enable_arc_fitting = print_config.enable_arc_fitting;
    const auto scaled_resolution = scaled<double>(print_config.resolution.value);
    const bool zaa_layer_uses_offset_plane =
        this->layer()->object()->zaa_layer_uses_offset_plane(*this->layer());

    for (ExtrusionPath &path : loop->paths) {
        const auto scaled_linear_resolution = scaled_linear_infill_resolution(print_config, m_region->config(), path.role());
        const bool requires_zaa_linear_simplification =
            zaa_layer_uses_offset_plane && zaa_role_is_eligible(path.role());
        path.set_zaa_path_policy(ZaaPathPolicy::Conventional);
        path.clear_path3();
        if (requires_zaa_linear_simplification) {
            zaa_simplify_path(path, scaled_linear_resolution);
        } else if (enable_arc_fitting &&
            !spiral_mode) {
            if (this->layer()->object()->print()->calib_params().mode == CalibMode::Calib_Arc2Lerance) {
                path.simplify_by_fitting_arc(this->m_region->config().arc_tolerance * 1000);
            }
            else if(path.role() == erInternalInfill)
                path.simplify_by_fitting_arc(SCALED_SPARSE_INFILL_RESOLUTION);
            else
                path.simplify_by_fitting_arc(scaled_resolution);
        } else {
            path.simplify(scaled_linear_resolution);
        }
    }
}

}
 
