#include "ModelArrange.hpp"

#include <libslic3r/Model.hpp>
#include <libslic3r/ModelInstance.hpp>
#include <libslic3r/ModelVolume.hpp>
#include <libslic3r/Geometry/ConvexHull.hpp>
#include <libslic3r/Print.hpp>
#include <libslic3r/VirtualFilamentResolver.hpp>

#include "FDM/Filament.hpp"
#include "libslic3r/FDM/Filament.hpp"
#include "MTUtils.hpp"

#include <algorithm>

namespace Slic3r {

static void append_unique_extruder_id(std::vector<int>& extruders, int extruder_id)
{
    if (extruder_id <= 0)
        return;
    if (std::find(extruders.begin(), extruders.end(), extruder_id) == extruders.end())
        extruders.push_back(extruder_id);
}

static std::vector<int> resolve_arrange_extruder_ids(
    const std::vector<int>   &runtime_ids_1based,
    const DynamicPrintConfig &config)
{
    std::vector<unsigned int> runtime_ids;
    runtime_ids.reserve(runtime_ids_1based.size());
    for (const int runtime_id_1based : runtime_ids_1based)
        if (runtime_id_1based > 0)
            runtime_ids.emplace_back(static_cast<unsigned int>(runtime_id_1based));

    const PhysicalFilamentCandidateResolution resolved =
        resolve_runtime_filament_candidates(runtime_ids, config);
    std::vector<int> physical_ids;
    physical_ids.reserve(resolved.physical_ids_1based.size());
    for (const unsigned int physical_id_1based : resolved.physical_ids_1based)
        physical_ids.emplace_back(static_cast<int>(physical_id_1based));

    // ArrangePolygon historically requires a non-empty vector. Zero is an
    // explicit unresolved sentinel: it is never used as a physical-array index
    // or counted as a tool by arrange consumers.
    if (physical_ids.empty())
        physical_ids.emplace_back(0);
    return physical_ids;
}

static std::vector<int> get_arrange_group_extruder_ids(ModelInstance* instance, const DynamicPrintConfig& config)
{
    std::vector<int> extruders;
    ModelObject* obj = instance->get_object();

    for (const ModelVolume* volume : obj->volumes) {
        if (!volume->is_model_part())
            continue;
        for (int extruder_id : volume->get_extruders())
            append_unique_extruder_id(extruders, extruder_id);
    }

    for (const auto& layer_range : obj->layer_config_ranges) {
        if (!layer_range.second.has("extruder"))
            continue;
        const int extruder_id = layer_range.second.option("extruder")->getInt();
        append_unique_extruder_id(extruders, extruder_id);
    }

    auto support_enabled_opt = obj->get_config_value<ConfigOptionBool>(config, "enable_support");
    const bool support_enabled = support_enabled_opt && support_enabled_opt->getBool();
    if (support_enabled) {
        if (auto support_filament_opt = obj->get_config_value<ConfigOptionInt>(config, "support_filament"))
            append_unique_extruder_id(extruders, support_filament_opt->getInt());
        if (auto support_interface_filament_opt = obj->get_config_value<ConfigOptionInt>(config, "support_interface_filament"))
            append_unique_extruder_id(extruders, support_interface_filament_opt->getInt());
    }

    if (extruders.empty())
        append_unique_extruder_id(extruders, 1);

    return extruders;
}
arrangement::ArrangePolygons get_arrange_polys(const Model &model, ModelInstancePtrs &instances)
{
    size_t count = 0;
    for (auto obj : model.objects) count += obj->instances.size();

    ArrangePolygons input;
    input.reserve(count);
    instances.clear(); instances.reserve(count);
    ArrangePolygon ap;
    for (ModelObject *mo : model.objects)
        for (ModelInstance *minst : mo->instances) {
            minst->get_arrange_polygon(&ap);
            input.emplace_back(ap);
            instances.emplace_back(minst);
        }

    return input;
}

bool apply_arrange_polys(ArrangePolygons &input, ModelInstancePtrs &instances, VirtualBedFn vfn)
{
    bool ret = true;

    for(size_t i = 0; i < input.size(); ++i) {
        if (input[i].bed_idx != 0) { ret = false; if (vfn) vfn(input[i]); }
        if (input[i].bed_idx >= 0)
            instances[i]->apply_arrange_result(input[i].translation.cast<double>(),
                                               input[i].rotation);
    }

    return ret;
}

Slic3r::arrangement::ArrangePolygon get_arrange_poly(const Model &model)
{
    ArrangePolygon ap;
    Points &apts = ap.poly.contour.points;
    for (const ModelObject *mo : model.objects)
        for (const ModelInstance *minst : mo->instances) {
            ArrangePolygon obj_ap;
            minst->get_arrange_polygon(&obj_ap);
            ap.poly.contour.rotate(obj_ap.rotation);
            ap.poly.contour.translate(obj_ap.translation.x(), obj_ap.translation.y());
            const Points &pts = obj_ap.poly.contour.points;
            std::copy(pts.begin(), pts.end(), std::back_inserter(apts));
        }

    apts = std::move(Geometry::convex_hull(apts).points);
    return ap;
}

void duplicate(Model &model, Slic3r::arrangement::ArrangePolygons &copies, VirtualBedFn vfn)
{
    for (ModelObject *o : model.objects) {
        // make a copy of the pointers in order to avoid recursion when appending their copies
        ModelInstancePtrs instances = o->instances;
        o->instances.clear();
        for (const ModelInstance *i : instances) {
            for (arrangement::ArrangePolygon &ap : copies) {
                if (ap.bed_idx != 0) vfn(ap);
                ModelInstance *instance = o->add_instance(*i);
                Vec2d pos = unscale(ap.translation);
                instance->set_offset(instance->get_offset() + to_3d(pos, 0.));
            }
        }
        o->invalidate_bounding_box();
    }
}

void duplicate_objects(Model &model, size_t copies_num)
{
    for (ModelObject *o : model.objects) {
        // make a copy of the pointers in order to avoid recursion when appending their copies
        ModelInstancePtrs instances = o->instances;
        for (const ModelInstance *i : instances)
            for (size_t k = 2; k <= copies_num; ++ k)
                o->add_instance(*i);
    }
}

// Set up arrange polygon for a ModelInstance and Wipe tower
template<class T>
arrangement::ArrangePolygon get_arrange_poly(T obj, const Slic3r::DynamicPrintConfig& config)
{
    ArrangePolygon ap = obj.get_arrange_polygon(config);
    //BBS: always set bed_idx to 0 to use original transforms with no bed_idx
    //if this object is not arranged, it can keep the original transforms
    //ap.bed_idx        = ap.translation.x() / bed_stride_x(plater);
    ap.bed_idx = 0;
    ap.setter = [obj](const ArrangePolygon& p) {
        if (p.is_arranged()) {
            Vec2d t = p.translation.cast<double>();
            //BBS: change to sudoku-style computation, do it in partplate list
            //t.x() += p.bed_idx * bed_stride(plater);
            //t.x() += col * bed_stride_x(plater);
            //t.y() -= row * bed_stride_y(plater);
            T{ obj }.apply_arrange_result(t, p.rotation, p.itemid);
        }
    };

    return ap;
}

template<>
arrangement::ArrangePolygon get_arrange_poly(ModelInstance* inst, const Slic3r::DynamicPrintConfig& config)
{
    return get_arrange_poly(PtrWrapper{ inst },config);
}

ArrangePolygon get_instance_arrange_poly(ModelInstance* instance, const Slic3r::DynamicPrintConfig& config)
{
    ArrangePolygon ap = get_arrange_poly(PtrWrapper{ instance }, config);
    const std::vector<int> runtime_extrude_ids = ap.extrude_ids;
    const std::vector<int> runtime_group_extrude_ids =
        get_arrange_group_extruder_ids(instance, config);
    ap.extrude_ids = resolve_arrange_extruder_ids(runtime_extrude_ids, config);
    ap.arrange_group_extrude_ids = runtime_group_extrude_ids == runtime_extrude_ids ?
        ap.extrude_ids : resolve_arrange_extruder_ids(runtime_group_extrude_ids, config);

    const auto primary_physical = std::find_if(
        ap.extrude_ids.begin(), ap.extrude_ids.end(),
        [](int id_1based) { return id_1based > 0; });
    const int primary_physical_id =
        primary_physical == ap.extrude_ids.end() ? 0 : *primary_physical;
    const size_t primary_physical_index = primary_physical_id > 0 ?
        static_cast<size_t>(primary_physical_id - 1) : size_t(0);

    // BBS: add temperature information. Virtual IDs have already been
    // expanded; unresolved ID 0 must never reach a physical config array.
    if (config.has("curr_bed_type")) {
        ap.bed_temp = 0;
        ap.first_bed_temp = 0;
        BedType curr_bed_type = config.opt_enum<BedType>("curr_bed_type");

        const ConfigOptionInts* bed_opt = config.option<ConfigOptionInts>(get_bed_temp_key(curr_bed_type));
        if (primary_physical_id > 0 && bed_opt != nullptr &&
            primary_physical_index < bed_opt->values.size())
            ap.bed_temp = bed_opt->values[primary_physical_index];

        const ConfigOptionInts* bed_opt_1st_layer = config.option<ConfigOptionInts>(get_bed_temp_1st_layer_key(curr_bed_type));
        if (primary_physical_id > 0 && bed_opt_1st_layer != nullptr &&
            primary_physical_index < bed_opt_1st_layer->values.size())
            ap.first_bed_temp = bed_opt_1st_layer->values[primary_physical_index];
    }

    if (primary_physical_id > 0) {
        if (const ConfigOptionInts *opt = config.option<ConfigOptionInts>("nozzle_temperature");
            opt != nullptr && primary_physical_index < opt->values.size())
            ap.print_temp = opt->values[primary_physical_index];
        if (const ConfigOptionInts *opt = config.option<ConfigOptionInts>("nozzle_temperature_initial_layer");
            opt != nullptr && primary_physical_index < opt->values.size())
            ap.first_print_temp = opt->values[primary_physical_index];
        if (const ConfigOptionInts *opt = config.option<ConfigOptionInts>("temperature_vitrification");
            opt != nullptr && primary_physical_index < opt->values.size())
            ap.vitrify_temp = opt->values[primary_physical_index];
    }

    // Combine material compatibility across every physical component of a
    // FullSpectrum or Texture assignment.
    auto* filament_types_opt = dynamic_cast<const ConfigOptionStrings*>(config.option("filament_type"));
    if (filament_types_opt) {
        std::set<int> filament_temp_types;
        for (const int physical_id_1based : ap.extrude_ids) {
            if (physical_id_1based <= 0)
                continue;
            const size_t physical_index = static_cast<size_t>(physical_id_1based - 1);
            if (physical_index >= filament_types_opt->values.size())
                continue;
            const std::string &type_str = filament_types_opt->values[physical_index];
            const int temp_type = creality::Filament::get_filament_temp_type(type_str);
            filament_temp_types.insert(temp_type);
        }
        if (!filament_temp_types.empty())
            ap.filament_temp_type = creality::Filament::get_compatible_filament_type(filament_temp_types);
    }

    // get brim width
    auto obj = instance->get_object();

    ap.brim_width = 1.0;
    // For by-layer printing, need to shrink bed a little, so the support won't go outside bed.
    // We set it to 5mm because that's how much a normal support will grow by default.
    // normal support 5mm, other support 22mm, no support 0mm
    auto supp_type_ptr = obj->get_config_value<ConfigOptionBool>(config, "enable_support");
    auto support_type_ptr = obj->get_config_value<ConfigOptionEnum<SupportType>>(config, "support_type");
    auto support_type = support_type_ptr->value;
    auto enable_support = supp_type_ptr->getBool();
    int support_int = support_type_ptr->getInt();

    if (enable_support && (support_type == stNormalAuto || support_type == stNormal))
        ap.brim_width = 6.0;
    else if (enable_support) {
#if AUTO_CONVERT_3MF
        ap.brim_width       = 50.0; 
        ap.has_tree_support = true;
#else
        ap.brim_width = 24.0; // 2*MAX_BRANCH_RADIUS_FIRST_LAYER
        ap.has_tree_support = true;
#endif
    }

    auto size = obj->instance_convex_hull_bounding_box(instance).size();
    ap.height = size.z();
    ap.name = obj->name;
    return ap;
}

} // namespace Slic3r
