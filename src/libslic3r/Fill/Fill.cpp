#include <assert.h>
#include <stdio.h>
#include <memory>
#include <mutex>
#include <algorithm>

#include "../ClipperUtils.hpp"
#include "../Geometry.hpp"
#include "../Layer.hpp"
#include "../Print.hpp"
#include "../PrintConfig.hpp"
#include "../Surface.hpp"
#include "../TextureMapping.hpp"
#include "../TextureMappingTargetColor.hpp"
#include "../AABBTreeLines.hpp"
#include "../FDM/NoWipeTowerMaterialChange.hpp"
#include "../FDM/FlushReceiver/Plan.hpp"
#include "../FDM/FlushReceiver/Motion.hpp"

#include "ExtrusionEntity.hpp"
#include "Fill.hpp"
#include "FillBase.hpp"
#include "FillPlanePath.hpp"
#include "FillRectilinear.hpp"
#include "FillLightning.hpp"
#include "FillCross.hpp"
#include "FillQuarter.hpp"
#include "FillConcentricInternal.hpp"
#include "FillFloatingConcentric.hpp"
#include "NarrowInfill.hpp"
#include "FillTpmsD.hpp"
#include "FillTpmsFK.hpp"
#include "FillConcentric.hpp"
#include "libslic3r.h"

namespace Slic3r {

static float lockedzag_skin_depth_for_layer_region(const LayerRegion& layerm, const Surface* surface, int host_filament)
{
    const PrintRegionConfig& region_config = layerm.region().config();
    const Layer* layer = layerm.layer();
    // Without a purge allocation, native Locked Zag uses the user-selected skin depth.
    if (region_config.sparse_infill_pattern.value == ipLockedZag &&
        (surface == nullptr || surface->surface_type == stInternal) &&
        layer != nullptr && layer->object() != nullptr && layer->object()->print() != nullptr &&
        uses_native_single_filament_skin(*layer->object()->print()))
        return static_cast<float>(region_config.skin_infill_depth);

    // A confirmed zero disables skin on regions that received no purge volume.
    // Read the plan before falling back to the provisional host-color depth.
    if (surface != nullptr) {
        if (const float* resolved_skin_mm = layerm.layer()->object()->print()->lockedzag_skin_infill_depth(layerm, *surface))
            return *resolved_skin_mm;
    } else if (const float* resolved_skin_mm = layerm.layer()->object()->print()->lockedzag_skin_infill_depth(layerm)) {
        return *resolved_skin_mm;
    }

    if (layer != nullptr && layer->object() != nullptr && layer->object()->print() != nullptr &&
        automatic_no_wipe_tower_model_receiving_enabled(*layer->object()->print(), *layer->object()) &&
        (automatic_no_wipe_tower_mode_enabled(*layer->object()->print()) ||
         surface == nullptr || surface->surface_type == stInternal))
        return no_wipe_tower_skin_infill_depth(layer->object()->print()->config(), region_config, host_filament);

    return static_cast<float>(region_config.skin_infill_depth);
}

static bool texture_mapping_collection_has_paths(
    const ExtrusionEntityCollection &collection)
{
    for (const ExtrusionEntity *entity : collection.entities) {
        if (const auto *nested =
                dynamic_cast<const ExtrusionEntityCollection *>(entity)) {
            if (texture_mapping_collection_has_paths(*nested))
                return true;
        } else if (entity != nullptr) {
            return true;
        }
    }
    return false;
}

// Skin geometry is needed before generated fills receive the final body tool.
// Read immutable configuration/native geometry once per grouping operation:
// floating-shell preparation can group a lower layer while it is being filled.
// Never inspect metadata that the other layer's routing finalizer may write.
static std::optional<int> provisional_texture_body_host(const Layer& layer)
{
    const auto& mapping = layer.object()->print()->texture_mapping_manager();
    if (mapping.zones().empty())
        return std::nullopt;
    // Actual native walls/thin fills outrank a surface that may generate no
    // path. Do not reject a print based on that provisional surface estimate.
    for (const bool native_paths_only : {true, false}) {
        std::optional<int> host;
        for (const LayerRegion* region : layer.regions()) {
            const auto& config = region->region().config();
            const int runtime_id = config.wall_filament.value;
            if (runtime_id <= 0 || mapping.zone_from_runtime_id(unsigned(runtime_id)) == nullptr)
                continue;
            const bool native_paths = texture_mapping_collection_has_paths(region->perimeters) ||
                texture_mapping_collection_has_paths(region->thin_fills);
            const bool active = native_paths || (!native_paths_only &&
                std::any_of(region->fill_surfaces.surfaces.begin(), region->fill_surfaces.surfaces.end(),
                    [&](const Surface& surface) {
                        return surface.surface_type != stInternalVoid && !surface.expolygon.empty() &&
                            (surface.is_solid() || config.sparse_infill_density.value > 0.);
                    }));
            if (!active)
                continue;
            const auto resolved = mapping.resolve_zone_component(unsigned(runtime_id), int(layer.id()));
            if (!resolved || *resolved == 0 ||
                *resolved > layer.object()->print()->config().filament_diameter.values.size() ||
                (host && *host != int(*resolved)))
                return std::nullopt; // Final emitted paths perform authoritative validation.
            host = int(*resolved);
        }
        if (host)
            return host;
    }
    return std::nullopt;
}

static int texture_mapping_full_spectrum_fill_runtime(
    const ExtrusionEntityCollection &collection,
    const PrintRegionConfig         &config,
    const MixedFilamentManager      &mixed_filaments,
    size_t                           num_physical)
{
    for (const ExtrusionEntity *entity : collection.entities) {
        if (const auto *nested =
                dynamic_cast<const ExtrusionEntityCollection *>(entity)) {
            if (const int runtime_id = texture_mapping_full_spectrum_fill_runtime(
                    *nested, config, mixed_filaments, num_physical);
                runtime_id > 0)
                return runtime_id;
            continue;
        }
        if (entity == nullptr)
            continue;

        const ExtrusionRole role = entity->role();
        const int runtime_id =
            role == erInternalInfill || role == erSkinInfill ?
                config.sparse_infill_filament.value :
            is_solid_infill(role) ? config.solid_infill_filament.value :
                config.wall_filament.value;
        if (runtime_id > 0 && mixed_filaments.is_mixed(
                static_cast<unsigned int>(runtime_id), num_physical))
            return runtime_id;
    }
    return 0;
}

struct TextureMappingLayerBodyContext {
    int                region_id { -1 };
    int                wall_runtime_id { 0 };
    int                full_spectrum_runtime_id { 0 };
    uint64_t           zone_stable_id { 0 };
    std::optional<int> texture_physical_tool_0based;
};

static const char *texture_mapping_routing_state_name(
    TextureMappingObjectLayerToolRoutingState state) noexcept
{
    switch (state) {
    case TextureMappingObjectLayerToolRoutingState::Unmapped:
        return "unmapped";
    case TextureMappingObjectLayerToolRoutingState::Applied:
        return "applied";
    case TextureMappingObjectLayerToolRoutingState::InvalidTarget:
        return "invalid_target";
    case TextureMappingObjectLayerToolRoutingState::InvalidPhysicalTool:
        return "invalid_physical_tool";
    case TextureMappingObjectLayerToolRoutingState::ConflictingPhysicalTools:
        return "conflicting_physical_tools";
    case TextureMappingObjectLayerToolRoutingState::ConflictingFullSpectrumBody:
        return "conflicting_full_spectrum_body";
    }
    return "unknown";
}

static void finalize_texture_mapping_body_tool_routing(Layer &layer)
{
    // Texture consensus comes only from active Texture wall runtime IDs, while
    // routing covers every active body region on the object layer. This keeps
    // layers without Texture strictly unchanged and prevents a mixed-tool body
    // once Texture is present. Support, skirt, and wipe tower remain separate.
    PrintObject                  &object = *layer.object();
    const Print                  &print = *object.print();
    const TextureMappingManager  &texture_mapping = print.texture_mapping_manager();
    const MixedFilamentManager   &mixed_filaments = print.mixed_filament_manager();
    const size_t num_physical = print.config().filament_diameter.values.size();
    const size_t object_id = object.id().id;
    const ModelObject *model_object = object.model_object();
    const bool object_bound = model_object != nullptr && active_texture_mapping_object_zone(*model_object, texture_mapping) != nullptr;
    const std::string object_name =
        model_object != nullptr ? model_object->name : std::string("N/A");

    std::vector<TextureMappingObjectLayerToolRoutingTarget> targets;
    std::vector<TextureMappingLayerBodyContext> contexts;
    targets.reserve(layer.regions().size());
    contexts.reserve(layer.regions().size());

    for (LayerRegion *layerm : layer.regions()) {
        if (layerm == nullptr)
            continue;
        const bool has_perimeters =
            texture_mapping_collection_has_paths(layerm->perimeters);
        const bool has_thin_fills =
            texture_mapping_collection_has_paths(layerm->thin_fills);
        const bool has_fills = texture_mapping_collection_has_paths(layerm->fills);
        if (!has_perimeters && !has_thin_fills && !has_fills)
            continue;

        const PrintRegionConfig &config = layerm->region().config();
        const int wall_runtime_id = config.wall_filament.value;
        const TextureMappingZone *zone = wall_runtime_id > 0 ?
            texture_mapping.zone_from_runtime_id(
                static_cast<unsigned int>(wall_runtime_id)) : nullptr;

        TextureMappingLayerBodyContext context;
        context.region_id = layerm->region().print_object_region_id();
        context.wall_runtime_id = wall_runtime_id;
        if (zone != nullptr) {
            context.zone_stable_id = zone->stable_id;
            if (!zone->ready_for_assignment()) {
                throw SlicingError(
                    std::string("Texture Mapping object-layer tool invariant failed") +
                    ": reason=zone_not_ready" +
                    ", object_id=" + std::to_string(object_id) +
                    ", object=" + object_name +
                    ", layer=" + std::to_string(layer.id()) +
                    ", slice_z=" + std::to_string(layer.slice_z) +
                    ", region=" + std::to_string(context.region_id) +
                    ", zone_stable_id=" + std::to_string(context.zone_stable_id) +
                    ", zone_runtime_id=" + std::to_string(wall_runtime_id),
                    object_id);
            }
            const std::optional<unsigned int> physical_id =
                texture_mapping.resolve_zone_component(
                    static_cast<unsigned int>(wall_runtime_id),
                    static_cast<int>(layer.id()));
            if (!physical_id || *physical_id == 0 ||
                static_cast<size_t>(*physical_id) > num_physical) {
                throw SlicingError(
                    std::string("Texture Mapping object-layer tool invariant failed") +
                    ": reason=zone_component_unresolved" +
                    ", object_id=" + std::to_string(object_id) +
                    ", object=" + object_name +
                    ", layer=" + std::to_string(layer.id()) +
                    ", slice_z=" + std::to_string(layer.slice_z) +
                    ", region=" + std::to_string(context.region_id) +
                    ", zone_stable_id=" + std::to_string(context.zone_stable_id) +
                    ", zone_runtime_id=" + std::to_string(wall_runtime_id),
                    object_id);
            }
            context.texture_physical_tool_0based =
                static_cast<int>(*physical_id - 1);
        }

        if (!object_bound && (has_perimeters || has_thin_fills) && wall_runtime_id > 0 &&
            mixed_filaments.is_mixed(
                static_cast<unsigned int>(wall_runtime_id), num_physical))
            context.full_spectrum_runtime_id = wall_runtime_id;
        if (!object_bound && context.full_spectrum_runtime_id == 0 && has_fills)
            context.full_spectrum_runtime_id =
                texture_mapping_full_spectrum_fill_runtime(
                    layerm->fills, config, mixed_filaments, num_physical);

        targets.push_back({
            &layerm->perimeters,
            &layerm->thin_fills,
            &layerm->fills,
            context.texture_physical_tool_0based,
            context.full_spectrum_runtime_id > 0
        });
        contexts.emplace_back(std::move(context));
    }

    const TextureMappingObjectLayerToolRoutingResult result =
        apply_texture_mapping_object_layer_tools(targets, num_physical);
    if (result.ok())
        return;

    std::string message =
        std::string("Texture Mapping object-layer tool invariant failed") +
        ": reason=" + texture_mapping_routing_state_name(result.state) +
        ", object_id=" + std::to_string(object_id) +
        ", object=" + object_name +
        ", layer=" + std::to_string(layer.id()) +
        ", slice_z=" + std::to_string(layer.slice_z) +
        ", selected_tool_1based=" +
            std::to_string(result.physical_tool_0based + 1);
    const auto append_context = [&](const char *prefix, size_t index) {
        if (index >= contexts.size())
            return;
        const TextureMappingLayerBodyContext &context = contexts[index];
        message += std::string(", ") + prefix + "_region=" +
            std::to_string(context.region_id) +
            ", " + prefix + "_zone_stable_id=" +
            std::to_string(context.zone_stable_id) +
            ", " + prefix + "_zone_runtime_id=" +
            std::to_string(context.wall_runtime_id) +
            ", " + prefix + "_full_spectrum_runtime_id=" +
            std::to_string(context.full_spectrum_runtime_id);
    };
    append_context("source", result.source_target_index);
    append_context("problem", result.problem_target_index);
    if (result.problem_tool_0based >= 0)
        message += ", problem_tool_1based=" +
            std::to_string(result.problem_tool_0based + 1);
    throw SlicingError(message, object_id);
}

static float sparse_infill_density_for_surface(const LayerRegion& layerm, const Surface& surface)
{
    const PrintRegionConfig& region_config = layerm.region().config();
    const Print* print = layerm.layer()->object()->print();
    const bool skeleton_packing =
        automatic_no_wipe_tower_model_receiving_enabled(*print, *layerm.layer()->object()) ||
        flush_into_skeleton_packing_mode_enabled(*print);
    const bool automatic_mode = automatic_no_wipe_tower_mode_enabled(*print);
    const bool use_skeleton_floor = skeleton_packing &&
        (!automatic_mode || region_config.sparse_infill_density.value > 0.) &&
        surface.surface_type == stInternal &&
        !print->layer_filament_wipe_packing_force_plain_infill(layerm, surface);
    const float configured_density = configured_skeleton_infill_density_percent(print->config(), region_config);
    const float skeleton_density = automatic_mode ?
        std::max(configured_density, float(region_config.sparse_infill_density.value)) : configured_density;

    if (const float* resolved_density = print->layer_filament_wipe_packing_sparse_infill_density(layerm, surface))
        return use_skeleton_floor ? std::max(skeleton_density, *resolved_density) : *resolved_density;

    if (use_skeleton_floor)
        return skeleton_density;

    return static_cast<float>(region_config.sparse_infill_density);
}

static InfillPattern no_wipe_tower_plain_sparse_infill_pattern(const PrintRegionConfig& region_config)
{
    if (region_config.sparse_infill_pattern.value != ipLockedZag)
        return region_config.sparse_infill_pattern.value;

    const InfillPattern fallback = region_config.locked_skeleton_infill_pattern.value;
    return fallback == ipLockedZag ? ipGrid : fallback;
}

struct SurfaceFillParams
{
	// Zero based extruder ID.
    unsigned int 	extruder = 0;
	// Infill pattern, adjusted for the density etc.
    InfillPattern  	pattern = InfillPattern(0);
    // for locked zag
    InfillPattern skin_pattern     = InfillPattern(0);
    InfillPattern skeleton_pattern = InfillPattern(0);
    // FillBase
    // in unscaled coordinates
    coordf_t    	spacing = 0.;
    // infill / perimeter overlap, in unscaled coordinates
    coordf_t    	overlap = 0.;
    bool     rotate_angle = true;
    // Angle as provided by the region config, in radians.
    float       	angle = 0.f;
    // Is bridging used for this fill? Bridging parameters may be used even if this->flow.bridge() is not set.
    bool 			bridge;
    bool            enable_gap_fill = true;
    // Non-negative for a bridge.
    float 			bridge_angle = 0.f;

    // FillParams
    float       	density = 0.f;
    // Infill line multiplier count.
    int   multiline = 1;
    // Don't adjust spacing to fill the space evenly.
//    bool        	dont_adjust = false;
    // Length of the infill anchor along the perimeter line.
    // 1000mm is roughly the maximum length line that fits into a 32bit coord_t.
    float 			anchor_length     = 1000.f;
    float 			anchor_length_max = 1000.f;

    // width, height of extrusion, nozzle diameter, is bridge
    // For the output, for fill generator.
    Flow 			flow;

	// For the output
    ExtrusionRole	extrusion_role = ExtrusionRole(0);

	// Various print settings?

	// Index of this entry in a linear vector.
    size_t 			idx = 0;
	// infill speed settings
	float			sparse_infill_speed = 0;
	float			top_surface_speed = 0;
	float			solid_infill_speed = 0;

    // Keep regions with different floating-shell speed policies separate.
    float           vertical_shell_speed = 0;
    size_t          floating_shell_bridge_speed_group = 0;
    float           infill_shift_step  = 0; // param for cross zag
    float           infill_rotate_step = 0; // param for zig zag to get cross texture


    // Params for lattice infill angles
    float lateral_lattice_angle_1 = 0.f;
    float lateral_lattice_angle_2 = 0.f;
    float infill_lock_depth          = 0;
    float skin_infill_depth          = 0;
    bool symmetric_infill_y_axis = false;
    bool solid_skeleton_wipe_path = false;
    size_t solid_skeleton_start_corner = 0;
    // Independently budgeted regions must not merge when their settings match.
    size_t backpack_region = 0;

    // Params for Lateral honeycomb
    float infill_overhang_angle = 45.f;

	bool operator<(const SurfaceFillParams &rhs) const {
#define RETURN_COMPARE_NON_EQUAL(KEY) if (this->KEY < rhs.KEY) return true; if (this->KEY > rhs.KEY) return false;
#define RETURN_COMPARE_NON_EQUAL_TYPED(TYPE, KEY) if (TYPE(this->KEY) < TYPE(rhs.KEY)) return true; if (TYPE(this->KEY) > TYPE(rhs.KEY)) return false;

		// Sort first by decreasing bridging angle, so that the bridges are processed with priority when trimming one layer by the other.
		if (this->bridge_angle > rhs.bridge_angle) return true;
		if (this->bridge_angle < rhs.bridge_angle) return false;

		RETURN_COMPARE_NON_EQUAL(extruder);
		RETURN_COMPARE_NON_EQUAL_TYPED(unsigned, pattern);
		RETURN_COMPARE_NON_EQUAL(spacing);
		RETURN_COMPARE_NON_EQUAL(overlap);
		RETURN_COMPARE_NON_EQUAL(angle);
        RETURN_COMPARE_NON_EQUAL(rotate_angle);
		RETURN_COMPARE_NON_EQUAL(density);
		RETURN_COMPARE_NON_EQUAL(multiline);
//		RETURN_COMPARE_NON_EQUAL_TYPED(unsigned, dont_adjust);
		RETURN_COMPARE_NON_EQUAL(anchor_length);
		RETURN_COMPARE_NON_EQUAL(anchor_length_max);
		RETURN_COMPARE_NON_EQUAL(flow.width());
		RETURN_COMPARE_NON_EQUAL(flow.height());
		RETURN_COMPARE_NON_EQUAL(flow.nozzle_diameter());
		RETURN_COMPARE_NON_EQUAL_TYPED(unsigned, bridge);
        RETURN_COMPARE_NON_EQUAL_TYPED(unsigned, enable_gap_fill);
		RETURN_COMPARE_NON_EQUAL_TYPED(unsigned, extrusion_role);
		RETURN_COMPARE_NON_EQUAL(sparse_infill_speed);
		RETURN_COMPARE_NON_EQUAL(top_surface_speed);
		RETURN_COMPARE_NON_EQUAL(solid_infill_speed);
        RETURN_COMPARE_NON_EQUAL(vertical_shell_speed);
        RETURN_COMPARE_NON_EQUAL(floating_shell_bridge_speed_group);
        RETURN_COMPARE_NON_EQUAL(infill_shift_step);
        RETURN_COMPARE_NON_EQUAL(infill_rotate_step);
        RETURN_COMPARE_NON_EQUAL(lateral_lattice_angle_1);
		RETURN_COMPARE_NON_EQUAL(lateral_lattice_angle_2);
		RETURN_COMPARE_NON_EQUAL(symmetric_infill_y_axis);
		RETURN_COMPARE_NON_EQUAL(infill_lock_depth);
        RETURN_COMPARE_NON_EQUAL_TYPED(unsigned, solid_skeleton_wipe_path);
        RETURN_COMPARE_NON_EQUAL(solid_skeleton_start_corner);
        RETURN_COMPARE_NON_EQUAL(backpack_region);
        RETURN_COMPARE_NON_EQUAL(skin_infill_depth);
        RETURN_COMPARE_NON_EQUAL(infill_overhang_angle);
        RETURN_COMPARE_NON_EQUAL_TYPED(unsigned, skin_pattern);
        RETURN_COMPARE_NON_EQUAL_TYPED(unsigned, skeleton_pattern);
		return false;
	}

	bool operator==(const SurfaceFillParams &rhs) const {
		return  this->extruder 			== rhs.extruder 		&&
				this->pattern 			== rhs.pattern 			&&
				this->spacing 			== rhs.spacing 			&&
				this->overlap 			== rhs.overlap 			&&
                this->angle             == rhs.angle            && 
                this->rotate_angle      == rhs.rotate_angle     &&
				this->bridge   			== rhs.bridge   		&&
                this->enable_gap_fill == rhs.enable_gap_fill &&
				this->bridge_angle 		== rhs.bridge_angle		&&
				this->density   		== rhs.density   		&&
				this->multiline             == rhs.multiline    &&
//				this->dont_adjust   	== rhs.dont_adjust 		&&
				this->anchor_length  	== rhs.anchor_length    &&
				this->anchor_length_max == rhs.anchor_length_max &&
				this->flow 				== rhs.flow 			&&
				this->extrusion_role	== rhs.extrusion_role	&&
				this->sparse_infill_speed	== rhs.sparse_infill_speed &&
				this->top_surface_speed		== rhs.top_surface_speed &&
				this->solid_infill_speed	== rhs.solid_infill_speed &&
                this->vertical_shell_speed == rhs.vertical_shell_speed &&
                this->floating_shell_bridge_speed_group == rhs.floating_shell_bridge_speed_group &&
                this->infill_shift_step == rhs.infill_shift_step &&
                this->infill_rotate_step == rhs.infill_rotate_step &&
                this->lateral_lattice_angle_1		== rhs.lateral_lattice_angle_1 &&
				this->lateral_lattice_angle_2	    == rhs.lateral_lattice_angle_2 &&
				this->infill_lock_depth      ==  rhs.infill_lock_depth &&
                this->solid_skeleton_wipe_path == rhs.solid_skeleton_wipe_path &&
                this->solid_skeleton_start_corner == rhs.solid_skeleton_start_corner &&
                this->backpack_region == rhs.backpack_region &&
                this->skin_infill_depth == rhs.skin_infill_depth &&
                this->infill_overhang_angle == rhs.infill_overhang_angle &&
                this->skin_pattern == rhs.skin_pattern &&
                this->skeleton_pattern == rhs.skeleton_pattern;
	}
};

struct SurfaceFill {
	SurfaceFill(const SurfaceFillParams& params) : region_id(size_t(-1)), surface(stCount, ExPolygon()), params(params) {}

	size_t 				region_id;
	Surface 			surface;
	ExPolygons       	expolygons;
	SurfaceFillParams	params;
    // BBS
    std::vector<size_t> region_id_group;
    ExPolygons          no_overlap_expolygons;
};



struct LockedZagSimulationOverride
{
    float skeleton_density_percent = 0.f;
    bool  include_solid_as_sparse   = false;
};

static float layer_filament_wipe_skin_depth_mm(const LayerRegion& layer_region, int host_filament)
{
    const PrintRegionConfig& region_config = layer_region.region().config();
    const Layer* source_layer = layer_region.layer();
    if (source_layer != nullptr && source_layer->object() != nullptr && source_layer->object()->print() != nullptr) {
        const Print& print = *source_layer->object()->print();
        if (!automatic_no_wipe_tower_mode_enabled(print) && no_wipe_tower_no_purge_mode_enabled(print))
            return no_wipe_tower_skin_infill_depth(print.config(), region_config, host_filament);
    }
    const float configured_depth = static_cast<float>(region_config.skin_infill_depth);
    if (std::isfinite(configured_depth) && configured_depth > EPSILON)
        return configured_depth;

    const Layer* layer = layer_region.layer();
    if (layer == nullptr || layer->object() == nullptr || layer->object()->print() == nullptr)
        return 0.f;

    const PrintConfig& print_config = layer->object()->print()->config();
    if (print_config.nozzle_diameter.values.empty())
        return 0.f;

    const unsigned int extruder = layer_region.region().extruder(frInfill);
    const size_t nozzle_idx = std::min<size_t>(get_physical_nozzle_index(print_config, extruder > 0 ? extruder - 1 : 0),
                                               print_config.nozzle_diameter.values.size() - 1);
    return float(2. * print_config.nozzle_diameter.get_at(nozzle_idx));
}

std::vector<SurfaceFill> group_fills(const Layer &layer, LockRegionParam &lock_param,
                                     const LockedZagSimulationOverride* simulation = nullptr,
                                      const NativeFillContext* native = nullptr)
{
	std::vector<SurfaceFill> surface_fills;

	// Fill in a map of a region & surface to SurfaceFillParams.
	std::set<SurfaceFillParams> 						set_surface_params;
	std::vector<std::vector<const SurfaceFillParams*>> 	region_to_surface_params(layer.regions().size(), std::vector<const SurfaceFillParams*>());
    SurfaceFillParams									params;
    bool 												has_internal_voids = false;
	const PrintObjectConfig&							object_config = layer.object()->config();
    std::optional<std::map<std::vector<double>, size_t>> floating_shell_speed_groups;
    if (layer.regions().size() > 1 && object_config.detect_narrow_internal_solid_infill && object_config.detect_floating_vertical_shell)
        floating_shell_speed_groups.emplace();
    const bool zaa_top_fill_direction_lock_active =
        object_config.zaa_lock_top_surface_fill_direction && layer.object()->zaa_layer_uses_offset_plane(layer);
    const bool isolated_model_geometry = native != nullptr || layer.object()->is_detached_model_geometry();
    const size_t solid_skeleton_protected_layers = 2;
    const bool solid_skeleton_protected_layer = layer.id() < solid_skeleton_protected_layers;
    const bool solid_skeleton_mode = !isolated_model_geometry && layer.object()->print()->has_prime_volume_solid_skeleton() && !solid_skeleton_protected_layer;
    const bool automatic_no_wipe_mode = !isolated_model_geometry && automatic_no_wipe_tower_mode_enabled(*layer.object()->print());
    const bool no_wipe_tower_no_purge_mode =
        !isolated_model_geometry && automatic_no_wipe_tower_model_receiving_enabled(*layer.object()->print(), *layer.object());
    const bool skeleton_packing_mode = !isolated_model_geometry && flush_into_skeleton_packing_mode_enabled(*layer.object()->print());
    const auto texture_host = no_wipe_tower_no_purge_mode ? provisional_texture_body_host(layer) : std::nullopt;
    const bool force_locked_zag_mode = solid_skeleton_mode || no_wipe_tower_no_purge_mode ||
        skeleton_packing_mode;
    const size_t solid_skeleton_start_corner = solid_skeleton_mode ? ((layer.id() >= solid_skeleton_protected_layers ? layer.id() - solid_skeleton_protected_layers : 0) % 4) : 0;

	auto append_flow_param = [](std::map<Flow, ExPolygons> &flow_params, Flow flow, const ExPolygon &exp) {
        auto it = flow_params.find(flow);
        if (it == flow_params.end())
            flow_params.insert({flow, {exp}});
        else
            it->second.push_back(exp);
        it++;
    };

	auto append_density_param = [](std::map<float, ExPolygons> &density_params, float density, const ExPolygon &exp) {
        auto it = density_params.find(density);
        if (it == density_params.end())
            density_params.insert({density, {exp}});
        else
            it->second.push_back(exp);
        it++;
    };

	for (size_t region_id = 0; region_id < layer.regions().size(); ++ region_id) {
		const LayerRegion  &layerm = *layer.regions()[region_id];
		region_to_surface_params[region_id].assign(layerm.fill_surfaces.size(), nullptr);
        size_t region_bridge_speed_group = 0;
	    for (const Surface &surface : layerm.fill_surfaces.surfaces)
	        if (surface.surface_type == stInternalVoid)
	        	has_internal_voids = true;
	        else {
		        const PrintRegionConfig &region_config = layerm.region().config();
                const bool simulate_solid_as_sparse = simulation != nullptr &&
                    simulation->include_solid_as_sparse && surface.is_solid();
                const bool simulate_wipe_skeleton = simulation != nullptr &&
                    (surface.surface_type == stInternal || simulate_solid_as_sparse);
		        FlowRole extrusion_role = simulate_solid_as_sparse ? frInfill :
                    (surface.is_top() ? frTopSolidInfill : (surface.is_solid() ? frSolidInfill : frInfill));
		        bool     is_bridge 	    = !simulate_solid_as_sparse && (native ? !native->bed_contact : layer.id() > 0) && surface.is_bridge();
		        params.extruder 	 = layerm.region().extruder(extrusion_role);
                const bool no_wipe_tower_plain_infill = !simulate_wipe_skeleton &&
                    !(!automatic_no_wipe_mode && no_wipe_tower_no_purge_mode &&
                      region_config.locked_skin_infill_pattern.value == ipConcentric) &&
                    (no_wipe_tower_no_purge_mode || skeleton_packing_mode) &&
                    surface.surface_type == stInternal &&
                    layer.object()->print()->layer_filament_wipe_packing_force_plain_infill(layerm, surface);
                const InfillPattern sparse_pattern = no_wipe_tower_plain_infill ?
                    no_wipe_tower_plain_sparse_infill_pattern(region_config) : region_config.sparse_infill_pattern.value;
                params.pattern    = simulate_wipe_skeleton ? ipLockedZag :
                                    ((force_locked_zag_mode && !no_wipe_tower_plain_infill) ? ipLockedZag : sparse_pattern);
                // Automatic no-tower planning changes only real sparse internal
                // surfaces. Legacy flush permissions do not select this capacity;
                // final allocation rechecks the actual generated whole groups.
                const float* automatic_density_override = automatic_no_wipe_mode &&
                    simulation == nullptr && surface.surface_type == stInternal ?
                    layer.object()->print()->layer_filament_wipe_packing_sparse_infill_density(layerm, surface) : nullptr;
                params.density       = simulate_wipe_skeleton ?
                    std::max(automatic_no_wipe_mode ? float(region_config.sparse_infill_density.value) :
                        configured_skeleton_infill_density_percent(layer.object()->print()->config(), region_config),
                        simulation->skeleton_density_percent) :
                    (automatic_density_override != nullptr ?
                        std::max({*automatic_density_override, float(region_config.sparse_infill_density.value),
                                  float(region_config.minimum_skeleton_infill_density.value)}) :
                        isolated_model_geometry ? static_cast<float>(region_config.sparse_infill_density) :
                                    sparse_infill_density_for_surface(layerm, surface));
                // The native automatic baseline and every density trial share the
                // structural UI floor. Solid/bridge generation below keeps its
                // own density and cannot become simulated spendable capacity.
                if (no_wipe_tower_no_purge_mode && surface.surface_type == stInternal &&
                    std::isfinite(region_config.sparse_infill_density.value) && region_config.sparse_infill_density.value > 0.)
                    params.density = std::max(params.density, float(region_config.minimum_skeleton_infill_density.value));
                params.backpack_region = no_wipe_tower_no_purge_mode && surface.surface_type == stInternal ? region_id + 1 : 0;
                params.multiline     = int(region_config.fill_multiline);
                params.lateral_lattice_angle_1 = region_config.lateral_lattice_angle_1;
                params.lateral_lattice_angle_2 = region_config.lateral_lattice_angle_2;
                params.infill_overhang_angle = region_config.infill_overhang_angle;
                params.angle        = 0.;
                params.infill_lock_depth = 0;
                params.skin_infill_depth = 0;
                params.skin_pattern      = InfillPattern(0);
                params.skeleton_pattern  = InfillPattern(0);
                if (params.pattern == ipLockedZag) {
                    params.infill_lock_depth = force_locked_zag_mode ? 0 : scale_(region_config.infill_lock_depth);
                    params.skin_infill_depth = scale_(simulate_wipe_skeleton && !automatic_no_wipe_mode ?
                        layer_filament_wipe_skin_depth_mm(layerm, texture_host.value_or(region_config.wall_filament.value)) :
                        isolated_model_geometry ? static_cast<float>(region_config.skin_infill_depth) :
                    lockedzag_skin_depth_for_layer_region(layerm, &surface, texture_host.value_or(region_config.wall_filament.value)));
                    params.skin_pattern      = region_config.locked_skin_infill_pattern.value;
                    params.skeleton_pattern  = solid_skeleton_mode ? ipAlignedRectilinear :
                                                                          region_config.locked_skeleton_infill_pattern.value;
                    // Keep the configured skin pattern when flushing into the skeleton.
                    // Only the hidden skeleton pattern is specialized for this mode.
                    const bool tower_skeleton = !isolated_model_geometry && object_config.flush_into_skeleton.value &&
                        with_tower_skeleton_capability(layer.object()->print()->config());
                    // Only active tower skeletons specialize the pattern.
                    params.skeleton_pattern = tower_skeleton
                        ? ipGrid
                        : (solid_skeleton_mode ? ipAlignedRectilinear :
                           region_config.locked_skeleton_infill_pattern.value);
                }
                if (params.pattern == ipCrossZag || params.pattern == ipLockedZag) {
                    params.infill_shift_step       = scale_(region_config.infill_shift_step);
                    params.symmetric_infill_y_axis = region_config.symmetric_infill_y_axis;
                } else if (params.pattern == ipZigZag) {
                    params.infill_rotate_step = region_config.infill_rotate_step * M_PI / 360;
                    params.symmetric_infill_y_axis = region_config.symmetric_infill_y_axis;
                }

		        if (surface.is_solid() && !simulate_solid_as_sparse) {
		            params.density = 100.f;
					//FIXME for non-thick bridges, shall we allow a bottom surface pattern?
					if (surface.is_solid_infill())
                        params.pattern = region_config.internal_solid_infill_pattern.value;
                    else if (surface.is_external() && ! is_bridge) {
                        if(surface.is_top())
                            params.pattern = region_config.top_surface_pattern.value;
                        else
                            params.pattern = region_config.bottom_surface_pattern.value;
                    }
                    else {
                        if(region_config.top_surface_pattern == ipMonotonic || region_config.top_surface_pattern == ipMonotonicLine)
                            params.pattern = ipMonotonic;
                        else
                            params.pattern = ipRectilinear;
                    }
		        } else if (params.density <= 0)
		            continue;


                if (params.pattern != ipLockedZag) {
                    params.infill_lock_depth = 0;
                    params.skin_infill_depth = 0;
                    params.skin_pattern      = InfillPattern(0);
                    params.skeleton_pattern  = InfillPattern(0);
                }
				params.extrusion_role = erInternalInfill;
                if (is_bridge) {
                    if (surface.is_internal_bridge())
                        params.extrusion_role = erInternalBridgeInfill;
                    else
                        params.extrusion_role = erBridgeInfill;
                } else if (surface.is_solid() && !simulate_solid_as_sparse) {
                    if (surface.is_top()) {
                        params.extrusion_role = erTopSolidInfill;
                    } else if (surface.is_bottom()) {
                        params.extrusion_role = erBottomSurface;
                    } else {
                        params.extrusion_role = erSolidInfill;
                    }
                }
                params.floating_shell_bridge_speed_group = 0;
                if (floating_shell_speed_groups && surface.surface_type == stInternalSolid && params.extrusion_role == erSolidInfill) {
                    if (region_bridge_speed_group == 0) {
                        // Tool overrides can select another nozzle after these regions have been grouped.
                        const size_t nozzle_count = std::max<size_t>(1, layer.object()->print()->config().nozzle_diameter.size());
                        std::vector<double> speeds(nozzle_count);
                        for (size_t nozzle = 0; nozzle < nozzle_count; ++nozzle) {
                            const double speed = region_config.get_abs_value_at("internal_bridge_speed", nozzle);
                            // A nil override must have an ordered key distinct from any valid speed.
                            speeds[nozzle] = std::isnan(speed) ? -1. : speed;
                        }
                        region_bridge_speed_group = floating_shell_speed_groups->emplace(
                            std::move(speeds), floating_shell_speed_groups->size() + 1).first->second;
                    }
                    params.floating_shell_bridge_speed_group = region_bridge_speed_group;
                }
                params.bridge_angle = float(surface.bridge_angle);
                params.solid_skeleton_wipe_path =
                    solid_skeleton_mode && params.pattern == ipLockedZag && params.extrusion_role == erInternalInfill;
                params.solid_skeleton_start_corner =
                    params.solid_skeleton_wipe_path ? solid_skeleton_start_corner : 0;
                
                // if (region_config.align_infill_direction_to_model) {
                //    auto m = layer.object()->trafo().matrix();
                //    params.angle += atan2((float) m(1, 0), (float) m(0, 0));
                //}

                if (params.extrusion_role == erInternalInfill) {
                    params.angle        = float(Geometry::deg2rad(region_config.infill_direction.value));
                    params.rotate_angle = (params.pattern == ipRectilinear || params.pattern == ipLine || params.pattern == ipCrossZag ||
                                           params.pattern == ipZigZag);
                } else {
                    params.angle        = float(Geometry::deg2rad(region_config.solid_infill_direction.value));
                    params.rotate_angle = region_config.rotate_solid_infill_direction;
                }

                if (zaa_locks_top_fill_rotation(zaa_top_fill_direction_lock_active, surface.is_top(), is_bridge))
                    params.rotate_angle = false;

                // Calculate the actual flow we'll be using for this infill.
		        params.bridge = is_bridge || Fill::use_bridge_flow(params.pattern);
                const bool is_thick_bridge = surface.is_bridge() && (surface.is_internal_bridge() ? object_config.thick_internal_bridges : object_config.thick_bridges);
				params.flow   = native ? native->flow : params.bridge ?
					//Orca: enable thick bridge based on config
					layerm.bridging_flow(extrusion_role, is_thick_bridge) :
					layerm.flow(extrusion_role, (surface.thickness == -1) ? layer.height : surface.thickness);
				// record speed params
                if (!params.bridge) {
                    const size_t nozzle_idx = resolve_flow_nozzle_index(*layer.object()->print(), params.extruder);
                    if (params.extrusion_role == erInternalInfill)
                        params.sparse_infill_speed = region_config.sparse_infill_speed.get_at(nozzle_idx);
                    else if (params.extrusion_role == erTopSolidInfill)
                        params.top_surface_speed = region_config.top_surface_speed.get_at(nozzle_idx);
                    else if (params.extrusion_role == erSolidInfill) {
                        params.solid_infill_speed = region_config.internal_solid_infill_speed.get_at(nozzle_idx);
                        params.vertical_shell_speed = float(nozzle_variant_abs_value(
                            region_config.vertical_shell_speed, nozzle_idx, params.solid_infill_speed));
                    }
                }
				// Calculate flow spacing for infill pattern generation.
		        if ((surface.is_solid() && !simulate_solid_as_sparse) || is_bridge) {
		            params.spacing = params.flow.spacing();
		            // Don't limit anchor length for solid or bridging infill.
		            params.anchor_length = 1000.f;
					params.anchor_length_max = 1000.f;
		        } else {
					// Internal infill. Calculating infill line spacing independent of the current layer height and 1st layer status,
					// so that internall infill will be aligned over all layers of the current region.
		            params.spacing = native ? native->sparse_spacing :
                        layerm.region().flow(*layer.object(), frInfill, layer.object()->config().layer_height, false).spacing();
		            // Anchor a sparse infill to inner perimeters with the following anchor length:
			        params.anchor_length = float(region_config.infill_anchor);
					if (region_config.infill_anchor.percent)
						params.anchor_length = float(params.anchor_length * 0.01 * params.spacing);
					params.anchor_length_max = float(region_config.infill_anchor_max);
					if (region_config.infill_anchor_max.percent)
						params.anchor_length_max = float(params.anchor_length_max * 0.01 * params.spacing);
					params.anchor_length = std::min(params.anchor_length, params.anchor_length_max);
				}

				//get locked region param
				if (params.pattern == ipLockedZag){
					const PrintObject *object = layerm.layer()->object();
                    Flow skin_flow = params.bridge || (native && native->bed_contact) ? params.flow : resolve_infill_detail_flow_width(*object, layerm.region(), extrusion_role, true).flow(float((surface.thickness == -1) ? layer.height : surface.thickness));
					//add skin flow
					append_flow_param(lock_param.skin_flow_params, skin_flow, surface.expolygon);

					Flow skeleton_flow = params.bridge || (native && native->bed_contact) ? params.flow : resolve_infill_detail_flow_width(*object, layerm.region(), extrusion_role, false).flow(float((surface.thickness == -1) ? layer.height : surface.thickness));
					// add skeleton flow
					append_flow_param(lock_param.skeleton_flow_params, skeleton_flow, surface.expolygon);

                    // Keep exactly one skeleton density per surface. In no-tower packing
                    // modes params.density is the planner's final density; appending it
                    // in addition to the configured density would generate two overlapping
                    // skeleton grids whenever the values differ.
                    append_density_param(lock_param.skeleton_density_params,
                        solid_skeleton_mode ? 1.f :
                        (no_wipe_tower_no_purge_mode ? float(0.01 * params.density) :
                                                          0.01f * configured_skeleton_infill_density_percent(object->print()->config(), region_config)),
                        surface.expolygon);
                    append_density_param(lock_param.skin_density_params,
                                         float(0.01 * region_config.skin_infill_density),
                                         surface.expolygon);

                }

                auto it_params = set_surface_params.find(params);

		        if (it_params == set_surface_params.end())
		        	it_params = set_surface_params.insert(it_params, params);
		        region_to_surface_params[region_id][&surface - &layerm.fill_surfaces.surfaces.front()] = &(*it_params);
		    }
	}

	surface_fills.reserve(set_surface_params.size());
	for (const SurfaceFillParams &params : set_surface_params) {
		const_cast<SurfaceFillParams&>(params).idx = surface_fills.size();
		surface_fills.emplace_back(params);
	}

	for (size_t region_id = 0; region_id < layer.regions().size(); ++ region_id) {
		const LayerRegion &layerm = *layer.regions()[region_id];
	    for (const Surface &surface : layerm.fill_surfaces.surfaces)
	        if (surface.surface_type != stInternalVoid) {
	        	const SurfaceFillParams *params = region_to_surface_params[region_id][&surface - &layerm.fill_surfaces.surfaces.front()];
				if (params != nullptr) {
	        		SurfaceFill &fill = surface_fills[params->idx];
                    if (fill.region_id == size_t(-1)) {
	        			fill.region_id = region_id;
	        			fill.surface = surface;
	        			fill.expolygons.emplace_back(std::move(fill.surface.expolygon));
						//BBS
						fill.region_id_group.push_back(region_id);
						fill.no_overlap_expolygons = layerm.fill_no_overlap_expolygons;
					} else {
						fill.expolygons.emplace_back(surface.expolygon);
						//BBS
						auto t = find(fill.region_id_group.begin(), fill.region_id_group.end(), region_id);
						if (t == fill.region_id_group.end()) {
							fill.region_id_group.push_back(region_id);
							fill.no_overlap_expolygons = union_ex(fill.no_overlap_expolygons, layerm.fill_no_overlap_expolygons);
						}
					}
				}
	        }
	}

    if (!native || !native->surfaces_partitioned) {
		Polygons all_polygons;
		for (SurfaceFill &fill : surface_fills)
			if (! fill.expolygons.empty()) {
				if (fill.expolygons.size() > 1 || ! all_polygons.empty()) {
					Polygons polys = to_polygons(std::move(fill.expolygons));
		            // Make a union of polygons, use a safety offset, subtract the preceding polygons.
				    // Bridges are processed first (see SurfaceFill::operator<())
		            fill.expolygons = all_polygons.empty() ? union_safety_offset_ex(polys) : diff_ex(polys, all_polygons, ApplySafetyOffset::Yes);
					append(all_polygons, std::move(polys));
				} else if (&fill != &surface_fills.back())
					append(all_polygons, to_polygons(fill.expolygons));
	        }
	}

    // we need to detect any narrow surfaces that might collapse
    // when adding spacing below
    // such narrow surfaces are often generated in sloping walls
    // by bridge_over_infill() and combine_infill() as a result of the
    // subtraction of the combinable area from the layer infill area,
    // which leaves small areas near the perimeters
    // we are going to grow such regions by overlapping them with the void (if any)
    // TODO: detect and investigate whether there could be narrow regions without
    // any void neighbors
    if (has_internal_voids) {
    	// Internal voids are generated only if "infill_only_where_needed" or "infill_every_layers" are active.
        coord_t  distance_between_surfaces = 0;
        Polygons surfaces_polygons;
        Polygons voids;
		int      region_internal_infill = -1;
		int		 region_solid_infill = -1;
		int		 region_some_infill = -1;
    	for (SurfaceFill &surface_fill : surface_fills)
			if (! surface_fill.expolygons.empty()) {
    			distance_between_surfaces = std::max(distance_between_surfaces, surface_fill.params.flow.scaled_spacing());
				append((surface_fill.surface.surface_type == stInternalVoid) ? voids : surfaces_polygons, to_polygons(surface_fill.expolygons));
				if (surface_fill.surface.surface_type == stInternalSolid)
					region_internal_infill = (int)surface_fill.region_id;
				if (surface_fill.surface.is_solid())
					region_solid_infill = (int)surface_fill.region_id;
				if (surface_fill.surface.surface_type != stInternalVoid)
					region_some_infill = (int)surface_fill.region_id;
			}
    	if (! voids.empty() && ! surfaces_polygons.empty()) {
    		// First clip voids by the printing polygons, as the voids were ignored by the loop above during mutual clipping.
    		voids = diff(voids, surfaces_polygons);
	        // Corners of infill regions, which would not be filled with an extrusion path with a radius of distance_between_surfaces/2
	        Polygons collapsed = diff(
	            surfaces_polygons,
				opening(surfaces_polygons, float(distance_between_surfaces /2), float(distance_between_surfaces / 2 + ClipperSafetyOffset)));
	        //FIXME why the voids are added to collapsed here? First it is expensive, second the result may lead to some unwanted regions being
	        // added if two offsetted void regions merge.
	        // polygons_append(voids, collapsed);
	        ExPolygons extensions = intersection_ex(expand(collapsed, float(distance_between_surfaces)), voids, ApplySafetyOffset::Yes);
	        // Now find an internal infill SurfaceFill to add these extrusions to.
	        SurfaceFill *internal_solid_fill = nullptr;
			unsigned int region_id = 0;
			if (region_internal_infill != -1)
				region_id = region_internal_infill;
			else if (region_solid_infill != -1)
				region_id = region_solid_infill;
			else if (region_some_infill != -1)
				region_id = region_some_infill;
			const LayerRegion& layerm = *layer.regions()[region_id];
	        for (SurfaceFill &surface_fill : surface_fills)
	        	if (surface_fill.surface.surface_type == stInternalSolid && std::abs(layer.height - surface_fill.params.flow.height()) < EPSILON) {
	        		internal_solid_fill = &surface_fill;
	        		break;
	        	}
	        if (internal_solid_fill == nullptr) {
	        	// Produce another solid fill.
		        params.extruder 	 = layerm.region().extruder(frSolidInfill);
                const auto top_pattern = layerm.region().config().top_surface_pattern;
                if(top_pattern == ipMonotonic || top_pattern == ipMonotonicLine)
                    params.pattern = top_pattern;
                else
                    params.pattern 		 = ipRectilinear;
	            params.density 		 = 100.f;
		        params.extrusion_role = erSolidInfill;
		        params.angle 		= float(Geometry::deg2rad(layerm.region().config().solid_infill_direction.value));
                params.rotate_angle   = layerm.region().config().rotate_solid_infill_direction;
		        // calculate the actual flow we'll be using for this infill
				params.flow = layerm.flow(frSolidInfill);
		        params.spacing = params.flow.spacing();
				surface_fills.emplace_back(params);
				surface_fills.back().surface.surface_type = stInternalSolid;
				surface_fills.back().surface.thickness = layer.height;
				surface_fills.back().expolygons = std::move(extensions);
	        } else {
	        	append(extensions, std::move(internal_solid_fill->expolygons));
	        	internal_solid_fill->expolygons = union_ex(extensions);
	        }
		}
    }

    if (layer.object()->config().detect_narrow_internal_solid_infill) {
        ExPolygons lower_internal_areas;
        if (layer.lower_layer != nullptr)
            for (const LayerRegion* region : layer.lower_layer->regions())
                append(lower_internal_areas, to_expolygons(
                    region->fill_surfaces.filter_by_types({stInternal, stInternalVoid})));

        std::vector<SurfaceFill> classified;
        classified.reserve(surface_fills.size());
        for (SurfaceFill& fill : surface_fills) {
            // Material-packing simulations may intentionally use sparse flow for
            // solid surfaces. They are not printable internal-solid fill tasks.
            if (fill.surface.surface_type != stInternalSolid || fill.params.extrusion_role != erSolidInfill) {
                classified.emplace_back(std::move(fill));
                continue;
            }

            ExPolygons regular, concentric, floating;
            for (ExPolygon& area : fill.expolygons) {
                switch (classify_narrow_infill(area, lower_internal_areas)) {
                case NarrowInfillType::Regular:    regular.emplace_back(std::move(area)); break;
                case NarrowInfillType::Concentric: concentric.emplace_back(std::move(area)); break;
                case NarrowInfillType::Floating:   floating.emplace_back(std::move(area)); break;
                }
            }
            fill.expolygons.clear();
            const auto add_group = [&](ExPolygons&& areas, NarrowInfillType type) {
                if (areas.empty())
                    return;
                // Copy the full task, retaining material, thickness and CP's
                // no-overlap/region-group metadata; only change its dispatch.
                SurfaceFill group = fill;
                group.expolygons = std::move(areas);
                if (type == NarrowInfillType::Concentric)
                    group.params.pattern = ipConcentricInternal;
                else if (type == NarrowInfillType::Floating) {
                    group.params.pattern = ipFloatingConcentric;
                    group.params.extrusion_role = erFloatingVerticalShell;
                    group.surface.surface_type = stFloatingVerticalShell;
                }
                classified.emplace_back(std::move(group));
            };
            add_group(std::move(regular), NarrowInfillType::Regular);
            add_group(std::move(concentric), NarrowInfillType::Concentric);
            add_group(std::move(floating), NarrowInfillType::Floating);
        }
        surface_fills = std::move(classified);
    }
	return surface_fills;
}

namespace {

struct LockedZagCachedFlowRegion
{
    Flow       flow;
    ExPolygons expolygons;
};

struct LockedZagCachedSkeletonPart
{
    Surface                              surface;
    ExPolygons                           skeleton_expolygons;
    ExPolygons                           no_overlap_expolygons;
    std::vector<LockedZagCachedFlowRegion> flow_regions;
};

struct LockedZagCachedSurface
{
    const LayerRegion*                    layer_region = nullptr;
    SurfaceFillParams                     params;
    float configured_skeleton_density_percent = 0.f;
    std::vector<LockedZagCachedSkeletonPart> parts;
};

struct LockedZagCachedDensityRegion
{
    float      density = 0.f;
    ExPolygons expolygons;
};

void add_lockedzag_skeleton_metrics(const Polylines& polylines, const Flow& flow,
                                    LockedZagSkeletonMetrics& metrics)
{
    const double flow_mm3_per_mm = flow.mm3_per_mm();
    for (const Polyline& polyline : polylines) {
        const double length_mm = unscale<double>(polyline.length());
        metrics.trajectory_length_mm += length_mm;
        metrics.extrusion_volume_mm3 += length_mm * flow_mm3_per_mm;
    }
}

} // namespace

struct LockedZagSkeletonSimulation::Impl
{
    struct Cache {
        std::once_flag once;
        std::vector<LockedZagCachedSurface> surfaces;
    };
    const Layer* layer;
    BoundingBox bbox;
    double resolution;
    bool include_solid_as_sparse;
    Cache aggregate;
    Cache joint;
};

LockedZagSkeletonSimulation::LockedZagSkeletonSimulation(const Layer& layer, bool include_solid_as_sparse)
    : m_impl(new Impl)
{
    m_impl->layer = &layer;
    m_impl->bbox = layer.object()->bounding_box();
    m_impl->resolution = layer.object()->print()->config().resolution.value;
    m_impl->include_solid_as_sparse = include_solid_as_sparse;
}

// Build only the domains consumed by the requested simulation. The two APIs
// differ in their density key and the coordinate frame used for clipping.
static std::vector<LockedZagCachedSurface> build_skeleton_surfaces(
    const Layer& layer, const BoundingBox& bbox, bool include_solid_as_sparse, bool joint)
{
    // Keep the configured density while building the geometry cache. Candidate
    // densities change line spacing only; the clipped layer regions do not.
    LockedZagSimulationOverride simulation;
    simulation.skeleton_density_percent = 0.f;
    simulation.include_solid_as_sparse   = include_solid_as_sparse;
    LockRegionParam lock_param;
    std::vector<SurfaceFill> surface_fills = group_fills(layer, lock_param, &simulation);

    std::vector<LockedZagCachedDensityRegion> density_regions;
    density_regions.reserve(lock_param.skeleton_density_params.size());
    for (const auto& density_entry : lock_param.skeleton_density_params) {
        LockedZagCachedDensityRegion cached_region;
        cached_region.density    = density_entry.first;
        cached_region.expolygons = union_safety_offset_ex(density_entry.second);
        if (!cached_region.expolygons.empty())
            density_regions.emplace_back(std::move(cached_region));
    }

    std::vector<LockedZagCachedFlowRegion> flow_regions;
    flow_regions.reserve(lock_param.skeleton_flow_params.size());
    for (const auto& flow_entry : lock_param.skeleton_flow_params) {
        LockedZagCachedFlowRegion cached_region;
        cached_region.flow       = flow_entry.first;
        cached_region.expolygons = union_safety_offset_ex(flow_entry.second);
        if (!cached_region.expolygons.empty())
            flow_regions.emplace_back(std::move(cached_region));
    }

    const Print& print = *layer.object()->print();
    const bool solid_skeleton = joint && print.has_prime_volume_solid_skeleton() && layer.id() >= 2;
    const bool use_sparse_key = !joint || automatic_no_wipe_tower_mode_enabled(print);
    std::vector<LockedZagCachedSurface> surfaces;
    surfaces.reserve(surface_fills.size());
    for (const SurfaceFill& surface_fill : surface_fills) {
        if (surface_fill.params.pattern != ipLockedZag ||
            surface_fill.params.extrusion_role != erInternalInfill ||
            surface_fill.region_id >= layer.regions().size())
            continue;

        LockedZagCachedSurface cached_surface;
        cached_surface.layer_region = layer.regions()[surface_fill.region_id];
        cached_surface.params       = surface_fill.params;
        cached_surface.configured_skeleton_density_percent = float(
            cached_surface.layer_region->region().config().minimum_skeleton_infill_density.value);
        cached_surface.parts.reserve(surface_fill.expolygons.size());
        const bool mirror = joint && surface_fill.params.symmetric_infill_y_axis;
        coord_t axis = 0;
        if (mirror) {
            std::unique_ptr<Fill> outer(Fill::new_from_type(ipLockedZag));
            outer->set_bounding_box(bbox);
            axis = outer->extended_object_bounding_box().center().x();
        }
        const float density_key = solid_skeleton ? 1.f : float(0.01 *
            (use_sparse_key ? surface_fill.params.density : cached_surface.configured_skeleton_density_percent));
        const auto density_region = std::find_if(density_regions.begin(), density_regions.end(),
            [density_key](const auto& region) { return std::abs(region.density - density_key) <= EPSILON; });

        for (const ExPolygon& expoly : surface_fill.expolygons) {
            ExPolygons source{expoly};
            if (mirror)
                source.front().symmetric_y(axis);
            ExPolygons skeleton = offset_ex(source, -double(surface_fill.params.skin_infill_depth));
            if (density_region != density_regions.end())
                skeleton = intersection_ex(density_region->expolygons, skeleton);
            skeleton = intersection_ex(offset_ex(skeleton, double(surface_fill.params.infill_lock_depth)), source);
            if (skeleton.empty())
                continue;

            LockedZagCachedSkeletonPart cached_part;
            cached_part.surface = surface_fill.surface;
            cached_part.surface.surface_type = stInternal;
            cached_part.surface.expolygon = expoly;
            cached_part.skeleton_expolygons = std::move(skeleton);
            cached_part.no_overlap_expolygons = intersection_ex(
                surface_fill.no_overlap_expolygons, ExPolygons{expoly}, ApplySafetyOffset::Yes);

            // Joint fillers mirror the output back before flow clipping.
            ExPolygons mirrored_output;
            if (mirror) {
                mirrored_output = cached_part.skeleton_expolygons;
                for (ExPolygon& part : mirrored_output)
                    part.symmetric_y(axis);
            }
            const auto& output_domain = mirror ? mirrored_output : cached_part.skeleton_expolygons;
            for (const LockedZagCachedFlowRegion& flow_region : flow_regions) {
                ExPolygons clipped = intersection_ex(flow_region.expolygons, output_domain);
                if (!clipped.empty())
                    cached_part.flow_regions.push_back({flow_region.flow, std::move(clipped)});
            }

            cached_surface.parts.emplace_back(std::move(cached_part));
        }

        if (!cached_surface.parts.empty())
            surfaces.emplace_back(std::move(cached_surface));
    }
    return surfaces;
}

LockedZagSkeletonSimulation::~LockedZagSkeletonSimulation() = default;

LockedZagSkeletonGroupsByRegion LockedZagSkeletonSimulation::simulate_groups_impl(
    float skeleton_density_percent, bool joint_density_planning, const LayerRegion* only_region) const
{
    LockedZagSkeletonGroupsByRegion result;
    if (!m_impl || m_impl->layer == nullptr)
        return result;

    const Layer& layer = *m_impl->layer;
    const float requested_density = std::clamp(skeleton_density_percent, 0.f, 100.f);
    const PrintConfig& print_config = layer.object()->print()->config();
    const PrintObjectConfig& print_object_config = layer.object()->config();

    // A simulator can be shared by parallel callers. Publish a complete,
    // immutable cache once per requested API, independent of trial density.
    auto& cache = joint_density_planning ? m_impl->joint : m_impl->aggregate;
    std::call_once(cache.once, [&] {
        cache.surfaces = build_skeleton_surfaces(layer, m_impl->bbox, m_impl->include_solid_as_sparse, joint_density_planning);
    });
    for (const LockedZagCachedSurface& cached_surface : cache.surfaces) {
        const LayerRegion* layer_region = cached_surface.layer_region;
        if (layer_region == nullptr || (only_region != nullptr && layer_region != only_region))
            continue;

        std::unique_ptr<Fill> skeleton_f(
            Fill::new_from_type(cached_surface.params.skeleton_pattern));
        if (!skeleton_f)
            continue;
        skeleton_f->set_bounding_box(m_impl->bbox);
        skeleton_f->layer_id        = layer.id();
        skeleton_f->z               = layer.print_z;
        skeleton_f->angle           = cached_surface.params.angle;
        skeleton_f->spacing         = cached_surface.params.spacing;
        skeleton_f->overlap         = 0.;
        const float effective_density = joint_density_planning ?
            std::max({cached_surface.params.density, cached_surface.configured_skeleton_density_percent, requested_density}) :
            std::max(cached_surface.params.density, requested_density);
        // Match FillLockedZag's inner skeleton filler. copy_fill_data() keeps the
        // default rotation mode and copies the outer link limit, which is zero
        // when Layer::make_fills() creates the outer LockedZag filler.
        skeleton_f->link_max_length = 0;
        skeleton_f->loop_clipping   = coord_t(scale_(layer_region->region().config().seam_gap.get_abs_value(
            cached_surface.params.flow.nozzle_diameter())));
        if (print_config.flush_into_solid_skeleton.value || cached_surface.params.solid_skeleton_wipe_path)
            // LockedZag adds another 90 degrees to the skeleton pattern.
            skeleton_f->angle = float(M_PI / 2.);

        FillParams params;
        params.density                  = float(0.01 * effective_density);
        params.multiline                = cached_surface.params.multiline;
        params.dont_adjust              = false;
        params.anchor_length            = cached_surface.params.anchor_length;
        params.anchor_length_max        = cached_surface.params.anchor_length_max;
        params.resolution               = m_impl->resolution;
        params.use_arachne              = false;
        params.layer_height             = layer_region->layer()->height;
        params.lateral_lattice_angle_1  = cached_surface.params.lateral_lattice_angle_1;
        params.lateral_lattice_angle_2  = cached_surface.params.lateral_lattice_angle_2;
        params.infill_overhang_angle    = cached_surface.params.infill_overhang_angle;
        params.flow                     = cached_surface.params.flow;
        params.extrusion_role           = erInternalInfill;
        params.using_internal_flow      = true;
        params.enable_gap_fill          = cached_surface.params.enable_gap_fill;
        params.solid_skeleton_wipe_path = false;
        params.solid_skeleton_start_corner = 0;
        params.no_extrusion_overlap     = cached_surface.params.overlap;
        params.config                   = &layer_region->region().config();
        params.pattern                  = ipLockedZag;
        params.locked_zag               = true;
        params.infill_lock_depth        = cached_surface.params.infill_lock_depth;
        params.skin_infill_depth        = cached_surface.params.skin_infill_depth;

        if (layer.id() % 2 == 0)
            params.horiz_move -= cached_surface.params.infill_shift_step * (layer.id() / 2);
        else
            params.horiz_move += cached_surface.params.infill_shift_step * (layer.id() / 2);
        if (cached_surface.params.skeleton_pattern != ipCrossZag)
            params.horiz_move = 0;
        params.symmetric_infill_y_axis = cached_surface.params.symmetric_infill_y_axis;
        const coord_t symmetric_axis = skeleton_f->extended_object_bounding_box().center().x();

        auto& groups = result[layer_region];
        for (const LockedZagCachedSkeletonPart& cached_part : cached_surface.parts) {
            // One native fill_surface_extrusion call publishes ONE skeleton root.
            // Offset islands and flow subregions below are not independent bins.
            LockedZagSkeletonMetrics metrics;
            bool complete_group_valid = true;
            skeleton_f->no_overlap_expolygons = cached_part.no_overlap_expolygons;
            for (const ExPolygon& skeleton_expoly : cached_part.skeleton_expolygons) {
                Surface skeleton_surface = cached_part.surface;
                skeleton_surface.expolygon = skeleton_expoly;
                if (params.symmetric_infill_y_axis) {
                    params.symmetric_y_axis = symmetric_axis;
                    if (!joint_density_planning)
                        skeleton_surface.expolygon.symmetric_y(params.symmetric_y_axis);
                }

                // Fill may adjust spacing for a full-density request.
                skeleton_f->spacing = cached_surface.params.spacing;
                Polylines skeleton_lines;
                try {
                    skeleton_lines = skeleton_f->fill_surface(&skeleton_surface, params);
                } catch (InfillFailedException&) {
                    if (joint_density_planning) {
                        // The native outer catch precedes skeleton publication.
                        // An earlier island cannot rescue a failed complete root.
                        complete_group_valid = false;
                        break;
                    }
                    continue;
                }

                for (const LockedZagCachedFlowRegion& flow_region : cached_part.flow_regions) {
                    const Polylines clipped_lines = intersection_pl(
                        skeleton_lines, flow_region.expolygons);
                    if (!joint_density_planning) {
                        add_lockedzag_skeleton_metrics(clipped_lines, flow_region.flow, metrics);
                        continue;
                    }
                    for (const Polyline& line : clipped_lines) {
                        // Native append ignores invalid polylines. Every accepted
                        // leaf must independently satisfy pure positive-E credit.
                        if (!line.is_valid())
                            continue;
                        // The formal plan sees optimized motion. Use the same
                        // fitting policy on a private trial path before valuing
                        // a density candidate; never measure its mirror chords.
                        ExtrusionPath trial(erInternalInfill, flow_region.flow.mm3_per_mm(),
                            float(flow_region.flow.width()), float(flow_region.flow.height()));
                        trial.polyline = line;
                        trial.set_locked_zag_skeleton(true);
                        if (print_config.enable_arc_fitting && !print_config.spiral_mode)
                            layer_region->simplify_path(&trial);
                        const double length = FlushReceiver::receiver_motion_length(trial.polyline);
                        const double mm3_per_mm = flow_region.flow.mm3_per_mm();
                        const float width = float(flow_region.flow.width());
                        const float height = float(flow_region.flow.height());
                        if (!std::isfinite(length) || length <= 0. ||
                            !std::isfinite(mm3_per_mm) || mm3_per_mm <= 0. ||
                            !std::isfinite(width) || width <= 0.f || !std::isfinite(height) || height <= 0.f) {
                            complete_group_valid = false;
                            break;
                        }
                        // Match the formal collector's per-leaf E5 bound. The
                        // volume stays geometric: the allocator applies flow and
                        // incoming filament area to this SAME proved count later.
                        // A failed count invalidates the complete root, not merely
                        // this leaf; a valid prefix cannot hide an overflow.
                        if (!FlushReceiver::accumulate_receiver_e_quantization_steps(
                                FlushReceiver::receiver_motion_point_count(trial.polyline), metrics.e_quantization_steps)) {
                            complete_group_valid = false;
                            break;
                        }
                        metrics.trajectory_length_mm += length;
                        metrics.extrusion_volume_mm3 += length * mm3_per_mm - FlushReceiver::receiver_motion_rounding_loss(trial);
                    }
                    if (!complete_group_valid)
                        break;
                }
                if (!complete_group_valid)
                    break;
            }
            if (!joint_density_planning || (complete_group_valid &&
                std::isfinite(metrics.trajectory_length_mm) && metrics.trajectory_length_mm > 0. &&
                std::isfinite(metrics.extrusion_volume_mm3) && metrics.extrusion_volume_mm3 > 0. &&
                metrics.e_quantization_steps != 0))
                groups.emplace_back(metrics);
        }
    }

    return result;
}

LockedZagSkeletonGroupsByRegion LockedZagSkeletonSimulation::simulate_groups(float skeleton_density_percent, const LayerRegion* only_region) const
{
    return simulate_groups_impl(skeleton_density_percent, true, only_region);
}

LockedZagSkeletonMetricsByRegion LockedZagSkeletonSimulation::simulate(float skeleton_density_percent, const LayerRegion* only_region) const
{
    LockedZagSkeletonMetricsByRegion result;
    for (const auto& region_groups : simulate_groups_impl(skeleton_density_percent, false, only_region)) {
        auto& total = result[region_groups.first];
        for (const LockedZagSkeletonMetrics& group : region_groups.second) {
            total.trajectory_length_mm += group.trajectory_length_mm;
            total.extrusion_volume_mm3 += group.extrusion_volume_mm3;
        }
    }
    return result;
}

LockedZagSkeletonMetricsByRegion simulate_layer_filament_wipe_locked_zag(
    const Layer& layer, float skeleton_density_percent)
{
    LockedZagSimulationOverride simulation;
    simulation.skeleton_density_percent = std::clamp(skeleton_density_percent, 0.f, 100.f);

    LockRegionParam lock_param;
    std::vector<SurfaceFill> surface_fills = group_fills(layer, lock_param, &simulation);
    const BoundingBox bbox = layer.object()->bounding_box();
    const double resolution = layer.object()->print()->config().resolution.value;
    LockedZagSkeletonMetricsByRegion result;

    for (SurfaceFill& surface_fill : surface_fills) {
        if (surface_fill.surface.surface_type != stInternal ||
            surface_fill.params.pattern != ipLockedZag ||
            surface_fill.params.extrusion_role != erInternalInfill)
            continue;

        std::unique_ptr<Fill> filler(Fill::new_from_type(ipLockedZag));
        filler->set_bounding_box(bbox);
        filler->set_bounding_box_height(layer.object()->height());
        filler->layer_id = layer.id();
        filler->z = layer.print_z;
        filler->angle = surface_fill.params.angle;
        filler->rotate_angle = surface_fill.params.rotate_angle;
        filler->print_config = &layer.object()->print()->config();
        filler->print_object_config = &layer.object()->config();

        const LayerRegion* layer_region = layer.regions()[surface_fill.region_id];
        double link_max_length = 0.;
        if (!surface_fill.params.bridge && surface_fill.params.density > 80.)
            link_max_length = 3. * filler->spacing;
        filler->link_max_length = coord_t(scale_(link_max_length));
        filler->loop_clipping = coord_t(scale_(layer_region->region().config().seam_gap.get_abs_value(
            surface_fill.params.flow.nozzle_diameter())));

        FillParams params;
        params.density = float(0.01 * surface_fill.params.density);
        params.multiline = surface_fill.params.multiline;
        params.dont_adjust = false;
        params.anchor_length = surface_fill.params.anchor_length;
        params.anchor_length_max = surface_fill.params.anchor_length_max;
        params.resolution = resolution;
        params.use_arachne = false;
        params.layer_height = layer_region->layer()->height;
        params.lateral_lattice_angle_1 = surface_fill.params.lateral_lattice_angle_1;
        params.lateral_lattice_angle_2 = surface_fill.params.lateral_lattice_angle_2;
        params.infill_overhang_angle = surface_fill.params.infill_overhang_angle;
        params.flow = surface_fill.params.flow;
        params.extrusion_role = surface_fill.params.extrusion_role;
        params.using_internal_flow = true;
        params.enable_gap_fill = surface_fill.params.enable_gap_fill;
        params.solid_skeleton_wipe_path = false;
        params.solid_skeleton_start_corner = 0;
        params.no_extrusion_overlap = surface_fill.params.overlap;
        params.config = &layer_region->region().config();
        params.pattern = ipLockedZag;
        params.locked_zag = true;
        params.infill_lock_depth = surface_fill.params.infill_lock_depth;
        params.skin_infill_depth = surface_fill.params.skin_infill_depth;
        params.skin_inside_out = automatic_no_wipe_tower_model_receiving_enabled(*layer.object()->print(), *layer.object());
        filler->set_lock_region_param(lock_param);
        filler->set_skin_and_skeleton_pattern(surface_fill.params.skin_pattern,
                                              surface_fill.params.skeleton_pattern);

        if (layer.id() % 2 == 0)
            params.horiz_move -= surface_fill.params.infill_shift_step * (layer.id() / 2);
        else
            params.horiz_move += surface_fill.params.infill_shift_step * (layer.id() / 2);
        params.symmetric_infill_y_axis = surface_fill.params.symmetric_infill_y_axis;

        ExtrusionEntityCollection simulated_entities;
        for (ExPolygon& expoly : surface_fill.expolygons) {
            filler->no_overlap_expolygons = intersection_ex(
                surface_fill.no_overlap_expolygons, ExPolygons{expoly}, ApplySafetyOffset::Yes);
            if (params.symmetric_infill_y_axis) {
                params.symmetric_y_axis = filler->extended_object_bounding_box().center().x();
                expoly.symmetric_y(params.symmetric_y_axis);
            }

            filler->spacing = surface_fill.params.spacing;
            surface_fill.surface.expolygon = std::move(expoly);
            filler->fill_surface_extrusion(&surface_fill.surface, params, simulated_entities.entities);
        }

        LockedZagSkeletonMetrics& metrics = result[layer_region];
        for (const ExtrusionEntity* entity : simulated_entities.entities) {
            if (entity == nullptr)
                continue;
            // Skin is a protective model feature, never purge capacity.
            if (entity->role() != erInternalInfill)
                continue;
            Polylines paths;
            entity->collect_polylines(paths);
            double path_length_mm = 0.;
            for (const Polyline& polyline : paths)
                path_length_mm += unscale<double>(polyline.length());
            metrics.trajectory_length_mm += path_length_mm;
            metrics.extrusion_volume_mm3 += entity->total_volume();
        }
    }

    return result;
}

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
void export_group_fills_to_svg(const char *path, const std::vector<SurfaceFill> &fills)
{
    BoundingBox bbox;
    for (const auto &fill : fills)
        for (const auto &expoly : fill.expolygons)
            bbox.merge(get_extents(expoly));
    Point legend_size = export_surface_type_legend_to_svg_box_size();
    Point legend_pos(bbox.min(0), bbox.max(1));
    bbox.merge(Point(std::max(bbox.min(0) + legend_size(0), bbox.max(0)), bbox.max(1) + legend_size(1)));

    SVG svg(path, bbox);
    const float transparency = 0.5f;
    for (const auto &fill : fills)
        for (const auto &expoly : fill.expolygons)
            svg.draw(expoly, surface_type_to_color_name(fill.surface.surface_type), transparency);
    export_surface_type_legend_to_svg(svg, legend_pos);
    svg.Close();
}
#endif

// The sparse generator consumes the local groups (including their polygons).
static Polylines sparse_infill_polylines_for_anchoring(const Layer& layer, std::vector<SurfaceFill> surface_fills,
    FillAdaptive::Octree* adaptive_fill_octree, FillAdaptive::Octree* support_fill_octree,
    FillLightning::Generator* lightning_generator, const Point& offset);

static FloatingShellSupport floating_shell_support(const Layer& layer, const Point& offset)
{
    FloatingShellSupport result;
    const Layer* lower = layer.lower_layer;
    if (lower == nullptr)
        return result;

    for (const LayerRegion* region : lower->regions())
        append(result.unsupported_areas, to_expolygons(
            region->fill_surfaces.filter_by_types({stInternal, stInternalVoid})));
    result.unsupported_areas = shrink_ex(union_ex(result.unsupported_areas), SCALED_EPSILON);

    result.unsupported_bounds = get_extents(result.unsupported_areas);

    // The existing bridge-anchoring helper subtracts raft layers, whereas CP's
    // printed infill uses the absolute layer id. Do not use a shifted pattern
    // as an anchor; the area mask still provides conservative supported starts.
    if (lower->object()->get_layer(0)->id() != 0)
        return result;

    LockRegionParam unused_lock_params;
    std::vector<SurfaceFill> lower_fills = group_fills(*lower, unused_lock_params);
    for (const SurfaceFill& fill : lower_fills) {
        // These patterns require generator context or CP-specific parameters
        // that the anchoring helper does not reproduce. Keep area-based support
        // rather than presenting approximate lines as reliable footholds.
        switch (fill.params.pattern) {
        case ipAdaptiveCubic: case ipSupportCubic: case ipLightning:
        case ipField: case ipLockedZag: case ipZigZag: case ipCrossZag:
        case ipGradualTpmsG: case ipGradualTpmsD: case ipGradualTpmsFK:
            return result;
        default: break;
        }
    }
    if (lower->regions().empty())
        return result;
    double reference_width = 0.;
    for (const LayerRegion* region : lower->regions())
        reference_width += region->flow(frInfill).scaled_width();
    reference_width /= lower->regions().size();
    const Polylines lines = sparse_infill_polylines_for_anchoring(*lower, std::move(lower_fills), nullptr, nullptr, nullptr, offset);
    result.sparse_footprints = union_(Slic3r::offset(lines, float(reference_width / 2.)));
    return result;
}

// friend to Layer
bool NativeFillContext::fill_one(Fill &pattern, Surface &surface, const FillParams &params,
                                 ExtrusionEntityCollection &out) const
{
    // Some generators append more than one collection. Discard all partial
    // paths of this face on failure, leaving previously completed faces intact.
    ExtrusionEntityCollection staged;
    try {
        pattern.fill_surface_extrusion(&surface, params, staged.entities);
    } catch (const InfillFailedException &) {
        if (throw_if_canceled) throw_if_canceled();
        if (!failed_surfaces || bridge_scan != BridgeScan::Normal) throw;
        if (params.symmetric_infill_y_axis)
            surface.expolygon.symmetric_y(params.symmetric_y_axis);
        failed_surfaces->emplace_back(std::move(surface.expolygon));
        return false;
    }
    out.append(std::move(staged.entities));
    return true;
}

void Layer::make_fills(FillAdaptive::Octree* adaptive_fill_octree, FillAdaptive::Octree* support_fill_octree, const Point offset, FillLightning::Generator* lightning_generator, const NativeFillContext* native)
{
    const auto check_cancel = [print = this->object()->print(), native] {
        if (native && native->throw_if_canceled)
            native->throw_if_canceled();
        if (print->canceled())
            throw CanceledException();
    };
    check_cancel();
	for (LayerRegion *layerm : m_regions)
	{
		layerm->fills.clear();
		layerm->skeleton_flush_density_replaced = false;
	}


#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
//	this->export_region_fill_surfaces_to_svg_debug("10_fill-initial");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
    LockRegionParam lock_param;
    std::vector<SurfaceFill>     surface_fills = group_fills(*this, lock_param, nullptr, native);
	const Slic3r::BoundingBox bbox 			= this->object()->bounding_box();
	const auto                resolution 	= this->object()->print()->config().resolution.value;

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
	{
		static int iRun = 0;
		export_group_fills_to_svg(debug_out_path("Layer-fill_surfaces-10_fill-final-%d.svg", iRun ++).c_str(), surface_fills);
	}
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

    std::shared_ptr<const FloatingShellSupport> floating_support;
    for (SurfaceFill &surface_fill : surface_fills) {
        // Create the filler object.
        const bool native_monotonic_top = native && surface_fill.params.pattern == ipMonotonicLine &&
            surface_fill.params.extrusion_role == erTopSolidInfill && !surface_fill.params.bridge;
        std::unique_ptr<Fill> f(native_monotonic_top ? static_cast<Fill *>(new FillMonotonicLineWGapFill()) :
                                  Fill::new_from_type(surface_fill.params.pattern));
        if (auto *hilbert = dynamic_cast<FillHilbertCurve *>(f.get()))
            hilbert->set_cancel_callback(check_cancel);
        f->set_bounding_box(bbox);
        f->set_bounding_box_height(this->object()->height());
        f->layer_id = this->id();
        f->z 		= this->print_z;
        f->angle 	= surface_fill.params.angle;
        f->rotate_angle      = surface_fill.params.rotate_angle;
        f->adapt_fill_octree   = (surface_fill.params.pattern == ipSupportCubic) ? support_fill_octree : adaptive_fill_octree;
        if (surface_fill.params.pattern == ipField)
            f->field_sdf_grid = this->object()->field_sdf_grid_ptr();
        if (surface_fill.params.pattern == ipZigZag) {
            if (f->layer_id % 2 == 0)
                f->angle -= surface_fill.params.infill_rotate_step * (f->layer_id / 2);
            else
                f->angle += surface_fill.params.infill_rotate_step * (f->layer_id / 2);
        }
        f->print_config        = &this->object()->print()->config();
        f->print_object_config = &this->object()->config();
        if (surface_fill.params.pattern == ipFloatingConcentric) {
            if (!floating_support)
                floating_support = std::make_shared<const FloatingShellSupport>(floating_shell_support(*this, offset));
            static_cast<FillFloatingConcentric*>(f.get())->lower_support = floating_support;
        }
        //this->object()->con

        LayerRegion* layerm = this->m_regions[surface_fill.region_id];
        //creality for zero linewidth
        const PrintConfig &print_config = this->object()->print()->config();
        const size_t nozzle_index = resolve_flow_nozzle_index(*this->object()->print(), layerm->region().extruder(frInfill));
        const double nozzle_diameter = print_config.nozzle_diameter.get_at(nozzle_index);
        double sparse_infill_line_width = native ? native->sparse_line_width :
            nozzle_variant_abs_value(layerm->region().config().sparse_infill_line_width, nozzle_index, nozzle_diameter);
        if (!native && multi_nozzle_diameter_mode_enabled(print_config))
            sparse_infill_line_width = resolve_model_flow_width(*this->object(), layerm->region(), frInfill, false)
                .flow(float(this->height)).width();
        if(sparse_infill_line_width == 0.0)
            sparse_infill_line_width = nozzle_diameter;
        double infill_line_distance = layerm->region().config().sparse_infill_density <= 0 ? 4.6 : sparse_infill_line_width * 100.0 / layerm->region().config().sparse_infill_density;

		if (surface_fill.params.pattern == ipLightning)
            dynamic_cast<FillLightning::Filler*>(f.get())->generator = lightning_generator;
        else if (surface_fill.params.pattern == ipCross || surface_fill.params.pattern == ipCross3d)
        {
            auto boundingbox =this->object()->bounding_box();
            dynamic_cast<FillCross*>(f.get())->set_cross_fill_provider(boundingbox, offset, surface_fill.params.pattern, infill_line_distance * 1000.0f, sparse_infill_line_width * 1000.0f);
        }
        else if (surface_fill.params.pattern == ipquarter_cubic || surface_fill.params.pattern == iptetrahedral)
        {
            Vec3crd center = this->object()->size();
            Point _offset = offset;

            dynamic_cast<FillQuarter*>(f.get())->setOrigin(surface_fill.params.pattern,Point(center.x()/2.0, center.y()/2.0), _offset, slice_z *1000.0f, infill_line_distance * 1000.0f, sparse_infill_line_width * 1000.0f);
        }

        // calculate flow spacing for infill pattern generation
        bool using_internal_flow = ! surface_fill.surface.is_solid() && ! surface_fill.params.bridge;
        double link_max_length = 0.;
        if (! surface_fill.params.bridge) {
#if 0
            link_max_length = layerm.region()->config().get_abs_value(surface.is_external() ? "external_fill_link_max_length" : "fill_link_max_length", flow.spacing());
//            printf("flow spacing: %f,  is_external: %d, link_max_length: %lf\n", flow.spacing(), int(surface.is_external()), link_max_length);
#else
            if (surface_fill.params.density > 80.) // 80%
                link_max_length = 3. * f->spacing;
#endif
        }

        // Maximum length of the perimeter segment linking two infill lines.
        f->link_max_length = (coord_t)scale_(link_max_length);
        // Used by the concentric infill pattern to clip the loops to create extrusion paths.
        f->loop_clipping = coord_t(scale_(layerm->region().config().seam_gap.get_abs_value(surface_fill.params.flow.nozzle_diameter())));

        // apply half spacing using this flow's own spacing and generate infill
        FillParams params;
        params.density 		     = float(0.01 * surface_fill.params.density);
        params.multiline         = surface_fill.params.multiline;
		params.dont_adjust		 = native && surface_fill.params.bridge; // Preserve the resolved bridge cross-section.
        params.anchor_length     = surface_fill.params.anchor_length;
		params.anchor_length_max = surface_fill.params.anchor_length_max;
		params.resolution        = resolution;
        params.use_arachne       = surface_fill.params.pattern == ipConcentric || surface_fill.params.pattern == ipConcentricInternal || surface_fill.params.pattern == ipFloatingConcentric;
        params.layer_height      = layerm->layer()->height;
        params.nozzle_diameter_override = native ? native->flow.nozzle_diameter() : 0.;
        params.propagate_fill_failure = native != nullptr;
        params.lateral_lattice_angle_1   = surface_fill.params.lateral_lattice_angle_1;
        params.lateral_lattice_angle_2   = surface_fill.params.lateral_lattice_angle_2;
        params.infill_overhang_angle   = surface_fill.params.infill_overhang_angle;

		// BBS
		params.flow = surface_fill.params.flow;
		params.extrusion_role = surface_fill.params.extrusion_role;
		params.using_internal_flow = using_internal_flow;
        params.enable_gap_fill = surface_fill.params.enable_gap_fill;
        params.solid_skeleton_wipe_path = surface_fill.params.solid_skeleton_wipe_path;
        params.solid_skeleton_start_corner = surface_fill.params.solid_skeleton_start_corner;
		params.no_extrusion_overlap = surface_fill.params.overlap;

        params.config       = &layerm->region().config();
        auto& region_config = layerm->region().config();
        params.pattern      = surface_fill.params.pattern;

        //ConfigOptionFloats rotate_angles;
        //const std::string  search_string = "/NnZz$LlUuQq~^|#";
        //std::string        v(params.extrusion_role == erInternalInfill ? "0,0" : region_config.solid_infill_rotate_template.value);
        //if (regex_search(v, std::regex("[+\\-%*@\'\"cmSODMR" + search_string + "]"))) { // template metalanguage of rotating infill
        //    std::regex                 del("[\\s,]+");
        //    std::sregex_token_iterator it(v.begin(), v.end(), del, -1);
        //    std::vector<std::string>   tk;
        //    std::sregex_token_iterator end;
        //    while (it != end) {
        //        tk.push_back(*it++);
        //    }
        //    int               t            = 0;
        //    int               repeats      = 0;
        //    double            angle        = 0;
        //    double            angle_add    = 0;
        //    double            angle_steps  = 1;
        //    double            angle_start  = 0;
        //    double            limit_fill_z = this->object()->get_layer(0)->bottom_z();
        //    double            start_fill_z = limit_fill_z;
        //    bool              _noop        = false;
        //    auto              solid        = std::string::npos; // -1 - sparse,  0 - native (D), 1 - internal solid (S), 2 - concentric (O), 3 - monotonic (M), 4 - rectilinear (R)           
        //    auto              fill_form    = std::string::npos;
        //    bool              _absolute    = false;
        //    bool              _negative    = false;
        //    std::vector<bool> stop(tk.size(), false);

        //    for (int i = 0; i <= this->id(); i++) {
        //        double fill_z = this->object()->get_layer(i)->bottom_z();

        //        if (limit_fill_z < this->object()->get_layer(i)->slice_z) {
        //            if (repeats) { // if repeats >0 then restore parameters for new iteration
        //                limit_fill_z += limit_fill_z - start_fill_z;
        //                start_fill_z = fill_z;
        //                repeats--;
        //            } else {
        //                start_fill_z = fill_z;
        //                limit_fill_z = this->object()->get_layer(i)->print_z;
        //                solid        = std::string::npos;
        //                fill_form    = std::string::npos;
        //                do {
        //                    if (!stop[t]) {
        //                        _noop       = false;
        //                        _absolute   = false;
        //                        _negative   = false;
        //                        angle_start += angle_add;
        //                        angle_add   = 0;
        //                        angle_steps = 1;
        //                        repeats     = 1;
        //                        if (tk[t].find('!') != std::string::npos) // this is an one-time instruction
        //                            stop[t] = true;

        //                        char* cs = &tk[t][0];

        //                        if ((cs[0] >= '0' && cs[0] <= '9') && !(cs[0] == '+' || cs[0] == '-')) // absolute/relative
        //                            _absolute = true;

        //                        angle_add = strtod(cs, &cs);        // read angle parameter

        //                        if (cs[0] == '%') {                 // percentage of angles
        //                            angle_add *= 3.6;
        //                            cs = &cs[1];
        //                        }

        //                        int tit = tk[t].find('*');
        //                        if (tit != std::string::npos)                   // overall angle_cycles
        //                            repeats = strtol(&tk[t][tit + 1], &cs, 0);

        //                        if (repeats) {                                  // run if overall cycles greater than 0
        //                            solid = std::string("DSOMR").find(cs[0]);   // solid infill
        //                            if (solid != std::string::npos) 
        //                                cs = &cs[1];

        //                            if (cs[0] == 'B') {
        //                                angle_steps = this->object()->print()->default_region_config().bottom_shell_layers.value;
        //                            } else if (cs[0] == 'T') {
        //                                angle_steps = this->object()->print()->default_region_config().top_shell_layers.value;
        //                            } else {
        //                                fill_form = search_string.find(cs[0]);
        //                                if (fill_form != std::string::npos)
        //                                    cs = &cs[1];

        //                                _negative = (cs[0] == '-'); // negative parameter
        //                                angle_steps = abs(strtod(cs, &cs));

        //                                if (angle_steps && cs[0] != '\0' && cs[0] != '!') {
        //                                    if (cs[0] == '%')       // value in the percents of fill_z
        //                                        limit_fill_z = angle_steps * this->object()->height() * 1e-8;
        //                                    else if (cs[0] == '#')  // value in the feet
        //                                        limit_fill_z = angle_steps * this->object()->config().layer_height;
        //                                    else if (cs[0] == '\'') // value in the feet
        //                                        limit_fill_z = angle_steps * 12 * 25.4;
        //                                    else if (cs[0] == '\"') // value in the inches
        //                                        limit_fill_z = angle_steps * 25.4;
        //                                    else if (cs[0] == 'c')  // value in centimeters
        //                                        limit_fill_z = angle_steps * 10.;
        //                                    else if (cs[0] == 'm')
        //                                        if (cs[1] == 'm') { // value in the millimeters
        //                                            limit_fill_z = angle_steps * 1.;
        //                                        } else              // value in the meters
        //                                            limit_fill_z = angle_steps * 1000.;
        //                                    limit_fill_z += fill_z;
        //                                    angle_steps = 0; // limit_fill_z has already count
        //                                } 
        //                            }
        //                            if (angle_steps) {       // if limit_fill_z does not setting by lenght method. Get count the layer id above model height
        //                                if (fill_form == std::string::npos && !_absolute) 
        //                                    angle_add     *= (int) angle_steps;
        //                                int idx       = i + std::max(angle_steps - 1, 0.);
        //                                int sdx       = std::max(0, idx - (int) this->object()->layers().size());
        //                                idx           = std::min(idx, (int) this->object()->layers().size() - 1);
        //                                limit_fill_z  = this->object()->get_layer(idx)->print_z + sdx * this->object()->config().layer_height;
        //                            } 
        //                            repeats = std::max(--repeats, 0);
        //                        } else 
        //                            _noop = true;   // set the dumb cycle
        //                        if (_absolute) {    // is absolute
        //                            angle_start = angle_add;
        //                            angle_add   = 0;
        //                        }
        //                    }
        //                    if (++t >= tk.size())
        //                        t = 0;
        //                } while (std::all_of(stop.begin(), stop.end(), [](bool v) { return v; }) ? false :
        //                             (t ? _noop : false) || stop[t]); // if this is a dumb instruction which never reaprated twice
        //            }
        //        }
        //        double top_z    = this->object()->get_layer(i)->print_z;
        //        double negvalue = (_negative ? limit_fill_z - top_z : top_z - start_fill_z) / (limit_fill_z - start_fill_z);

        //        switch (fill_form) {
        //        case 0: break;                                                  // /-joint, linear
        //        case 1: negvalue -= sin(negvalue * PI * 2.) / (PI * 2.); break; // N-joint, sinus, vertical start
        //        case 2: negvalue -= sin(negvalue * PI * 2.) / (PI * 4.); break; // n-joint, sinus, vertical start, lazy
        //        case 3: negvalue += sin(negvalue * PI * 2.) / (PI * 2.); break; // Z-joint, sinus, horizontal start
        //        case 4: negvalue += sin(negvalue * PI * 2.) / (PI * 4.); break; // z-joint, sinus, horizontal start, lazy
        //        case 5: negvalue = asin(negvalue * 2. - 1.) / PI + 0.5; break;  // $-joint, arcsin
        //        case 6: negvalue = sin(negvalue * PI / 2.); break;              // L-joint, quarter of circle, horizontal start
        //        case 7: negvalue = 1. - cos(negvalue * PI / 2.); break;         // l-joint, quarter of circle, vertical start
        //        case 8: negvalue = 1. - pow(1. - negvalue, 2); break;           // U-joint, squared, x2
        //        case 9: negvalue = pow(1 - negvalue, 2); break;                 // u-joint, squared, x2 inverse
        //        case 10: negvalue = 1. - pow(1. - negvalue, 3); break;          // Q-joint, cubic, x3
        //        case 11: negvalue = pow(1. - negvalue, 3); break;               // q-joint, cubic, x3 inverse
        //        case 12: negvalue = (double) rand() / RAND_MAX; break;          // ~-joint, random, fill the whole angle
        //        case 13: negvalue += (double) rand() / RAND_MAX - 0.5; break;   // ^-joint, pseudorandom, disperse at middle line
        //        case 14: negvalue = 0.5; break;                                 // |-joint, like #-joint but placed at middle angle
        //        case 15: negvalue = _negative ? 0. : 1.; break;                 // #-joint, vertical at the end angle
        //        }
        //        angle = angle_start + angle_add * negvalue;
        //    }
        //    if (solid != std::string::npos) {
        //        switch (solid) {
        //        case 1: params.pattern = region_config.internal_solid_infill_pattern.value; break; // selected solid pattern
        //        case 2: params.pattern = ipConcentric; break;                                      // concentric pattern 
        //        case 3: params.pattern = ipMonotonic; break;                                       // monotonic pattern 
        //        case 4: params.pattern = ipRectilinear;                                            // rectilinear pattern  
        //        }                                                                                  // or else use native pattern
        //        params.extrusion_role = erSolidInfill;
        //        params.density        = 1.;
        //        surface_fill.params.pattern = params.pattern;

        //        f = std::unique_ptr<Fill>(Fill::new_from_type(params.pattern)); // reinitialize surface
        //        f->set_bounding_box(bbox);
        //        f->layer_id            = this->id();
        //        f->z                   = this->print_z;
        //        f->angle               = surface_fill.params.angle;
        //        f->print_config        = &this->object()->print()->config();
        //        f->print_object_config = &this->object()->config();
        //        params.use_arachne = surface_fill.params.pattern == ipConcentric || surface_fill.params.pattern == ipConcentricInternal;
        //    }
        //    f->rotate_angle = Geometry::deg2rad(angle);
        //} else {
        //    rotate_angles.deserialize(v);
        //    auto rotate_angle_idx = f->layer_id % rotate_angles.size();
        //    f->rotate_angle = Geometry::deg2rad(rotate_angles.values[rotate_angle_idx]);
        //}

		if( surface_fill.params.pattern == ipLockedZag ) {
			params.locked_zag = true;
            params.infill_lock_depth = surface_fill.params.infill_lock_depth;
            params.skin_infill_depth = surface_fill.params.skin_infill_depth;
            params.skin_inside_out = native == nullptr && !this->object()->is_detached_model_geometry() &&
                    automatic_no_wipe_tower_model_receiving_enabled(*this->object()->print(), *this->object());
            f->set_lock_region_param(lock_param);
            f->set_skin_and_skeleton_pattern(surface_fill.params.skin_pattern, surface_fill.params.skeleton_pattern);
        }
        if (surface_fill.params.pattern == ipCrossZag || surface_fill.params.pattern == ipLockedZag) {
            if (f->layer_id % 2 == 0) {
                params.horiz_move -= surface_fill.params.infill_shift_step * (f->layer_id / 2);
            } else {
                params.horiz_move += surface_fill.params.infill_shift_step * (f->layer_id / 2);
            }

            params.symmetric_infill_y_axis = surface_fill.params.symmetric_infill_y_axis;

        } else if (surface_fill.params.pattern == ipZigZag) {
            params.symmetric_infill_y_axis = surface_fill.params.symmetric_infill_y_axis;
        }
		if (surface_fill.params.pattern == ipGrid)
			params.can_reverse = false;
		for (ExPolygon& expoly : surface_fill.expolygons) {
            check_cancel();

      f->no_overlap_expolygons = intersection_ex(surface_fill.no_overlap_expolygons, ExPolygons() = {expoly}, ApplySafetyOffset::Yes);
            if (params.symmetric_infill_y_axis) {
                params.symmetric_y_axis = f->extended_object_bounding_box().center().x();
                expoly.symmetric_y(params.symmetric_y_axis);
            }

			// Spacing is modified by the filler to indicate adjustments. Reset it for each expolygon.
			f->spacing = surface_fill.params.spacing;
			surface_fill.surface.expolygon = std::move(expoly);

			if(surface_fill.params.bridge && surface_fill.surface.is_external() && surface_fill.params.density > 99.0){
				params.density = layerm->region().config().bridge_density.get_abs_value(1.0);
			}
            if (native && native->bridge_scan != NativeFillContext::BridgeScan::Normal && surface_fill.params.bridge &&
                FillRectilinear::supports_centered_bridge(params.pattern)) {
                params.retain_narrow_bridge_core = native->bridge_scan == NativeFillContext::BridgeScan::CenteredNarrow;
                const auto shift = static_cast<const FillRectilinear &>(*f).centered_bridge_shift(surface_fill.surface, params);
                if (!shift || (*shift == 0 && !params.retain_narrow_bridge_core))
                    continue;
                params.horiz_move = *shift;
            }
			// BBS: make fill
            auto &fills = m_regions[surface_fill.region_id]->fills;
            const size_t before = fills.entities.size();
            if (native) {
                if (!native->fill_one(*f, surface_fill.surface, params, fills)) continue;
            } else {
                f->fill_surface_extrusion(&surface_fill.surface, params, fills.entities);
            }
            if (native_monotonic_top && native->empty_monotonic_tops && fills.entities.size() == before)
                native->empty_monotonic_tops->emplace_back(std::move(surface_fill.surface.expolygon));
            check_cancel();
		}
    }

    // add thin fill regions
    // Unpacks the collection, creates multiple collections per path.
    // The path type could be ExtrusionPath, ExtrusionLoop or ExtrusionEntityCollection.
    // Why the paths are unpacked?
	for (LayerRegion *layerm : m_regions)
	    for (const ExtrusionEntity *thin_fill : layerm->thin_fills.entities) {
	        ExtrusionEntityCollection &collection = *(new ExtrusionEntityCollection());
	        collection.texture_mapping_extruder_override =
	            layerm->thin_fills.texture_mapping_extruder_override;
	        layerm->fills.entities.push_back(&collection);
	        collection.entities.push_back(thin_fill->clone());
	    }

    finalize_texture_mapping_body_tool_routing(*this);

#ifndef NDEBUG
	for (LayerRegion *layerm : m_regions)
	    for (size_t i = 0; i < layerm->fills.entities.size(); ++ i)
    	    assert(dynamic_cast<ExtrusionEntityCollection*>(layerm->fills.entities[i]) != nullptr);
#endif
}

Polylines Layer::generate_sparse_infill_polylines_for_anchoring(FillAdaptive::Octree* adaptive_fill_octree, FillAdaptive::Octree* support_fill_octree, FillLightning::Generator* lightning_generator, const Point offset) const
{
    LockRegionParam skin_inner_param;
    return sparse_infill_polylines_for_anchoring(*this, group_fills(*this, skin_inner_param),
        adaptive_fill_octree, support_fill_octree, lightning_generator, offset);
}

static Polylines sparse_infill_polylines_for_anchoring(const Layer& layer, std::vector<SurfaceFill> surface_fills,
    FillAdaptive::Octree* adaptive_fill_octree, FillAdaptive::Octree* support_fill_octree,
    FillLightning::Generator* lightning_generator, const Point& offset)
{
	const Slic3r::BoundingBox bbox = layer.object()->bounding_box();
	const auto                resolution = layer.object()->print()->config().resolution.value;

    Polylines sparse_infill_polylines{};

    for (SurfaceFill &surface_fill : surface_fills) {
		if (surface_fill.surface.surface_type != stInternal) {
			continue;
		}

        InfillPattern anchoring_pattern = surface_fill.params.pattern;
        switch (anchoring_pattern) {
        case ipField:
            // Use the selected regular TPMS cell to estimate bridge directions.
            // FillField's non-extrusion fallback generates straight lines instead.
            switch (layer.regions()[surface_fill.region_id]->region().config().cell_type.value) {
            case FieldCell_Gyroid:   anchoring_pattern = ipGyroid; break;
            case FieldCell_SchwarzD: anchoring_pattern = ipTpmsD; break;
            case FieldCell_FK:       anchoring_pattern = ipTpmsFK; break;
            }
            break;
        case ipCount: continue; break;
        case ipSupportBase: continue; break;
        case ipConcentricInternal: continue; break;
        case ipFloatingConcentric: continue; break;
        case ipLightning:
        case ipCross:
        case ipCross3d:
        case ipquarter_cubic:
        case iptetrahedral:
		case ipAdaptiveCubic:
        case ipSupportCubic:
        case ipRectilinear:
        case ipMonotonic:
        case ipMonotonicLine:
        case ipAlignedRectilinear:
        case ipGrid:
        case ipLateralLattice:
        case ipTriangles:
        case ipStars:
        case ipCubic:
        case ipLine:
        case ipConcentric:
        case ipHoneycomb:
        case ipLateralHoneycomb:
        case ip3DHoneycomb:
        case ipGyroid:
        case ipTpmsD:
        case ipGradualTpmsG:
        case ipGradualTpmsD:  
        case ipGradualTpmsFK:
        case ipTpmsFK:
        case ipHilbertCurve:
        case ipArchimedeanChords:
        case ipOctagramSpiral:
        case ipZigZag:
        case ipCrossZag:
		case ipLockedZag:
            break;
        }

        // Create the filler object.
        std::unique_ptr<Fill> f = std::unique_ptr<Fill>(Fill::new_from_type(anchoring_pattern));
        f->set_bounding_box(bbox);
        f->layer_id = layer.id() - layer.object()->get_layer(0)->id(); // We need to subtract raft layers.
        f->z        = layer.print_z;
        f->angle    = surface_fill.params.angle;
        f->adapt_fill_octree   = (surface_fill.params.pattern == ipSupportCubic) ? support_fill_octree : adaptive_fill_octree;
        f->print_config        = &layer.object()->print()->config();
        f->print_object_config = &layer.object()->config();

        const LayerRegion &layerm = *layer.regions()[surface_fill.region_id];

        //creality for zero linewidth
        const PrintConfig &print_config = layer.object()->print()->config();
        const size_t nozzle_index = resolve_flow_nozzle_index(*layer.object()->print(), layerm.region().extruder(frInfill));
        const double nozzle_diameter = print_config.nozzle_diameter.get_at(nozzle_index);
        double sparse_infill_line_width = nozzle_variant_abs_value(layerm.region().config().sparse_infill_line_width, nozzle_index, nozzle_diameter);
        if (multi_nozzle_diameter_mode_enabled(print_config))
            sparse_infill_line_width = resolve_model_flow_width(*layer.object(), layerm.region(), frInfill, false)
                .flow(float(layer.height)).width();
        if(sparse_infill_line_width == 0.0)
            sparse_infill_line_width = nozzle_diameter;
        double infill_line_distance = layerm.region().config().sparse_infill_density <= 0 ? 4.6 : sparse_infill_line_width * 100.0 / layerm.region().config().sparse_infill_density;

        if (surface_fill.params.pattern == ipLightning)
            dynamic_cast<FillLightning::Filler *>(f.get())->generator = lightning_generator;
        else if (surface_fill.params.pattern == ipCross || surface_fill.params.pattern == ipCross3d)
        {
            auto boundingbox = layer.object()->bounding_box();
            dynamic_cast<FillCross*>(f.get())->set_cross_fill_provider(boundingbox, offset, surface_fill.params.pattern, infill_line_distance * 1000.0f, sparse_infill_line_width * 1000.0f);
        }
        else if (surface_fill.params.pattern == ipquarter_cubic || surface_fill.params.pattern == iptetrahedral)
        {
            Vec3crd center = layer.object()->size();
            Point _offset = offset;

            dynamic_cast<FillQuarter*>(f.get())->setOrigin(surface_fill.params.pattern,Point(center.x() / 2.0, center.y() / 2.0), _offset, layer.slice_z* 1000.0f, infill_line_distance * 1000.0f, sparse_infill_line_width * 1000.0f);
        }

        // calculate flow spacing for infill pattern generation
        double link_max_length = 0.;
        if (!surface_fill.params.bridge) {
#if 0
            link_max_length = layerm.region()->config().get_abs_value(surface.is_external() ? "external_fill_link_max_length" : "fill_link_max_length", flow.spacing());
//            printf("flow spacing: %f,  is_external: %d, link_max_length: %lf\n", flow.spacing(), int(surface.is_external()), link_max_length);
#else
            if (surface_fill.params.density > 80.) // 80%
                link_max_length = 3. * f->spacing;
#endif
        }

        // Maximum length of the perimeter segment linking two infill lines.
        f->link_max_length = (coord_t) scale_(link_max_length);
        // Used by the concentric infill pattern to clip the loops to create extrusion paths.
        f->loop_clipping = coord_t(scale_(layerm.region().config().seam_gap.get_abs_value(surface_fill.params.flow.nozzle_diameter())));

        // apply half spacing using this flow's own spacing and generate infill
        FillParams params;
        params.density           = float(0.01 * surface_fill.params.density);
        params.dont_adjust       = false; //  surface_fill.params.dont_adjust;
        params.anchor_length     = surface_fill.params.anchor_length;
        params.anchor_length_max = surface_fill.params.anchor_length_max;
        params.resolution        = resolution;
        params.use_arachne       = false;
        params.layer_height      = layerm.layer()->height;
        params.lateral_lattice_angle_1   = surface_fill.params.lateral_lattice_angle_1;
        params.lateral_lattice_angle_2   = surface_fill.params.lateral_lattice_angle_2;
        params.infill_overhang_angle   = surface_fill.params.infill_overhang_angle;
        params.multiline         = surface_fill.params.multiline;
        params.solid_skeleton_wipe_path = surface_fill.params.solid_skeleton_wipe_path;
        params.solid_skeleton_start_corner = surface_fill.params.solid_skeleton_start_corner;

        for (ExPolygon &expoly : surface_fill.expolygons) {
            // Spacing is modified by the filler to indicate adjustments. Reset it for each expolygon.
            f->spacing                     = surface_fill.params.spacing;
            surface_fill.surface.expolygon = std::move(expoly);
            try {
                Polylines polylines = f->fill_surface(&surface_fill.surface, params);
                sparse_infill_polylines.insert(sparse_infill_polylines.end(), polylines.begin(), polylines.end());
            } catch (InfillFailedException &) {}
        }
    }

    return sparse_infill_polylines;
}

// Create ironing extrusions over top surfaces.
void Layer::make_ironing()
{
	// LayerRegion::slices contains surfaces marked with SurfaceType.
	// Here we want to collect top surfaces extruded with the same extruder.
	// A surface will be ironed with the same extruder to not contaminate the print with another material leaking from the nozzle.

	// First classify regions based on the extruder used.
	struct IroningParams {
		InfillPattern pattern;
		int 		extruder 	= -1;
		bool 		just_infill = false;
		// Spacing of the ironing lines, also to calculate the extrusion flow from.
		double 		line_spacing;
		// Height of the extrusion, to calculate the extrusion flow from.
		double 		height;
		double 		speed;
		double 		angle;

		bool operator<(const IroningParams &rhs) const {
			if (this->extruder < rhs.extruder)
				return true;
			if (this->extruder > rhs.extruder)
				return false;
			if (int(this->just_infill) < int(rhs.just_infill))
				return true;
			if (int(this->just_infill) > int(rhs.just_infill))
				return false;
			if (this->line_spacing < rhs.line_spacing)
				return true;
			if (this->line_spacing > rhs.line_spacing)
				return false;
			if (this->height < rhs.height)
				return true;
			if (this->height > rhs.height)
				return false;
			if (this->speed < rhs.speed)
				return true;
			if (this->speed > rhs.speed)
				return false;
			if (this->angle < rhs.angle)
				return true;
			if (this->angle > rhs.angle)
				return false;
			return false;
		}

		bool operator==(const IroningParams &rhs) const {
			return this->extruder == rhs.extruder && this->just_infill == rhs.just_infill &&
				   this->line_spacing == rhs.line_spacing && this->height == rhs.height && this->speed == rhs.speed && this->angle == rhs.angle && this->pattern == rhs.pattern;
		}

		LayerRegion *layerm		= nullptr;

		// IdeaMaker: ironing
		// ironing flowrate (5% percent)
		// ironing speed (10 mm/sec)

		// Kisslicer:
		// iron off, Sweep, Group
		// ironing speed: 15 mm/sec

		// Cura:
		// Pattern (zig-zag / concentric)
		// line spacing (0.1mm)
		// flow: from normal layer height. 10%
		// speed: 20 mm/sec
	};

	std::vector<IroningParams> by_extruder;
    double default_layer_height = this->object()->config().layer_height;

	for (LayerRegion *layerm : m_regions)
		if (! layerm->slices.empty()) {
			IroningParams ironing_params;
			const PrintRegionConfig &config = layerm->region().config();
			if (config.ironing_type != IroningType::NoIroning &&
				(config.ironing_type == IroningType::AllSolid ||
				 	(config.top_shell_layers > 0 &&
						(config.ironing_type == IroningType::TopSurfaces ||
					 	(config.ironing_type == IroningType::TopmostOnly && layerm->layer()->upper_layer == nullptr))))) {
				if (config.wall_filament == config.solid_infill_filament || config.wall_loops == 0) {
					// Iron the whole face.
					ironing_params.extruder = config.solid_infill_filament;
				} else {
					// Iron just the infill.
					ironing_params.extruder = config.solid_infill_filament;
				}
			}
			if (ironing_params.extruder != -1) {
				//TODO just_infill is currently not used.
				ironing_params.just_infill 	= false;
				ironing_params.line_spacing = config.ironing_spacing;
				ironing_params.height 		= default_layer_height * 0.01 * config.ironing_flow;
				ironing_params.speed 		= config.ironing_speed;
                ironing_params.angle        = (config.ironing_angle >= 0 ? config.ironing_angle : config.infill_direction) * M_PI / 180.;
				ironing_params.pattern      = config.ironing_pattern;
				ironing_params.layerm 		= layerm;
				by_extruder.emplace_back(ironing_params);
			}
		}
	std::sort(by_extruder.begin(), by_extruder.end());

    FillParams 			fill_params;
    fill_params.density 	 = 1.;
    fill_params.monotonic    = true;
    InfillPattern         f_pattern = ipRectilinear;
    std::unique_ptr<Fill> f         = std::unique_ptr<Fill>(Fill::new_from_type(f_pattern));
    f->set_bounding_box(this->object()->bounding_box());
    f->layer_id = this->id();
    f->z        = this->print_z;
    f->overlap  = 0;
	for (size_t i = 0; i < by_extruder.size();) {
		// Find span of regions equivalent to the ironing operation.
		IroningParams &ironing_params = by_extruder[i];
		// Create the filler object.
		if( f_pattern != ironing_params.pattern )
		{
            f_pattern               = ironing_params.pattern;
            f = std::unique_ptr<Fill>(Fill::new_from_type(f_pattern));
            f->set_bounding_box(this->object()->bounding_box());
            f->layer_id = this->id();
            f->z        = this->print_z;
            f->overlap  = 0;
		}

		size_t j = i;
		for (++ j; j < by_extruder.size() && ironing_params == by_extruder[j]; ++ j) ;

		// Create the ironing extrusions for regions <i, j)
		ExPolygons ironing_areas;
		const size_t nozzle_index = resolve_flow_nozzle_index(*this->object()->print(), ironing_params.extruder);
		double nozzle_dmr = this->object()->print()->config().nozzle_diameter.get_at(nozzle_index);
		if (ironing_params.just_infill) {
			//TODO just_infill is currently not used.
			// Just infill.
		} else {
			// Infill and perimeter.
			// Merge top surfaces with the same ironing parameters.
			Polygons polys;
			Polygons infills;
			for (size_t k = i; k < j; ++ k) {
				const IroningParams		 &ironing_params  = by_extruder[k];
				const PrintRegionConfig  &region_config   = ironing_params.layerm->region().config();
				bool					  iron_everything = region_config.ironing_type == IroningType::AllSolid;
				bool					  iron_completely = iron_everything;
				if (iron_everything) {
					// Check whether there is any non-solid hole in the regions.
					bool internal_infill_solid = region_config.sparse_infill_density.value > 95.;
					for (const Surface &surface : ironing_params.layerm->fill_surfaces.surfaces)
						if ((!internal_infill_solid && surface.surface_type == stInternal) || surface.surface_type == stInternalBridge || surface.surface_type == stInternalVoid) {
							// Some fill region is not quite solid. Don't iron over the whole surface.
							iron_completely = false;
							break;
						}
				}
				if (iron_completely) {
					// Iron everything. This is likely only good for solid transparent objects.
					for (const Surface &surface : ironing_params.layerm->slices.surfaces)
						polygons_append(polys, surface.expolygon);
				} else {
					for (const Surface &surface : ironing_params.layerm->slices.surfaces)
						if ((surface.surface_type == stTop && region_config.top_shell_layers > 0) || (iron_everything && surface.surface_type == stBottom && region_config.bottom_shell_layers > 0))
							// stBottomBridge is not being ironed on purpose, as it would likely destroy the bridges.
							polygons_append(polys, surface.expolygon);
				}
				if (iron_everything && ! iron_completely) {
					// Add solid fill surfaces. This may not be ideal, as one will not iron perimeters touching these
					// solid fill surfaces, but it is likely better than nothing.
					for (const Surface &surface : ironing_params.layerm->fill_surfaces.surfaces)
						if (surface.surface_type == stInternalSolid)
							polygons_append(infills, surface.expolygon);
				}
			}

			if (! infills.empty() || j > i + 1) {
				// Ironing over more than a single region or over solid internal infill.
				if (! infills.empty())
					// For IroningType::AllSolid only:
					// Add solid infill areas for layers, that contain some non-ironable infil (sparse infill, bridge infill).
					append(polys, std::move(infills));
				polys = union_safety_offset(polys);
			}
			// Trim the top surfaces with half the nozzle diameter.
			ironing_areas = intersection_ex(polys, offset(this->lslices, - float(scale_(0.5 * nozzle_dmr))));
		}

        // Create the filler object.
        f->spacing = ironing_params.line_spacing;
        f->angle = float(ironing_params.angle);
        f->link_max_length = (coord_t) scale_(3. * f->spacing);
		double  extrusion_height = ironing_params.height * f->spacing / nozzle_dmr;
		float  extrusion_width  = Flow::rounded_rectangle_extrusion_width_from_spacing(float(nozzle_dmr), float(extrusion_height));
		double flow_mm3_per_mm = nozzle_dmr * extrusion_height;
        Surface surface_fill(stTop, ExPolygon());
        for (ExPolygon &expoly : ironing_areas) {
			surface_fill.expolygon = std::move(expoly);
			Polylines polylines;
			try {
				polylines = f->fill_surface(&surface_fill, fill_params);
			} catch (InfillFailedException &) {
			}
	        if (! polylines.empty()) {
		        // Save into layer.
				ExtrusionEntityCollection *eec = nullptr;
		        ironing_params.layerm->fills.entities.push_back(eec = new ExtrusionEntityCollection());
		        // Don't sort the ironing infill lines as they are monotonicly ordered.
				eec->no_sort = true;
		        extrusion_entities_append_paths(
		            eec->entities, std::move(polylines),
		            erIroning,
		            flow_mm3_per_mm, extrusion_width, float(extrusion_height));
		    }
		}

		// Regions up to j were processed.
		i = j;
	}

    // Ironing appends new fill collections after make_fills(). Re-assert the
    // per-layer body routing so those paths cannot fall back to a base tool.
    finalize_texture_mapping_body_tool_routing(*this);
}

} // namespace Slic3r
