#include "LayerModuleFingerprint.hpp"

#if defined(SLIC3R_DIAGNOSTICS_FINGERPRINT_ENABLED)
#include "Hasher.hpp"
#include "Report.hpp"
#include "../Print.hpp"
#include "../Layer.hpp"
#include "../ModelObject.hpp"
#include "../ModelVolume.hpp"
#include "../ModelInstance.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../TextureMapping.hpp"
#include "../FDM/NoWipeTowerMaterialChange.hpp"
#include "../Fill/NoWipeTowerSkinLoop.hpp"
#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <typeinfo>

namespace Slic3r::Diagnostics {
namespace {

const std::vector<std::string> &config_keys(LayerModule module)
{
    // Generated from the reviewed source closure. Keep the offline coverage
    // audit in sync; absent options are filtered for each effective config.
    static const std::vector<std::string> wall {
        // BEGIN wall config keys
        "alternate_extra_wall",
        "bottom_shell_layers",
        "bottom_shell_thickness",
        "bridge_angle",
        "bridge_flow",
        "brim_type",
        "brim_width",
        "counterbore_hole_bridging",
        "detect_overhang_wall",
        "detect_thin_wall",
        "embedding_wall_into_infill",
        "enable_arc_fitting",
        "enable_overhang_speed",
        "enable_prime_tower",
        "enable_support",
        "enforce_support_layers",
        "erase",
        "external_infill_margin",
        "extra_perimeters_on_overhangs",
        "filament_colour",
        "filament_diameter",
        "filament_map",
        "filament_soluble",
        "filter_out_gap_fill",
        "fuzzy_first_layer",
        "fuzzy_skin",
        "fuzzy_skin_first_layer",
        "fuzzy_skin_mode",
        "fuzzy_skin_noise_type",
        "fuzzy_skin_octaves",
        "fuzzy_skin_persistence",
        "fuzzy_skin_point_distance",
        "fuzzy_skin_scale",
        "fuzzy_skin_thickness",
        "gap_infill_speed",
        "get",
        "infill_wall_overlap",
        "initial_layer_line_width",
        "initial_layer_min_bead_width",
        "initial_layer_print_height",
        "inner_wall_line_width",
        "inner_wall_speed",
        "internal_solid_infill_line_width",
        "is_infill_first",
        "layer_height",
        "line_width",
        "make_perimeters",
        "min_bead_width",
        "min_feature_size",
        "min_length_factor",
        "min_width_top_surface",
        "mode",
        "noise_octaves",
        "noise_persistence",
        "noise_scale",
        "noise_type",
        "nozzle_diameter",
        "only_one_wall_first_layer",
        "only_one_wall_top",
        "opt_serialize",
        "option",
        "outer_wall_line_width",
        "outer_wall_speed",
        "overhang_reverse",
        "overhang_reverse_internal_only",
        "overhang_reverse_threshold",
        "overhang_speed_classic",
        "point_distance",
        "precise_outer_wall",
        "raft_layers",
        "region",
        "resolution",
        "scarf_angle_threshold",
        "scarf_joint_flow_ratio",
        "scarf_joint_speed",
        "scarf_overhang_threshold",
        "seam_gap",
        "seam_slope_conditional",
        "seam_slope_entire_loop",
        "seam_slope_inner_walls",
        "seam_slope_min_length",
        "seam_slope_start_height",
        "seam_slope_steps",
        "seam_slope_type",
        "set_key_value",
        "skeleton_infill_line_width",
        "skin_infill_line_width",
        "small_perimeter_speed",
        "solid_infill_filament",
        "sparse_infill_density",
        "sparse_infill_filament",
        "sparse_infill_line_width",
        "sparse_infill_pattern",
        "spiral_mode",
        "support_filament",
        "support_filament_nozzle_mapping",
        "support_interface_filament",
        "support_interface_top_layers",
        "support_line_width",
        "support_top_z_distance",
        "texture_mapping_global_strength",
        "texture_mapping_max_outer_wall_width",
        "texture_mapping_min_outer_wall_width",
        "thick_bridges",
        "thickness",
        "top_bottom_infill_wall_overlap",
        "top_shell_layers",
        "top_surface_line_width",
        "type",
        "wall_direction",
        "wall_distribution_count",
        "wall_filament",
        "wall_generator",
        "wall_loops",
        "wall_sequence",
        "wall_transition_angle",
        "wall_transition_filter_deviation",
        "wall_transition_length",
        "wall_wall_overlap",
        "z_direction_outwall_speed_continuous",
        // END wall config keys
    };
    static const std::vector<std::string> infill {
        // BEGIN infill config keys
        "aabb",
        "ai_infill",
        "arc_tolerance",
        "bottom_shell_layers",
        "bottom_shell_thickness",
        "bottom_surface_pattern",
        "bridge_angle",
        "bridge_density",
        "bridge_flow",
        "bridge_no_support",
        "cell_type",
        "counterbore_hole_bridging",
        "depth",
        "detect_floating_vertical_shell",
        "detect_narrow_internal_solid_infill",
        "detect_overhang_wall",
        "detect_thin_wall",
        "dont_filter_internal_bridges",
        "enable_arc_fitting",
        "enable_prime_tower",
        "ensure_vertical_shell_thickness",
        "erase",
        "external_infill_margin",
        "filament_colour",
        "filament_diameter",
        "filament_is_support",
        "filament_map",
        "filament_minimal_purge_on_wipe_tower",
        "filament_soluble",
        "fill_multiline",
        "filter_out_gap_fill",
        "flush_into_objects",
        "flush_into_skeleton",
        "flush_into_solid_skeleton",
        "gap_fill_target",
        "gap_infill_speed",
        "get",
        "get_abs_value",
        "get_abs_value_at",
        "infill_anchor",
        "infill_anchor_max",
        "infill_combination",
        "infill_direction",
        "infill_lock_depth",
        "infill_overhang_angle",
        "infill_rotate_step",
        "infill_shift_step",
        "infill_wall_overlap",
        "initial_layer_line_width",
        "initial_layer_print_height",
        "inner_wall_line_width",
        "inner_wall_speed",
        "interface_shells",
        "interior_coefficient",
        "internal_solid_infill_line_width",
        "internal_solid_infill_pattern",
        "internal_solid_infill_speed",
        "ironing_angle",
        "ironing_flow",
        "ironing_pattern",
        "ironing_spacing",
        "ironing_speed",
        "ironing_type",
        "is_infill_first",
        "lateral_lattice_angle_1",
        "lateral_lattice_angle_2",
        "layer_height",
        "line_width",
        "locked_skeleton_infill_pattern",
        "locked_skin_infill_pattern",
        "make_perimeters",
        "max_bridge_length",
        "minimum_skeleton_infill_density",
        "minimum_sparse_infill_area",
        "nozzle_diameter",
        "only_one_wall_top",
        "opt_serialize",
        "option",
        "outer_wall_line_width",
        "outer_wall_speed",
        "overhang_optimization",
        "overhang_reverse",
        "overhang_reverse_threshold",
        "prime_tower_toolchange_at_start",
        "prime_volume",
        "print_flow_ratio",
        "print_sequence",
        "printer_model",
        "purge_in_prime_tower",
        "region",
        "resolution",
        "rotate_solid_infill_direction",
        "scarf_angle_threshold",
        "scarf_joint_flow_ratio",
        "scarf_joint_speed",
        "scarf_overhang_threshold",
        "seam_gap",
        "seam_slope_conditional",
        "seam_slope_entire_loop",
        "seam_slope_inner_walls",
        "seam_slope_min_length",
        "seam_slope_start_height",
        "seam_slope_steps",
        "seam_slope_type",
        "set_key_value",
        "skeleton_infill_density",
        "skeleton_infill_line_width",
        "skin_infill_density",
        "skin_infill_depth",
        "skin_infill_line_width",
        "small_perimeter_speed",
        "solid_infill_direction",
        "solid_infill_every_layers",
        "solid_infill_filament",
        "sparse_infill_density",
        "sparse_infill_filament",
        "sparse_infill_line_width",
        "sparse_infill_pattern",
        "sparse_infill_speed",
        "spiral_mode",
        "support_critical_regions_only",
        "support_filament",
        "support_filament_nozzle_mapping",
        "support_interface_filament",
        "support_interface_top_layers",
        "support_line_width",
        "support_top_z_distance",
        "support_type",
        "surface_coefficient",
        "symmetric_infill_y_axis",
        "texture_mapping_global_strength",
        "texture_mapping_max_outer_wall_width",
        "texture_mapping_min_outer_wall_width",
        "thick_bridges",
        "thick_internal_bridges",
        "timelapse_type",
        "top_bottom_infill_wall_overlap",
        "top_shell_layers",
        "top_shell_thickness",
        "top_surface_line_width",
        "top_surface_pattern",
        "top_surface_speed",
        "tpms_end_infill_density",
        "tpms_gradual_direction",
        "tpms_start_infill_density",
        "transmittance_matrix",
        "vertical_shell_speed",
        "wall_direction",
        "wall_filament",
        "wall_generator",
        "wall_loops",
        "wall_sequence",
        "wall_wall_overlap",
        "zaa_lock_top_surface_fill_direction",
        // END infill config keys
    };
    return module == LayerModule::Wall ? wall : infill;
}

void add_config(Hasher &h, const ConfigBase &config, LayerModule module)
{
    for (const std::string &key : config_keys(module)) {
        if (const ConfigOption *option = config.option(key)) {
            h.add_string(key);
            h.add_string(option->serialize());
        }
    }
    h.add_string("end-config");
}

template<class Range> void add_numbers(Hasher &h, const Range &values)
{
    h.add_unsigned(values.size());
    for (const auto &value : values)
        h.add_floating_point(value);
}

template<class Matrix> void add_matrix(Hasher &h, const Matrix &matrix)
{
    h.add_unsigned(matrix.rows());
    h.add_unsigned(matrix.cols());
    for (int row = 0; row < matrix.rows(); ++row)
        for (int column = 0; column < matrix.cols(); ++column)
            h.add_floating_point(matrix(row, column));
}

void add_surfaces(Hasher &h, const SurfaceCollection &surfaces)
{
    h.add_unsigned(surfaces.surfaces.size());
    for (const Surface &surface : surfaces.surfaces) {
        h.add_unsigned(surface.surface_type);
        h.add_expolygon(surface.expolygon);
        h.add_floating_point(surface.thickness);
        h.add_unsigned(surface.thickness_layers);
        h.add_floating_point(surface.bridge_angle);
        h.add_unsigned(surface.extra_perimeters);
    }
}

void add_polyline(Hasher &h, const Polyline &polyline)
{
    h.add_polyline(polyline);
    h.add_unsigned(polyline.fitting_result.size());
    for (const auto &fit : polyline.fitting_result) {
        h.add_unsigned(fit.start_point_index);
        h.add_unsigned(fit.end_point_index);
        h.add_unsigned(static_cast<unsigned>(fit.path_type));
        if (fit.path_type != EMovePathType::Linear_move) {
            const auto &arc = fit.arc_data;
            h.add_boolean(arc.is_arc);
            h.add_point(arc.center);
            h.add_floating_point(arc.radius);
            h.add_point(arc.start_point);
            h.add_point(arc.end_point);
            h.add_unsigned(static_cast<unsigned>(arc.direction));
            h.add_floating_point(arc.length);
            h.add_floating_point(arc.angle_radians);
            h.add_floating_point(arc.polar_start_theta);
            h.add_floating_point(arc.polar_end_theta);
        }
    }
}

void add_entity(Hasher &h, const ExtrusionEntity &entity);

void add_path(Hasher &h, const ExtrusionPath &path)
{
    if (typeid(path) == typeid(NoWipeTowerSkinLoop)) {
        h.add_string("no-tower-skin-loop");
        const auto &skin = static_cast<const NoWipeTowerSkinLoop &>(path);
        h.add_polygon(skin.unclipped_ring());
        h.add_floating_point(skin.clip_length());
    } else if (typeid(path) == typeid(ExtrusionPathSloped)) {
        h.add_string("sloped-path");
        const auto &sloped = static_cast<const ExtrusionPathSloped &>(path);
        h.add_floating_point(sloped.slope_begin.z_ratio);
        h.add_floating_point(sloped.slope_begin.e_ratio);
        h.add_floating_point(sloped.slope_end.z_ratio);
        h.add_floating_point(sloped.slope_end.e_ratio);
    } else if (typeid(path) == typeid(ExtrusionPathOriented)) {
        h.add_string("oriented-path");
    } else if (typeid(path) == typeid(ExtrusionPath)) {
        h.add_string("path");
    } else {
        throw std::runtime_error("unreviewed extrusion path subtype in module contract");
    }
    h.add_unsigned(static_cast<unsigned>(path.role()));
    h.add_integer(path.inset_idx);
    h.add_integer(path.get_cooling_node());
    h.add_unsigned(static_cast<unsigned>(path.get_customize_flag()));
    h.add_boolean(path.can_reverse());
    h.add_boolean(path.is_force_no_extrusion());
    h.add_unsigned(static_cast<unsigned>(path.zaa_path_policy()));
    h.add_boolean(path.perimeter_index.has_value());
    if (path.perimeter_index) h.add_unsigned(*path.perimeter_index);
    h.add_floating_point(path.mm3_per_mm);
    h.add_floating_point(path.width);
    h.add_floating_point(path.height);
    h.add_floating_point(path.overhang_degree);
    h.add_integer(path.curve_degree);
    h.add_floating_point(path.smooth_speed);
    add_polyline(h, path.polyline);
    h.add_boolean(path.has_path3());
    if (path.has_path3()) {
        if (typeid(*path.path3()) != typeid(ExtrusionPath3))
            throw std::runtime_error("unreviewed 3D extrusion metadata in module contract");
        const auto &points = path.path3()->polyline3().points;
        h.add_unsigned(points.size());
        for (const auto &point : points)
            for (int axis = 0; axis < 3; ++axis)
                h.add_floating_point(point[axis]);
    }
}

void add_entity(Hasher &h, const ExtrusionEntity &entity)
{
    h.add_unsigned(static_cast<unsigned>(entity.role()));
    h.add_integer(entity.inset_idx);
    h.add_integer(entity.get_cooling_node());
    h.add_unsigned(static_cast<unsigned>(entity.get_customize_flag()));
    h.add_boolean(entity.can_reverse());
    if (typeid(entity) == typeid(ExtrusionEntityCollection)) {
        const auto &collection = static_cast<const ExtrusionEntityCollection &>(entity);
        h.add_string("collection");
        h.add_boolean(collection.no_sort);
        h.add_integer(collection.texture_mapping_extruder_override);
        h.add_integer(collection.loop_node_range.first);
        h.add_integer(collection.loop_node_range.second);
        h.add_unsigned(collection.entities.size());
        for (const auto *child : collection.entities) {
            if (!child) throw std::runtime_error("null extrusion in module output");
            add_entity(h, *child);
        }
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        if (typeid(entity) != typeid(ExtrusionLoop) && typeid(entity) != typeid(ExtrusionLoopSloped))
            throw std::runtime_error("unreviewed extrusion loop subtype in module contract");
        h.add_string("loop");
        h.add_unsigned(static_cast<unsigned>(loop->loop_role()));
        h.add_unsigned(loop->paths.size());
        for (const auto &path : loop->paths) add_path(h, path);
        if (const auto *sloped = dynamic_cast<const ExtrusionLoopSloped *>(loop)) {
            h.add_unsigned(sloped->starts.size());
            for (const auto &path : sloped->starts) add_path(h, path);
            h.add_unsigned(sloped->ends.size());
            for (const auto &path : sloped->ends) add_path(h, path);
        }
    } else if (typeid(entity) == typeid(ExtrusionMultiPath)) {
        const auto &multi = static_cast<const ExtrusionMultiPath &>(entity);
        h.add_string("multi-path");
        h.add_unsigned(multi.paths.size());
        for (const auto &path : multi.paths) add_path(h, path);
    } else if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        add_path(h, *path);
    } else {
        // Geometry-only fallback would silently miss metadata added by a new type.
        throw std::runtime_error("unreviewed extrusion entity in module contract");
    }
}

template<class Mesh> void add_mesh(Hasher &h, const Mesh &mesh)
{
    h.add_unsigned(mesh.vertices.size());
    for (const auto &vertex : mesh.vertices)
        for (int axis = 0; axis < 3; ++axis) h.add_floating_point(vertex[axis]);
    h.add_unsigned(mesh.indices.size());
    for (const auto &face : mesh.indices)
        for (int axis = 0; axis < 3; ++axis) h.add_integer(face[axis]);
}

void add_uvs(Hasher &h, const std::vector<SurfaceTriangleUv> &triangles)
{
    h.add_unsigned(triangles.size());
    for (const auto &triangle : triangles) {
        h.add_unsigned(triangle.valid);
        for (const auto &uv : triangle.uv) {
            h.add_floating_point(uv.x());
            h.add_floating_point(uv.y());
        }
    }
}

void add_surface_color(Hasher &h, const SurfaceColorData &data)
{
    h.add_unsigned(static_cast<unsigned>(data.source_kind()));
    if (!data.payload_consistent()) throw std::runtime_error("inconsistent surface-color input");
    switch (data.source_kind()) {
    case SurfaceColorSourceKind::None: break;
    case SurfaceColorSourceKind::RgbaFacets: {
        const auto &paint = *data.rgba_facets();
        h.add_unsigned(paint.triangles_to_split.size());
        for (const auto &triangle : paint.triangles_to_split) {
            h.add_integer(triangle.triangle_idx);
            h.add_integer(triangle.bitstream_start_idx);
            h.add_integer(triangle.color_start_idx);
        }
        h.add_unsigned(paint.bitstream.size());
        for (bool bit : paint.bitstream) h.add_boolean(bit);
        add_numbers(h, paint.colors_rgba);
        h.add_string(paint.metadata_json);
        break;
    }
    case SurfaceColorSourceKind::ImageTexture: {
        const auto &texture = *data.image_texture();
        h.add_unsigned(texture.image.width);
        h.add_unsigned(texture.image.height);
        h.add_unsigned(static_cast<unsigned>(texture.image.alpha_mode));
        add_numbers(h, texture.image.pixels_rgba);
        add_uvs(h, texture.triangle_uvs);
        h.add_unsigned(static_cast<unsigned>(texture.sampling.address_u));
        h.add_unsigned(static_cast<unsigned>(texture.sampling.address_v));
        h.add_unsigned(static_cast<unsigned>(texture.sampling.filter));
        h.add_unsigned(static_cast<unsigned>(texture.sampling.uv_origin));
        h.add_integer(texture.uv_map_generator_version);
        break;
    }
    case SurfaceColorSourceKind::VertexColors:
        add_numbers(h, data.vertex_colors()->colors_rgba);
        break;
    case SurfaceColorSourceKind::RawAtlas: {
        const auto &atlas = *data.raw_atlas();
        h.add_unsigned(atlas.width); h.add_unsigned(atlas.height); h.add_unsigned(atlas.channels);
        add_numbers(h, atlas.bytes); add_numbers(h, atlas.mask);
        h.add_unsigned(atlas.channel_semantics.size());
        for (const auto &semantic : atlas.channel_semantics) h.add_string(semantic);
        add_numbers(h, atlas.top_surface_slots); add_numbers(h, atlas.top_surface_depths);
        add_uvs(h, atlas.triangle_uvs); h.add_string(atlas.metadata_json);
        break;
    }
    default: throw std::runtime_error("unreviewed surface-color input kind");
    }
}

void add_optional_float(Hasher &h, const float *value)
{
    h.add_boolean(value != nullptr);
    if (value) h.add_floating_point(*value); // Never hash the lookup address.
}

void add_texture_assignment(Hasher &h, const ConfigBase &config)
{
    for (const char *key : {"extruder", "wall_filament", "texture_mapping_zone_uid"}) {
        const auto *option = config.option(key);
        h.add_string(key);
        h.add_boolean(option != nullptr);
        if (option) h.add_string(option->serialize());
    }
}

void add_runtime_infill(Hasher &h, const PrintObject &object, const LayerRegion &region)
{
    const Print &print = *object.print();
    add_optional_float(h, print.lockedzag_skin_infill_depth(region));
    h.add_unsigned(region.fill_surfaces.surfaces.size());
    for (const Surface &surface : region.fill_surfaces.surfaces) {
        add_optional_float(h, print.lockedzag_skin_infill_depth(region, surface));
        add_optional_float(h, print.layer_filament_wipe_packing_sparse_infill_density(region, surface));
        h.add_boolean(print.layer_filament_wipe_packing_force_plain_infill(region, surface));
    }
}

void add_texture_dependencies(Hasher &h, const PrintObject &object)
{
    const auto &manager = object.print()->texture_mapping_manager();
    std::vector<uint64_t> used;
    for (const PrintRegion &region : object.all_regions()) {
        const auto &config = region.config();
        for (int tool : {config.wall_filament.value, config.sparse_infill_filament.value,
                         config.solid_infill_filament.value})
            if (tool > 0)
                if (const auto *zone = manager.zone_from_runtime_id(unsigned(tool)))
                    used.push_back(zone->stable_id);
    }
    std::sort(used.begin(), used.end());
    used.erase(std::unique(used.begin(), used.end()), used.end());
    h.add_boolean(!used.empty());
    if (used.empty()) return;
    const auto signature = manager.slicing_dependency_signature(used);
    if (!signature) throw std::runtime_error("unresolved texture-mapping input dependencies");
    h.add_string(*signature);
    // Do not use texture caches' signatures: they contain process-local pointers
    // and timestamps. Hash actual mesh/paint/image/material values instead.
    const ModelObject &model = *object.model_object();
    add_texture_assignment(h, model.config.get());
    h.add_unsigned(model.layer_config_ranges.size());
    for (const auto &range : model.layer_config_ranges) {
        h.add_floating_point(range.first.first); h.add_floating_point(range.first.second);
        add_texture_assignment(h, range.second.get());
    }
    h.add_unsigned(model.instances.size());
    for (const auto *instance : model.instances)
        add_matrix(h, instance->get_matrix().matrix());
    h.add_unsigned(model.volumes.size());
    for (const auto *volume : model.volumes) {
        if (!volume) throw std::runtime_error("null model volume");
        h.add_unsigned(static_cast<unsigned>(volume->type()));
        add_matrix(h, volume->get_transformation().get_matrix().matrix());
        add_mesh(h, volume->mesh().its);
        add_surface_color(h, volume->surface_color_data);
        const auto &paint = volume->mmu_segmentation_facets.get_data();
        h.add_unsigned(paint.triangles_to_split.size());
        for (const auto &triangle : paint.triangles_to_split) {
            h.add_integer(triangle.triangle_idx); h.add_integer(triangle.bitstream_start_idx);
        }
        h.add_unsigned(paint.bitstream.size());
        for (bool bit : paint.bitstream) h.add_boolean(bit);
        add_texture_assignment(h, volume->config.get());
        if (!volume->material_id().empty()) {
            const auto *material = volume->material();
            if (!material) throw std::runtime_error("missing texture source material");
            add_texture_assignment(h, material->config.get());
        } else h.add_string("no-material");
    }
    // Resolve the exact underlay color namespace, without calling persistence
    // helpers (even on copies they may allocate process-global stable IDs).
    const auto &mixed = object.print()->mixed_filament_manager().mixed_filaments();
    h.add_unsigned(mixed.size());
    const auto physical = object.print()->config().filament_colour.values.size();
    for (const auto &recipe : mixed) {
        h.add_boolean(recipe.is_available(physical));
        h.add_string(recipe.display_color);
    }
}

} // namespace

namespace Detail {
std::string extrusion_contract_digest(const ExtrusionEntity &entity)
{
    Hasher h; add_entity(h, entity); return h.digest();
}

std::string surface_color_contract_digest(const SurfaceColorData &data)
{
    Hasher h; add_surface_color(h, data); return h.digest();
}

std::string layer_module_digest(const PrintObject &object, LayerModule module,
                                bool input, bool typed_slices, bool rebuild)
{
    Hasher h;
    h.add_string(module == LayerModule::Wall ? "wall-contract-v1" : "infill-contract-v2");
    h.add_boolean(input); h.add_boolean(typed_slices); h.add_boolean(rebuild);
    if (input) {
        if (!object.print() || !object.model_object()) throw std::runtime_error("unbound module input");
        add_config(h, object.print()->config(), module);
        add_config(h, object.config(), module);
        add_config(h, object.model_object()->config.get(), module);
        add_matrix(h, object.trafo_centered().matrix());
        h.add_point(object.center_offset());
        const auto box = object.bounding_box();
        h.add_point(box.min); h.add_point(box.max);
        h.add_floating_point(object.height());
        const auto &params = object.slicing_parameters();
        h.add_unsigned(params.base_raft_layers); h.add_unsigned(params.interface_raft_layers);
        h.add_floating_point(params.layer_height);
        h.add_floating_point(params.first_object_layer_height);
        h.add_boolean(params.first_object_layer_bridging);
        h.add_boolean(params.soluble_interface);
        h.add_floating_point(params.object_print_z_min); h.add_floating_point(params.object_print_z_max);
        bool mesh_needed = false;
        for (const PrintRegion &region : object.all_regions()) {
            const auto &config = region.config();
            if (module == LayerModule::Wall && config.fuzzy_skin.value != FuzzySkinType::None)
                throw std::runtime_error("fuzzy skin has hidden thread-local RNG state; deterministic wall input cannot be captured");
            if (module == LayerModule::Infill) {
                if (config.sparse_infill_pattern.value == ipLightning ||
                    (config.sparse_infill_pattern.value == ipLockedZag && config.locked_skeleton_infill_pattern.value == ipLightning))
                    throw std::runtime_error("Lightning has hidden global RNG state; deterministic infill input cannot be captured");
                mesh_needed |= config.sparse_infill_pattern.value == ipField ||
                               config.sparse_infill_pattern.value == ipAdaptiveCubic ||
                               config.sparse_infill_pattern.value == ipSupportCubic;
            }
        }
        if (module == LayerModule::Wall)
            for (const auto *volume : object.model_object()->volumes)
                if (!volume->fuzzy_skin_facets.empty())
                    throw std::runtime_error("painted fuzzy skin has uncaptured hidden RNG state");
        h.add_boolean(mesh_needed);
        if (mesh_needed) add_mesh(h, object.model_object()->raw_indexed_triangle_set());
        add_texture_dependencies(h, object);
        if (module == LayerModule::Infill) {
            h.add_boolean(automatic_no_wipe_tower_model_receiving_enabled(*object.print(), object));
            h.add_boolean(automatic_no_wipe_tower_mode_enabled(*object.print()));
            h.add_boolean(flush_into_skeleton_packing_mode_enabled(*object.print()));
            h.add_boolean(uses_native_single_filament_skin(*object.print()));
            h.add_boolean(object.print()->has_prime_volume_solid_skeleton());
        }
    } else if (module == LayerModule::Infill) {
        h.add_boolean(object.has_variable_section());
    }
    const auto layers = object.layers();
    h.add_unsigned(layers.size());
    for (const Layer *layer : layers) {
        if (!layer) throw std::runtime_error("null module layer");
        h.add_unsigned(layer->id()); h.add_floating_point(layer->slice_z);
        h.add_floating_point(layer->print_z); h.add_floating_point(layer->height);
        h.add_boolean(layer->lower_layer != nullptr); h.add_boolean(layer->upper_layer != nullptr);
        h.add_expolygons(layer->lslices); h.add_expolygons(layer->lslices_extrudable);
        h.add_unsigned(layer->regions().size());
        for (const LayerRegion *region : layer->regions()) {
            if (!region) throw std::runtime_error("null module layer region");
            if (input) {
                const auto &config = region->region().config();
                add_config(h, config, module);
                h.add_unsigned(region->region().texture_mapping_base_override());
                if (module == LayerModule::Wall) {
                    const auto &mixed = object.print()->mixed_filament_manager();
                    const auto physical = object.print()->config().filament_diameter.size();
                    const auto *recipe = mixed.mixed_filament_from_id(config.wall_filament.value, physical);
                    h.add_boolean(recipe != nullptr && recipe->has_inner_wall_overrides());
                    const int count = std::max(0, config.wall_loops.value - 1);
                    h.add_unsigned(count);
                    for (int index = 0; index < count; ++index)
                        h.add_unsigned(mixed.resolve_inner_wall_filament(config.wall_filament.value, physical, size_t(index)));
                }
            }
            add_surfaces(h, region->slices);
            h.add_expolygons(region->raw_slices);
            h.add_expolygons(region->unmodulated_raw_slices);
            h.add_expolygons(region->perimeter_path_modulation_v2_recovered_material);
            h.add_boolean(region->perimeter_path_modulation_v2_applied);
            h.add_boolean(region->native_slices_repaired);
            if (!input || module == LayerModule::Infill) {
                add_surfaces(h, region->fill_surfaces);
                h.add_expolygons(region->fill_expolygons);
                h.add_expolygons(region->fill_no_overlap_expolygons);
                add_entity(h, region->perimeters); add_entity(h, region->thin_fills);
                h.add_expolygons(region->single_wall_top_regions);
                h.add_boolean(region->all_inner);
                h.add_unsigned(region->unsupported_bridge_edges.size());
                for (const auto &edge : region->unsupported_bridge_edges) add_polyline(h, edge);
            }
            if (module == LayerModule::Infill) {
                if (input) add_runtime_infill(h, object, *region);
                else {
                    add_entity(h, region->fills);
                    h.add_boolean(region->skeleton_flush_density_replaced);
                }
            }
        }
        if (!input && module == LayerModule::Wall && object.print()->config().z_direction_outwall_speed_continuous.value) {
            h.add_unsigned(layer->loop_nodes.size());
            for (const auto &node : layer->loop_nodes) {
                h.add_integer(node.node_id); h.add_integer(node.loop_id); h.add_integer(node.merged_id);
                h.add_boolean(node.node_contour.is_loop);
                h.add_unsigned(node.node_contour.pts.size());
                for (const auto &point : node.node_contour.pts) h.add_point(point);
                add_numbers(h, node.node_contour.widths);
                h.add_point(node.bbox.min); h.add_point(node.bbox.max);
                add_numbers(h, node.upper_node_id); add_numbers(h, node.lower_node_id);
            }
        }
    }
    return h.digest();
}
} // namespace Detail

void fingerprint_prepared_infill_if_needed(const PrintObject &object, bool typed_slices) noexcept
{
    if (!Detail::fingerprint_collection_enabled()) return;
    const auto target = Detail::find_target(object);
    if (!target.fingerprint_enabled()) return;
    try {
        // Object boundary, before layer workers; no duplicate expensive hashing.
        if (target.fingerprint_report->has_open_module_boundary(target.scope, "infill")) return;
        Hasher h;
        h.add_string("prepared-infill-input-v1");
        h.add_string(Detail::layer_module_digest(object, LayerModule::Infill, true, typed_slices, false));
        target.fingerprint_report->record_module_boundary(target.scope, "infill", true, h.digest());
    } catch (const std::exception &error) {
        target.fingerprint_report->record_error(target.scope, "module.infill.input", error.what());
    } catch (...) {
        target.fingerprint_report->record_error(target.scope, "module.infill.input", "unknown prepared infill fingerprint error");
    }
}

void fingerprint_layer_module(const PrintObject &object, LayerModule module,
                              bool input, bool typed_slices, bool rebuild) noexcept
{
    if (!Detail::fingerprint_collection_enabled()) return;
    const auto target = Detail::find_target(object);
    if (!target.fingerprint_enabled()) return;
    const char *name = module == LayerModule::Wall ? "wall" : "infill";
    const char *path = module == LayerModule::Wall ?
        (input ? "module.wall.input" : "module.wall.output") :
        (input ? "module.infill.input" : "module.infill.output");
    try {
        target.fingerprint_report->record_module_boundary(target.scope, name, input,
            Detail::layer_module_digest(object, module, input, typed_slices, rebuild));
    } catch (const std::exception &error) {
        try { target.fingerprint_report->record_error(target.scope, path, error.what()); } catch (...) {}
    } catch (...) {
        try { target.fingerprint_report->record_error(target.scope, path, "unknown module fingerprint error"); } catch (...) {}
    }
}

} // namespace Slic3r::Diagnostics
#endif
