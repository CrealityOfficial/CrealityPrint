#include "SupportMergePlan.hpp"
#include "MultiDiameterModel.hpp"
#include "ClipperUtils.hpp"
#include "Clipper2Utils.hpp"
#include "Flow.hpp"
#include "Layer.hpp"
#include "Print.hpp"
#include "support_new/SupportMaterial.hpp"
#include "support_new/SupportCommon.hpp"
#include "support_new/TreeSupport.hpp"
#include "nlohmann/json.hpp"

#include <boost/multiprecision/cpp_int.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <map>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace Slic3r::MultiDiameter {
namespace {
void check_cancel(const std::function<void()> &cancel) { if (cancel) cancel(); }
double bottom(const LayerGrid &grid, size_t i) { return i ? grid.print_z[i - 1] : grid.bottom_z; }
bool overlaps(double a, double b, double c, double d) { return b > c + EPSILON && d > a + EPSILON; }
void add(Polygons &to, const Polygons &from) { to.insert(to.end(), from.begin(), from.end()); }
PlanError error(const PrintObject &source, RegionRole role, double low, double high,
                PlanErrorCode code, const std::string &reason, unsigned filament = invalid_tool)
{
    std::ostringstream message;
    message << (is_tree(source.config().support_type.value) ? "Tree support object " : "Ordinary support object ")
            << source.id().id << ", "
            << (role == RegionRole::SupportInterface ? "interface" : "base")
            << ", Z [" << low << ", " << high << "]: " << reason;
    if (filament != invalid_tool) message << " (material " << filament + 1 << ")";
    else {
        const int explicit_slot = role == RegionRole::SupportInterface ? source.config().support_interface_filament.value : source.config().support_filament.value;
        message << (explicit_slot > 0 ? " (explicit material " : " (default material, slot ") << explicit_slot << ")";
    }
    PlanError result {code, message.str()};
    result.region = RegionRef{source.id().id, invalid_index};
    result.print_z = high;
    if (filament != invalid_tool) result.filament_id = filament;
    return result;
}
// Native support may retain only the sparse projection after removing a dense
// interface. It is still a contact source and must keep its material association.
const Polygons &contact_footprint(const SupportGeneratorLayer &contact)
{
    if (!contact.polygons.empty()) return contact.polygons;
    if (contact.contact_polygons && !contact.contact_polygons->empty()) return *contact.contact_polygons;
    if (contact.overhang_polygons && !contact.overhang_polygons->empty()) return *contact.overhang_polygons;
    if (contact.enforcer_polygons && !contact.enforcer_polygons->empty()) return *contact.enforcer_polygons;
    return contact.polygons;
}
} // namespace

// The support workspace is independent of both the live object's old support
// cache and the immutable model result. Resolved IDs are set before constructing
// SupportParameters, so material relationships and every Flow use the same IDs.
class SupportPlanningWorkspace {
public:
    std::shared_ptr<PrintObject> object;
    SupportPlanningWorkspace(const PrintObject &source, const ModelWallPlan &model)
    {
        const auto &settled = ModelPlanning::settled_model_geometry(model);
        std::vector<size_t> regions(model.regions.size());
        std::iota(regions.begin(), regions.end(), size_t(0));
        object = std::shared_ptr<PrintObject>(new PrintObject(source, PrintObject::DetachedSurfaceTag{}, regions), [](PrintObject *value) { delete value; });
        for (size_t i = 0; i < model.grid.print_z.size(); ++i) {
            Layer *layer = object->add_layer(int(i), model.grid.print_z[i] - bottom(model.grid, i),
                model.grid.print_z[i], model.slice_z[i], model.outer_wall_width[i]);
            if (i) { layer->lower_layer = object->get_layer(int(i - 1)); layer->lower_layer->upper_layer = layer; }
            Polygons above;
            if (i + 1 < model.grid.print_z.size())
                for (const auto &region : settled) add(above, to_polygons(region[i + 1]));
            for (size_t r = 0; r < regions.size(); ++r) {
                auto *target = layer->add_region(&object->printing_region(r));
                const ExPolygons &area = settled[r][i];
                target->raw_slices = area;
                // Bottom-contact detection needs full top faces, including walls.
                target->slices.set(diff_ex(area, union_ex(above)), stTop);
                target->slices.append(intersection_ex(area, union_ex(above)), stInternal);
                // Native tree roof direction follows the settled model bridge surfaces.
                if (r < model.fine_surfaces.size() && i < model.fine_surfaces[r].size()) {
                    target->fill_surfaces = model.fine_surfaces[r][i].surfaces;
                    target->fill_no_overlap_expolygons = model.fine_surfaces[r][i].no_overlap;
                }
            }
            layer->make_slices();
        }
    }
    void set_tree_style(SupportMaterialStyle style) { object->m_config.support_style.value = style; }
    void set_materials(unsigned base, unsigned interface)
    {
        object->m_config.support_filament.value = int(base + 1);
        object->m_config.support_interface_filament.value = int(interface + 1);
        const auto resolved = SlicingParameters::create_from_config(object->print()->config(), object->m_config,
            object->model_object()->max_z(), object->object_extruders(), {base}, {interface},
            object->print()->shrinkage_compensation(),
            object->m_slicing_params.layer_grid_subdivision);
        // Rebind nozzle-dependent support geometry without changing the settled
        // model's fine grid, first layer, object height or layer-height limits.
        auto &slicing = object->m_slicing_params;
        slicing.max_suport_layer_height = resolved.max_suport_layer_height;
        slicing.xy_distance_overhang = resolved.xy_distance_overhang;
        slicing.threshold_rad = resolved.threshold_rad;
        slicing.use_xy_distance_overhang = resolved.use_xy_distance_overhang;
        slicing.soluble_interface = resolved.soluble_interface;
        slicing.gap_raft_object = resolved.gap_raft_object;
        slicing.gap_object_support = resolved.gap_object_support;
        slicing.gap_support_object = resolved.gap_support_object;
    }
    SupportParameters parameters(unsigned base, unsigned interface)
    {
        set_materials(base, interface);
        // Construct each nozzle's nominal Flow at the native fine-layer height.
        // A thick base task must not force that height into a finer interface Flow.
        SupportParameters params(*object);
        params.can_merge_support_regions = base == interface;
        return params;
    }
};

namespace {
std::vector<unsigned> model_materials(const ModelWallPlan &model, double low, double high)
{
    std::set<unsigned> materials;
    for (const auto &patch : model.wall_patches())
        if (overlaps(low, high, patch.band.span.bottom_z, patch.band.span.top_z))
            materials.insert(model.regions[patch.region].nozzle.filament_id);
    for (const auto &fill : model.fill_patches)
        if (overlaps(low, high, fill.band.span.bottom_z, fill.band.span.top_z))
            materials.insert(fill.nozzle.filament_id);
    return {materials.begin(), materials.end()};
}

// Only carriers with generated extrusion can supply a default tool at their print Z.
template<class Visitor>
void visit_model_deposition(const ModelWallPlan &model, Visitor visit)
{
    for (size_t i = 0; i < model.wall_patches().size(); ++i) {
        const auto &patch = model.wall_patches()[i];
        const auto &output = model.walls[i];
        if (output.wall_carrier_patch_id == patch.id && (!output.perimeters.empty() || !output.thin_fills.empty()))
            visit(patch.band, model.regions[patch.region].nozzle);
    }
    for (size_t i = 0; i < model.fill_patches.size(); ++i) {
        const auto &patch = model.fill_patches[i];
        if (model.fills[i].fill_carrier_patch_id == patch.id && !model.fills[i].fills.empty())
            visit(patch.band, patch.nozzle);
    }
}

bool allows_default_support_base(const PrintObject &source, unsigned filament)
{
    const auto &print = source.print()->config();
    const auto &object = source.config();
    return !print.filament_soluble.get_at(filament) && !print.filament_is_support.get_at(filament) &&
           !(object.support_interface_not_for_body.value && object.support_interface_filament.value > 0 &&
             filament + 1 == unsigned(object.support_interface_filament.value));
}

// Resolve the eligible tools once per object. Changing an active model
// filament at one height must not create another set of support columns.
std::vector<NozzleAssignment> support_nozzles(const PrintObject &source, const ModelWallPlan &model, RegionRole role)
{
    const auto &config = source.config();
    const auto &print = source.print()->config();
    const int pinned = role == RegionRole::SupportBase ? config.support_filament.value : config.support_interface_filament.value;
    const double high = model.grid.print_z.back();
    std::vector<unsigned> materials;
    if (pinned > 0) materials.push_back(unsigned(pinned - 1));
    else materials = model_materials(model, model.grid.bottom_z, high);
    std::vector<NozzleAssignment> out;
    for (unsigned id : materials) {
        if (pinned == 0 && role == RegionRole::SupportBase && !allows_default_support_base(source, id)) continue;
        auto nozzle = resolve_nozzle_assignment(print, id);
        if (const auto *value = std::get_if<NozzleAssignment>(&nozzle)) out.push_back(*value);
    }
    std::vector<unsigned> active;
    visit_model_deposition(model, [&](const LayerBand &band, const NozzleAssignment &nozzle) {
        if (std::abs(band.span.top_z - high) <= EPSILON) active.push_back(nozzle.filament_id);
    });
    std::stable_sort(out.begin(), out.end(), [role, &active](const auto &a, const auto &b) {
        if (std::abs(a.diameter - b.diameter) > EPSILON)
            return role == RegionRole::SupportInterface ? a.diameter < b.diameter : a.diameter > b.diameter;
        const bool a_active = std::find(active.begin(), active.end(), a.filament_id) != active.end();
        const bool b_active = std::find(active.begin(), active.end(), b.filament_id) != active.end();
        if (a_active != b_active) return a_active;
        return a.filament_id < b.filament_id;
    });
    return out;
}

Polygons clipped_area(const PrintObject &source, const ModelWallPlan &model,
                     const Polygons &area, double low, double high)
{
    Polygons forbidden;
    for (const auto &patch : model.wall_patches())
        if (overlaps(low, high, patch.band.span.bottom_z, patch.band.span.top_z))
            add(forbidden, to_polygons(patch.area));
    if (forbidden.empty()) return area;
    const double gap = low <= EPSILON ? source.config().support_object_first_layer_gap.value :
                                      PrintObjectSupportMaterial::resolved_xy_distance(source.config());
    return diff(area, offset(union_(forbidden), float(scale_(gap))));
}

// Integer clipping may leave an island only one coordinate unit wide. Probe
// at clipping precision, independently of nozzle size; keep every surviving
// island's original contour rather than shrinking or expanding the demand.
constexpr coord_t support_clip_tolerance = 2;
ExPolygons retain_support_islands(ExPolygons islands, size_t *removed = nullptr)
{
    islands.erase(std::remove_if(islands.begin(), islands.end(), [&](const ExPolygon &island) {
        if (!offset_ex(ExPolygons {island}, -float(support_clip_tolerance), jtRound, 0.25).empty()) return false;
        if (removed) ++*removed;
        return true;
    }), islands.end());
    return islands;
}

// A single Boolean result already describes disjoint interiors. A rounded
// common edge may reverse a ring; recover holes by nesting, never by winding.
// Raw generator rows and independent tasks may overlap and still use NonZero.
bool split_support_folds(const Polygons &result, Polygons &rings)
{
    // Two contours may just touch. Repeated visits to the same junction can
    // multiply coincident edges on each subsequent cut and stall PolyTree.
    // Split only these cuts as flat paths, before building hole ownership.
    Points vertices = to_points(result);
    std::sort(vertices.begin(), vertices.end());
    for (size_t i = 2; i < vertices.size(); ++i)
        if (vertices[i] == vertices[i - 2])
            return try_union_2(result, Clipper2Lib::FillRule::EvenOdd, rings);
    return false;
}

Polygons support_clipping_rings(const Polygons &result)
{
    Polygons rings;
    if (split_support_folds(result, rings)) return rings;
    return union_(result, ClipperLib::pftEvenOdd);
}

ExPolygons support_clipping_islands(const Polygons &result)
{
    if (result.empty()) return {};
    Polygons rings;
    const Polygons &boundaries = split_support_folds(result, rings) ? rings : result;
    return retain_support_islands(union_ex(boundaries, ClipperLib::pftEvenOdd));
}

ExPolygons support_overlap(const ExPolygons &a, const ExPolygons &b)
{
    return support_clipping_islands(intersection(a, b));
}

ValidationResult validate_support_height(const PrintObject &source, const SupportTask &task)
{
    if (!std::isfinite(task.span.bottom_z) || !std::isfinite(task.span.top_z) || !std::isfinite(task.span.height) ||
        !std::isfinite(task.actual_height) || task.actual_height <= EPSILON || task.span.bottom_z < -EPSILON ||
        std::abs(task.span.top_z - task.span.bottom_z - task.span.height) > EPSILON ||
        std::abs(task.actual_height - task.span.height) > EPSILON || task.bed_contact != (task.span.bottom_z <= EPSILON))
        return error(source, task.role, task.span.bottom_z, task.span.top_z, PlanErrorCode::InvalidHeight,
            "inconsistent actual span/height/bed contact", task.nozzle.filament_id);
    // A short root under a contact may have no room for a full bed band.
    // Keep its native Flow and limit speed at export. Tower bands are checked separately.
    if (task.bed_contact && is_tree(source.config().support_type.value) &&
        (validate_z_span(task.span) || task.span.height > task.nozzle.heights.maximum + EPSILON))
        return error(source, task.role, task.span.bottom_z, task.span.top_z, PlanErrorCode::InvalidHeight,
            "native tree bed span is invalid or exceeds the selected nozzle maximum", task.nozzle.filament_id);
    // Above the bed the nozzle window constrains optional merges. Native
    // contact layers keep their actual thickness.
    if (task.cross_section == DepositionCrossSection::RoundBridge && task.actual_height > task.nozzle.diameter + EPSILON)
        return error(source, task.role, task.span.bottom_z, task.span.top_z, PlanErrorCode::InvalidHeight,
            "round support contact exceeds its nozzle diameter", task.nozzle.filament_id);
    return std::nullopt;
}

void actual_top_contact(const PrintObject &source, const ModelWallPlan &model,
    const PrintObject &support_object, SupportGeneratorLayer &contact)
{
    const size_t idx = contact.idx_object_layer_above;
    if (idx >= model.grid.print_z.size()) return;
    // The native synchronized path has already selected a model layer and its
    // height. Replacing it with face minus an authored gap would move it off-grid.
    if (!source.print()->config().independent_support_layer_height) return;
    double face = bottom(model.grid, idx);
    const double gap = support_object.slicing_parameters().gap_support_object;
    for (size_t i = 0; i < model.fill_patches.size(); ++i) {
        const auto &patch = model.fill_patches[i];
        if (patch.band.bottom_layer != idx || intersection(contact_footprint(contact), to_polygons(patch.surface.expolygon)).empty()) continue;
        const double actual = gap > EPSILON && model.fills[i].cross_section == DepositionCrossSection::RoundBridge ?
            patch.band.span.top_z - model.fills[i].actual_height : patch.band.span.bottom_z;
        face = std::min(face, actual);
    }
    contact.print_z = face - gap;
    if (contact.height > 0. && contact.print_z > 0.)
        contact.height = std::min(contact.height, contact.print_z);
    // Zero is the native non-soluble contact's unknown-height sentinel, including
    // a below-bed contact awaiting native rejection. Never turn it negative.
    // Native scheduling, not model layer height, resolves it below.
    contact.bottom_z = contact.print_z - contact.height;
    contact.bridging = false;
}

ValidationResult generate_paths(SupportPlanningWorkspace &workspace, const PrintObject &source,
    SupportTask &task, size_t ordinal, const std::function<void()> &cancel,
    const std::vector<const SupportTask *> &members = {}, nlohmann::json *failure_diagnostic = nullptr)
{
    check_cancel(cancel);
    auto &object = *workspace.object;
    auto params = workspace.parameters(task.base_filament_id, task.interface_filament_id);
    if (task.bed_contact && task.role == RegionRole::SupportBase)
        params.first_layer_flow = params.first_layer_flow.with_height(float(task.actual_height));
    object.clear_support_layers();
    // Preserve the final Z ordinal's native pattern phase. Empty prefix layers
    // prevent an above-bed task from being mistaken for a first support layer.
    const size_t prefix = task.bed_contact ? 0 : (ordinal & 1 ? 1 : 2);
    for (size_t i = 0; i < prefix; ++i)
        object.add_support_layer(int(i), int(i), task.span.bottom_z / (prefix + 1), task.span.bottom_z * (i + 1) / (prefix + 1));
    auto *output = object.add_support_layer(int(prefix), int(ordinal), task.actual_height, task.span.top_z);

    // Keep contact and interface semantics until the native generator performs
    // its own compatible merge, including contact loops and bottom-contact Flow.
    std::array<SupportGeneratorLayer, 5> native_layers;
    auto append_member = [&](const SupportTask &member) {
        check_cancel(cancel);
        auto &layer = native_layers[size_t(member.kind)];
        add(layer.polygons, to_polygons(member.area));
        if (!member.overhang.empty()) {
            if (!layer.overhang_polygons) layer.overhang_polygons = std::make_unique<Polygons>();
            add(*layer.overhang_polygons, member.overhang);
        }
    };
    if (members.empty()) append_member(task);
    else for (const auto *member : members) append_member(*member);
    SupportGeneratorLayersPtr empty, top, lower, base, interface, transition;
    unsigned kind_mask = 0;
    for (size_t i = 0; i < native_layers.size(); ++i) {
        auto &layer = native_layers[i];
        if (layer.polygons.empty()) continue;
        kind_mask |= 1u << i;
        const auto kind = SupportTaskKind(i);
        layer.layer_type = kind == SupportTaskKind::TopContact ? sltTopContact :
            kind == SupportTaskKind::BottomContact ? sltBottomContact :
            kind == SupportTaskKind::Interface || kind == SupportTaskKind::Transition ? sltTopInterface : sltBase;
        layer.height = task.actual_height; layer.print_z = task.span.top_z;
        layer.bottom_z = task.span.bottom_z; layer.polygons = union_(layer.polygons);
        if (layer.overhang_polygons) *layer.overhang_polygons = union_(*layer.overhang_polygons);
        layer.up = task.upper_transition;
        layer.bridging = task.cross_section == DepositionCrossSection::RoundBridge;
        if (kind == SupportTaskKind::TopContact) top.push_back(&layer);
        else if (kind == SupportTaskKind::BottomContact) lower.push_back(&layer);
        else if (kind == SupportTaskKind::Transition) transition.push_back(&layer);
        else if (task.role == RegionRole::SupportInterface) interface.push_back(&layer);
        else base.push_back(&layer);
    }
    generate_support_toolpaths(object, object.support_layers(), object.config(), params, object.slicing_parameters(),
        empty, lower, top, base, interface, transition, true);
    task.paths = std::move(output->support_fills);
    // Support export applies the default region, never the last model region.
    const auto &path_config = source.print()->default_region_config();
    const size_t omitted_loops = remove_native_empty_loops(task.paths,
        path_config, task.nozzle.diameter, task.bed_contact, cancel);
    if (omitted_loops)
        BOOST_LOG_TRIVIAL(warning) << "[K3 native empty loops] object=" << source.id().id
            << " source=support task=" << task.id << " material=" << task.nozzle.filament_id + 1
            << " z=" << task.span.top_z << " height=" << task.actual_height << " removed=" << omitted_loops
            << " seam_gap_mm=" << path_config.seam_gap.get_abs_value(task.nozzle.diameter)
            << " action=no_execution_entity reason=native_seam_gap_consumes_loop";
    if (!task.paths.empty()) return std::nullopt;

    const Flow flow = task.cross_section == DepositionCrossSection::RoundBridge ?
        Flow::bridging_flow(float(task.actual_height), params.support_material_bottom_interface_flow.nozzle_diameter()) :
        task.role == RegionRole::SupportInterface ? params.support_material_interface_flow.with_height(float(task.actual_height)) :
        task.bed_contact && task.kind == SupportTaskKind::Base ? params.first_layer_flow :
        params.support_material_flow.with_height(float(task.actual_height));
    double fill_angle = params.interface_angle;
    double density = params.interface_density;
    if (task.role == RegionRole::SupportBase && task.kind != SupportTaskKind::Transition) {
        fill_angle = task.bed_contact ? Geometry::deg2rad(float(object.config().support_angle.value + 90.)) :
            object.config().support_base_pattern == smpRectilinearGrid && (prefix & 1) ? params.interface_angle : params.base_angle;
        density = task.bed_contact ? object.config().raft_first_layer_density.value * 0.01 : params.support_density;
    } else if (object.config().support_interface_pattern == smipRectilinearInterlaced)
        fill_angle += (prefix & 1) ? M_PI_2 : 0.;
    else if (object.config().support_interface_pattern != smipRectilinear && params.support_style != smsGrid)
        fill_angle = params.raft_interface_angle(ordinal);
    if (failure_diagnostic) {
        const bool base_task = task.role == RegionRole::SupportBase && task.kind != SupportTaskKind::Transition;
        const bool flange = base_task && task.bed_contact;
        const bool without_infill = base_task && !flange && prefix > 0 && object.config().support_base_pattern == smpNone;
        *failure_diagnostic = {{"flow_width", flow.width()}, {"flow_height", flow.height()},
            {"flow_mm3_per_mm", flow.mm3_per_mm()}, {"flow_spacing_mm", flow.spacing()},
            {"native_input_spacing_mm", flange ? params.first_layer_flow.spacing() : base_task ? params.support_material_flow.spacing() : params.support_material_interface_flow.spacing()},
            {"native_density", without_infill ? 0. : density}, {"native_input_angle_rad", fill_angle},
            {"with_sheath", base_task && (flange || without_infill || params.with_sheath)},
            {"probe_ordinal", ordinal}, {"prefix", prefix}, {"bed_contact", task.bed_contact},
            {"config_base_pattern", int(object.config().support_base_pattern.value)},
            {"config_interface_pattern", int(object.config().support_interface_pattern.value)},
            {"native_fill_pattern", int(flange ? ipRectilinear : base_task ? params.base_fill_pattern : params.contact_fill_pattern)},
            {"alternate_phase_tested", false}, {"interface_outline_fallback", true}};
    }
    // Report the actual native geometry and Flow if a settled group is empty.
    // Optional merge planning may roll the whole candidate back to native spans.
    if (task.id != 0)
        BOOST_LOG_TRIVIAL(warning) << "[K3 support paths] object=" << source.id().id
        << " task=" << task.id << " source_count=" << (members.empty() ? 1 : members.size())
        << " kind_mask=" << kind_mask << " role=" << int(task.role)
        << " bottom=" << task.span.bottom_z << " top=" << task.span.top_z
        << " height=" << task.actual_height << " material=" << task.nozzle.filament_id + 1
        << " physical_nozzle=" << task.nozzle.physical_nozzle_id << " diameter=" << task.nozzle.diameter
        << " flow_width=" << flow.width() << " flow_height=" << flow.height()
        << " flow_mm3_per_mm=" << flow.mm3_per_mm() << " spacing=" << flow.spacing()
        << " density=" << density << " angle_rad=" << fill_angle << " z_ordinal=" << ordinal
        << " interface_pattern=" << int(object.config().support_interface_pattern.value)
        << " islands=" << task.area.size() << " outline_fallback=1 result=empty";
    return error(source, task.role, task.span.bottom_z, task.span.top_z,
        PlanErrorCode::MissingPath, "resolved support group produces no native paths after interface outline fallback", task.nozzle.filament_id);
}

// Contact identity is provenance, not a barrier between compatible pieces at
// the same physical layer. Exact scalar keys avoid non-transitive epsilon sorts.
auto support_path_group_key(const SupportTask &task)
{
    const bool transition = task.kind == SupportTaskKind::Transition;
    return std::make_tuple(task.nozzle.filament_id, task.nozzle.physical_nozzle_id,
        task.nozzle.diameter, task.nozzle.heights.minimum, task.nozzle.heights.maximum,
        task.base_filament_id, task.interface_filament_id, task.role,
        task.span.bottom_z, task.span.top_z, task.span.height, task.actual_height,
        task.cross_section, task.bed_contact, transition, transition && task.upper_transition);
}

ValidationResult normalize_support_z(const PrintObject &source,
    SupportMergePlan &plan, const std::function<void()> &cancel)
{
    // Contact and interface producers may compute the same physical endpoint
    // through different arithmetic. Sort exactly, then anchor each roundoff-only
    // cluster to its first value; never use an epsilon ordering for map keys or
    // chain nearby values into an ever-growing cluster. This is far below the
    // geometry coordinate grid and does not quantize intentional layer heights.
    std::vector<double> endpoints;
    endpoints.reserve(plan.tasks.size() * 2);
    for (const auto &task : plan.tasks) {
        check_cancel(cancel);
        if (auto issue = validate_support_height(source, task)) return issue;
        endpoints.push_back(task.span.bottom_z);
        endpoints.push_back(task.span.top_z);
    }
    std::sort(endpoints.begin(), endpoints.end());
    std::map<double, double> canonical_z;
    double anchor = endpoints.empty() ? 0. : endpoints.front();
    for (double z : endpoints) {
        const double roundoff = 8. * std::numeric_limits<double>::epsilon() * std::max(1., std::abs(anchor));
        if (z - anchor > roundoff) anchor = z;
        canonical_z.emplace(z, anchor);
    }
    size_t normalized_heights = 0, normalized_z_spans = 0;
    double maximum_z_adjustment = 0.;
    for (auto &task : plan.tasks) {
        check_cancel(cancel);
        const double low = canonical_z.at(task.span.bottom_z), high = canonical_z.at(task.span.top_z);
        if (task.span.bottom_z != low || task.span.top_z != high) ++normalized_z_spans;
        maximum_z_adjustment = std::max({maximum_z_adjustment, std::abs(task.span.bottom_z - low), std::abs(task.span.top_z - high)});
        const double height = high - low;
        if (task.span.height != height || task.actual_height != height) ++normalized_heights;
        task.span = {low, high, height};
        task.actual_height = height;
        // Keep actual span, bed-contact and cross-section checks after normalization.
        if (auto issue = validate_support_height(source, task)) return issue;
    }
    BOOST_LOG_TRIVIAL(debug) << "[K3 support z identity] object=" << source.id().id
        << " tasks=" << plan.tasks.size() << " normalized_z_spans=" << normalized_z_spans
        << " normalized_heights=" << normalized_heights << " maximum_z_adjustment_mm=" << maximum_z_adjustment;
    return std::nullopt;
}

// Synchronized, unmerged base and transition layers may share a model tool
// already depositing at this Z. Bind before grouping so native Flow and paths
// are built for that nozzle. Contacts and planned thicker bands keep their tools.
void bind_default_support_base(const PrintObject &source, const ModelWallPlan &model,
    SupportMergePlan &plan, const std::function<void()> &cancel)
{
    const auto &config = source.print()->config();
    if (source.config().support_filament.value != 0 || !config.enable_prime_tower.value || plan.tasks.empty()) return;
    const bool independent = config.independent_support_layer_height.value;
    const auto thin_bed = [](const SupportTask &task) {
        return task.bed_contact && task.actual_height < task.nozzle.heights.minimum - EPSILON;
    };
    if (independent && std::none_of(plan.tasks.begin(), plan.tasks.end(), thin_bed)) return;

    std::vector<std::map<unsigned, const NozzleAssignment *>> layer_nozzles(model.grid.print_z.size());
    visit_model_deposition(model, [&](const LayerBand &band, const NozzleAssignment &nozzle) {
        if (allows_default_support_base(source, nozzle.filament_id))
            layer_nozzles[band.top_layer].emplace(nozzle.filament_id, &nozzle);
    });

    for (SupportTask &task : plan.tasks) {
        check_cancel(cancel);
        if ((task.kind != SupportTaskKind::Base && task.kind != SupportTaskKind::Transition) ||
            task.role != RegionRole::SupportBase || task.cross_section != DepositionCrossSection::Ordinary ||
            task.sources.size() != 1)
            continue;
        // Even an independent base must be able to prime before a
        // material change. Prefer an already active legal bed tool at
        // exactly this Z. Keep explicit slots and contact roles intact.
        if (thin_bed(task)) {
            const NozzleAssignment *bed = nullptr;
            for (const SupportTask &other : plan.tasks) {
                const auto &nozzle = other.nozzle;
                if (!other.bed_contact || std::abs(other.span.top_z - task.span.top_z) > EPSILON ||
                    task.actual_height < nozzle.heights.minimum - EPSILON ||
                    task.actual_height > nozzle.heights.maximum + EPSILON ||
                    !allows_default_support_base(source, nozzle.filament_id)) continue;
                if (!bed || nozzle.diameter > bed->diameter + EPSILON) bed = &nozzle;
            }
            if (bed) {
                task.nozzle = *bed;
                task.base_filament_id = bed->filament_id;
                task.selection_reason += "; default base follows an active bed support tool";
                continue;
            }
        } else if (independent) continue;
        const auto &tops = model.grid.print_z;
        const auto top = std::lower_bound(tops.begin(), tops.end(), task.span.top_z - EPSILON);
        if (top == tops.end() || std::abs(*top - task.span.top_z) > EPSILON) continue;
        const size_t layer = size_t(top - tops.begin());
        if (std::abs(bottom(model.grid, layer) - task.span.bottom_z) > EPSILON) continue;

        const NozzleAssignment *selected = nullptr;
        for (const auto &[filament, nozzle] : layer_nozzles[layer]) {
            if (task.actual_height < nozzle->heights.minimum - EPSILON ||
                task.actual_height > nozzle->heights.maximum + EPSILON) continue;
            if (filament == task.nozzle.filament_id) {
                selected = nozzle;
                break;
            }
            // Prefer the larger eligible body nozzle. IDs iterate in slot order.
            if (!selected || nozzle->diameter > selected->diameter + EPSILON) selected = nozzle;
        }
        if (selected && selected->filament_id != task.nozzle.filament_id) {
            task.nozzle = *selected;
            task.base_filament_id = selected->filament_id;
            task.selection_reason += "; default base follows model extrusion at this Z";
        }
    }
}

ValidationResult generate_final_paths(SupportPlanningWorkspace &workspace, const PrintObject &source,
    const ModelWallPlan &model, SupportMergePlan &plan, const std::function<void()> &cancel, bool native_fallback = false)
{
    if (auto issue = normalize_support_z(source, plan, cancel)) return issue;
    bind_default_support_base(source, model, plan, cancel);
    std::stable_sort(plan.tasks.begin(), plan.tasks.end(), [](const auto &a, const auto &b) {
        if (a.span.top_z != b.span.top_z) return a.span.top_z < b.span.top_z;
        if (a.role != b.role) return a.role < b.role;
        return a.nozzle.filament_id < b.nozzle.filament_id;
    });
    std::vector<SupportTask> original = std::move(plan.tasks);
    plan.tasks.clear();
    using Key = decltype(support_path_group_key(SupportTask{}));
    std::map<Key, size_t> group_indices;
    std::vector<std::vector<const SupportTask *>> groups;
    for (const auto &task : original) {
        check_cancel(cancel);
        if (!std::isfinite(task.span.bottom_z) || !std::isfinite(task.span.top_z) ||
            !std::isfinite(task.span.height) || !std::isfinite(task.actual_height) ||
            !std::isfinite(task.nozzle.diameter) || !std::isfinite(task.nozzle.heights.minimum) ||
            !std::isfinite(task.nozzle.heights.maximum))
            return error(source, task.role, task.span.bottom_z, task.span.top_z, PlanErrorCode::InvalidHeight,
                "non-finite support group dimensions", task.nozzle.filament_id);
        if (task.cross_section == DepositionCrossSection::RoundBridge && task.kind != SupportTaskKind::BottomContact)
            return error(source, task.role, task.span.bottom_z, task.span.top_z, PlanErrorCode::InvalidHeight,
                "only a bottom contact can join a round support group", task.nozzle.filament_id);
        auto [it, inserted] = group_indices.emplace(support_path_group_key(task), groups.size());
        if (inserted) groups.emplace_back();
        groups[it->second].push_back(&task);
    }
    size_t ordinal = 0, native_empty_groups = 0;
    double last_z = -1.;
    for (const auto &members : groups) {
        check_cancel(cancel);
        const auto &first = *members.front();
        if (last_z < 0.) last_z = first.span.top_z;
        else if (first.span.top_z > last_z + EPSILON) { ++ordinal; last_z = first.span.top_z; }
        SupportTask task;
        task.id = plan.tasks.size() + 1; task.role = first.role; task.nozzle = first.nozzle;
        task.span = first.span; task.actual_height = first.actual_height; task.cross_section = first.cross_section;
        task.bed_contact = first.bed_contact; task.kind = first.kind; task.upper_transition = first.upper_transition;
        task.base_filament_id = first.base_filament_id; task.interface_filament_id = first.interface_filament_id;
        task.contact_layer = first.contact_layer; task.selection_reason = first.selection_reason;
        Polygons area;
        for (const auto *member : members) {
            add(area, to_polygons(member->area));
            add(task.overhang, member->overhang);
            task.sources.insert(task.sources.end(), member->sources.begin(), member->sources.end());
            if (member->contact_layer != task.contact_layer) task.contact_layer = invalid_index;
        }
        task.area = union_ex(area);
        task.overhang = intersection(union_(task.overhang), to_polygons(task.area));
        if (members.size() > 1) task.selection_reason += "; compatible final support regions merged before native paths";
        if (auto issue = generate_paths(workspace, source, task, ordinal, cancel, members)) {
            if (!native_fallback || issue->code != PlanErrorCode::MissingPath) return issue;
            // Native generation may legitimately yield no line for a complete
            // compatible group. Record that result; it is not an emitted task
            // or evidence that the model above has printable support.
            ++native_empty_groups;
            BOOST_LOG_TRIVIAL(warning) << "[K3 support native empty] object=" << source.id().id
                << " material=" << task.nozzle.filament_id + 1 << " kind=" << int(task.kind)
                << " bottom=" << task.span.bottom_z << " top=" << task.span.top_z
                << " actual_height=" << task.actual_height << " sources=" << task.sources.size()
                << " area_mm2=" << Slic3r::area(task.area) * SCALING_FACTOR * SCALING_FACTOR
                << " action=no_execution_task reason=native_generator_returned_empty";
            continue;
        }
        BOOST_LOG_TRIVIAL(debug) << "K3 support task=" << task.id << " material=" << task.nozzle.filament_id + 1
            << " bottom=" << task.span.bottom_z << " top=" << task.span.top_z << " height=" << task.actual_height
            << " role=" << int(task.role) << " sources=" << task.sources.size() << " reason=" << task.selection_reason;
        plan.tasks.emplace_back(std::move(task));
    }
    BOOST_LOG_TRIVIAL(warning) << "[K3 support path groups] object=" << source.id().id
        << " source_tasks=" << original.size() << " tasks=" << plan.tasks.size()
        << " native_empty_groups=" << native_empty_groups << " native_fallback=" << native_fallback
        << " support_z_levels=" << (plan.tasks.empty() ? 0 : ordinal + 1);
    return std::nullopt;
}

// Native support is the baseline. Geometric reconciliation and optional merges
// operate on occupied volumes; a model-grid projection is never a fallback layer.
void support_span(SupportTask &task, double low, double high)
{
    const bool reduced_round = task.cross_section == DepositionCrossSection::RoundBridge &&
        (low != task.span.bottom_z || high != task.span.top_z);
    task.span = {low, high, high - low};
    task.actual_height = task.span.height;
    task.bed_contact = low <= EPSILON;
    // Native overlap modulation also uses ordinary Flow for a reduced bead.
    if (reduced_round) task.cross_section = DepositionCrossSection::Ordinary;
}

void support_area(SupportTask &task, ExPolygons area)
{
    task.area = std::move(area);
    task.overhang = intersection(task.overhang, to_polygons(task.area));
}

int support_priority(const SupportTask &task)
{
    return task.kind == SupportTaskKind::TopContact || task.kind == SupportTaskKind::BottomContact ? 0 :
           task.kind == SupportTaskKind::Interface ? 1 : task.kind == SupportTaskKind::Transition ? 2 : 3;
}

void reconcile_native_support(SupportMergePlan &plan, const std::function<void()> &cancel)
{
    // Resolve duplicate occupancy without removing an entire column for a
    // partial Z intersection. The pieces below/above the intersection remain.
    // Lower print Zs are settled first, as in native overlap modulation.
    std::stable_sort(plan.tasks.begin(), plan.tasks.end(), [](const auto &a, const auto &b) {
        if (a.span.top_z != b.span.top_z) return a.span.top_z < b.span.top_z;
        if (support_priority(a) != support_priority(b)) return support_priority(a) < support_priority(b);
        if (a.nozzle.diameter != b.nozzle.diameter) return a.nozzle.diameter < b.nozzle.diameter;
        return a.nozzle.filament_id < b.nozzle.filament_id;
    });
    std::vector<SupportTask> input = std::move(plan.tasks);
    plan.tasks.clear();
    size_t intersections = 0, split_spans = 0;
    for (const auto &source : input) {
        check_cancel(cancel);
        std::vector<SupportTask> remaining{source};
        for (const auto &occupied : plan.tasks) {
            check_cancel(cancel);
            if (remaining.empty()) break;
            if (!overlaps(source.span.bottom_z, source.span.top_z, occupied.span.bottom_z, occupied.span.top_z))
                continue;
            std::vector<SupportTask> next;
            for (auto &piece : remaining) {
                if (!overlaps(piece.span.bottom_z, piece.span.top_z, occupied.span.bottom_z, occupied.span.top_z)) {
                    next.emplace_back(std::move(piece)); continue;
                }
                // Native rows often just touch. Use the final overlap predicate
                // before cutting: re-clipping a shared edge can damage a remote hole.
                const ExPolygons inside = support_overlap(piece.area, occupied.area);
                if (inside.empty()) { next.emplace_back(std::move(piece)); continue; }
                ++intersections;
                auto outside = piece;
                support_area(outside, support_clipping_islands(diff(piece.area, occupied.area)));
                if (!outside.area.empty()) next.emplace_back(std::move(outside));
                const double low = piece.span.bottom_z, high = piece.span.top_z;
                if (occupied.span.bottom_z > low + EPSILON) {
                    auto lower = piece;
                    support_span(lower, low, occupied.span.bottom_z);
                    support_area(lower, inside);
                    lower.selection_reason += "; native occupied-volume lower remainder";
                    if (!lower.area.empty()) { next.emplace_back(std::move(lower)); ++split_spans; }
                }
                if (occupied.span.top_z < high - EPSILON) {
                    support_span(piece, occupied.span.top_z, high);
                    support_area(piece, inside);
                    piece.selection_reason += "; native occupied-volume upper remainder";
                    if (!piece.area.empty()) { next.emplace_back(std::move(piece)); ++split_spans; }
                }
            }
            remaining = std::move(next);
        }
        for (auto &piece : remaining) plan.tasks.emplace_back(std::move(piece));
    }
    BOOST_LOG_TRIVIAL(warning) << "[K3 support native occupancy] object=" << plan.object_id
        << " native_rows=" << input.size() << " settled_rows=" << plan.tasks.size()
        << " intersections=" << intersections << " split_spans=" << split_spans;
}

// Exact predicates for closed support regions. Promote before subtracting so
// that coordinate differences and products remain exact across the XY range.
int support_edge_side(const Line &edge, const Point &p)
{
    using Integer = boost::multiprecision::int128_t;
    const int64_t dx = int64_t(edge.b.x()) - edge.a.x();
    const int64_t dy = int64_t(edge.b.y()) - edge.a.y();
    const Integer side = Integer(dx) * (int64_t(p.y()) - edge.a.y()) -
                         Integer(dy) * (int64_t(p.x()) - edge.a.x());
    return side.sign();
}

bool support_edges_contact(const Line &a, const Line &b)
{
    for (int axis = 0; axis < 2; ++axis)
        if (std::max(a.a(axis), a.b(axis)) < std::min(b.a(axis), b.b(axis)) ||
            std::max(b.a(axis), b.b(axis)) < std::min(a.a(axis), a.b(axis)))
            return false;
    return support_edge_side(a, b.a) * support_edge_side(a, b.b) <= 0 &&
           support_edge_side(b, a.a) * support_edge_side(b, a.b) <= 0;
}

// Called only for disjoint boundaries. A ray crosses the outer ring and
// all hole rings, so its parity identifies the filled material.
bool inside_support_boundary(const Lines &edges, const Point &p)
{
    bool inside = false;
    for (const Line &edge : edges) {
        if ((edge.a.y() > p.y()) == (edge.b.y() > p.y()))
            continue;
        if ((support_edge_side(edge, p) > 0) == (edge.b.y() > edge.a.y()))
            inside = !inside;
    }
    return inside;
}

bool support_areas_contact(const ExPolygon &a, const ExPolygon &b)
{
    if (a.empty() || b.empty() || !get_extents(a).overlap(get_extents(b)))
        return false;
    const Lines a_edges = a.lines(), b_edges = b.lines();
    for (const Line &a_edge : a_edges)
        for (const Line &b_edge : b_edges)
            if (support_edges_contact(a_edge, b_edge))
                return true;
    return inside_support_boundary(a_edges, b.contour.first_point()) ||
           inside_support_boundary(b_edges, a.contour.first_point());
}

// A rounded union may close a large hole and touch a real support task
// at one edge. Only positive area in an original task is evidence of
// missing or extra support. Never judge the hole by its apparent size.
size_t count_sourced_support_islands(const Polygons &difference, const std::vector<SupportTask> &tasks,
    const std::set<size_t> &active, const std::function<void()> &cancel)
{
    const ExPolygons islands = support_clipping_islands(difference);
    return std::count_if(islands.begin(), islands.end(), [&](const ExPolygon &island) {
        for (size_t i : active) {
            check_cancel(cancel);
            for (const ExPolygon &area : tasks[i].area)
                if (support_areas_contact(island, area) &&
                    ModelPlanning::fill_domains_share_interior({island}, {area}))
                    return true;
        }
        return false;
    });
}

// A folded clipping fragment can leave a tiny gap along a retained edge.
// Bound every gap by its entire box, even if opposite windings cancel out.
bool negligible_support_seam(const Polygons &missing, const ExPolygons &retained,
    const std::vector<SupportTask> &native, const std::set<size_t> &active,
    const std::function<void()> &cancel)
{
    if (retained.empty()) return false;
    double used = 0.;
    for (const ExPolygon &gap : support_clipping_islands(missing)) {
        check_cancel(cancel);
        double diameter = std::numeric_limits<double>::infinity();
        for (size_t i : active) {
            check_cancel(cancel);
            const SupportTask &task = native[i];
            for (const ExPolygon &original : task.area) {
                if (!support_areas_contact(gap, original)) continue;
                if (task.role != RegionRole::SupportBase || !(task.nozzle.diameter > 0.)) return false;
                // A detached post must survive even if it fits the area budget.
                if (std::none_of(retained.begin(), retained.end(),
                        [&](const ExPolygon &part) { return support_areas_contact(original, part); }))
                    return false;
                diameter = std::min(diameter, double(task.nozzle.diameter));
            }
        }
        if (!std::isfinite(diameter)) continue; // Unsourced integer union artifact.
        const double width = diameter / SCALING_FACTOR;
        const double bound = get_extents(gap).size().cast<double>().squaredNorm();
        if (!(bound > 0.) || !gap.is_valid()) return false;
        used += bound / ModelPlanning::sub_bead_area_budget(width);
        if (!(used <= 1.)) return false;
        // Probe only. Never expand the geometry sent to the path generator.
        const auto envelope = offset_ex(retained, float(0.01 * width), jtRound, 0.25);
        if (envelope.empty() || !diff_ex(ExPolygons{gap}, envelope).empty()) return false;
    }
    return used > 0.;
}
} // namespace

// Compare the union on each real support endpoint interval, not on model cells.
// This also detects an accidentally deleted remainder or an invented support
// column, while allowing one material to borrow base volume for an interface.
ValidationResult validate_support_coverage(const PrintObject &source,
    const std::vector<SupportTask> &native, const std::vector<SupportTask> &final,
    const std::function<void()> &cancel)
{
    struct Change { size_t index; bool enter; bool is_final; };
    std::map<double, std::vector<Change>> events;
    for (bool is_final : {false, true}) {
        const auto &tasks = is_final ? final : native;
        for (size_t i = 0; i < tasks.size(); ++i) {
            events[tasks[i].span.bottom_z].push_back({i, true, is_final});
            events[tasks[i].span.top_z].push_back({i, false, is_final});
        }
    }
    std::set<size_t> active_native, active_final;
    for (auto it = events.begin(); it != events.end(); ++it) {
        check_cancel(cancel);
        for (const auto &change : it->second) {
            auto &active = change.is_final ? active_final : active_native;
            if (change.enter) active.insert(change.index); else active.erase(change.index);
        }
        auto next = std::next(it);
        if (next == events.end() || next->first <= it->first + EPSILON) continue;
        // Offset contours and holes by their nesting, not by the winding of
        // a flat union. Rounded intersections can reverse individual rings.
        ExPolygons expected, actual;
        for (size_t i : active_native) append(expected, native[i].area);
        for (size_t i : active_final) append(actual, final[i].area);
        expected = union_ex(expected);
        actual = union_ex(actual);
        // The existing integer clipping tolerance is geometric, not a nozzle-
        // dependent area threshold. Do not suppress a printable narrow island.
        const Polygons gaps = diff(expected, offset(actual, float(support_clip_tolerance)));
        const size_t missing = count_sourced_support_islands(gaps, native, active_native, cancel);
        const size_t extra = count_sourced_support_islands(
            diff(actual, offset(expected, float(support_clip_tolerance))), final, active_final, cancel);
        if (missing && !extra && negligible_support_seam(gaps, actual, native, active_native, cancel)) {
            BOOST_LOG_TRIVIAL(info) << "[K3 support seam] bottom=" << it->first << " top=" << next->first << " islands=" << missing;
            continue;
        }
        if (missing || extra) {
            BOOST_LOG_TRIVIAL(error) << "[K3 support coverage] object=" << source.id().id
                << " bottom=" << it->first << " top=" << next->first
                << " missing_islands=" << missing << " extra_islands=" << extra;
            return error(source, RegionRole::SupportBase, it->first, next->first, PlanErrorCode::ObjectGeometryConflict,
                "final support occupancy differs from the complete native support geometry");
        }
    }
    return std::nullopt;
}

namespace {
bool merge_compatible(const SupportTask &owner, const SupportTask &part, bool dense)
{
    if (part.cross_section != DepositionCrossSection::Ordinary ||
        part.base_filament_id != owner.base_filament_id || part.interface_filament_id != owner.interface_filament_id)
        return false;
    if (!dense) return part.kind == SupportTaskKind::Base && part.role == owner.role &&
        part.nozzle.filament_id == owner.nozzle.filament_id;
    // A contact may borrow ordinary base underneath, but cannot consume another
    // contact face, a transition or an interface belonging to another material.
    return part.kind == SupportTaskKind::Base ||
        (part.kind == SupportTaskKind::Interface && part.role == owner.role &&
         part.nozzle.filament_id == owner.nozzle.filament_id);
}

// Match the model's bottom-anchored nozzle ladder. A support-only Z which
// does not close a fixed band remains native rather than inventing a new phase.
std::map<unsigned, std::vector<LayerBand>> support_fixed_bands(const PrintObject &source,
    const ModelWallPlan &model, const SupportMergePlan &plan, const std::function<void()> &cancel)
{
    std::map<unsigned, std::vector<LayerBand>> result;
    const double regular_height = source.slicing_parameters().layer_height;
    for (const auto &task : plan.tasks) {
        check_cancel(cancel);
        auto [it, inserted] = result.emplace(task.nozzle.filament_id, std::vector<LayerBand>{});
        if (!inserted) continue;
        LayerBandRequest request;
        request.nozzle = task.nozzle;
        request.top_layer = model.grid.print_z.size() - 1;
        request.preferred_layer_count = std::max(size_t(1),
            size_t(nozzle_layer_band_size(source.print()->config(), task.nozzle.diameter, regular_height)));
        request.bed_contact = model.grid.bottom_z <= EPSILON;
        auto bands = plan_layer_bands(model.grid, request, cancel);
        if (auto *value = std::get_if<LayerBandPlan>(&bands)) it->second = std::move(value->bands);
        else BOOST_LOG_TRIVIAL(warning) << "[K3 support merge ladder] object=" << source.id().id
            << " material=" << task.nozzle.filament_id + 1
            << " action=retain_native reason=" << std::get<PlanError>(bands).message;
    }
    return result;
}

void merge_native_support(const PrintObject &source, const ModelWallPlan &model,
    SupportMergePlan &plan, const std::function<void()> &cancel)
{
    size_t merged_count = 0, attempted_count = 0;
    const auto fixed_bands = support_fixed_bands(source, model, plan, cancel);
    // Dense regions first. A base merge then sees the final interface columns as
    // occupied volumes and retains their native backing layers automatically.
    for (bool dense : {true, false}) {
        const size_t original_count = plan.tasks.size();
        std::vector<size_t> order(original_count);
        std::iota(order.begin(), order.end(), size_t(0));
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return plan.tasks[a].span.top_z > plan.tasks[b].span.top_z;
        });
        for (size_t index : order) {
            check_cancel(cancel);
            const SupportTask owner = plan.tasks[index];
            const bool dense_owner = owner.role == RegionRole::SupportInterface &&
                (owner.kind == SupportTaskKind::TopContact || owner.kind == SupportTaskKind::Interface);
            if (owner.area.empty() || owner.cross_section != DepositionCrossSection::Ordinary ||
                (dense ? !dense_owner : owner.kind != SupportTaskKind::Base)) continue;
            const auto &window = owner.nozzle.heights;
            if (owner.actual_height >= window.maximum - EPSILON ||
                (dense && owner.actual_height >= window.minimum - EPSILON)) continue;
            ++attempted_count;
            std::vector<double> bottoms;
            const auto found = fixed_bands.find(owner.nozzle.filament_id);
            if (found == fixed_bands.end()) continue; // An unscheduled support tool retains its native spans.
            for (const auto &band : found->second) {
                if (std::abs(band.span.top_z - owner.span.top_z) <= EPSILON &&
                    band.span.bottom_z < owner.span.bottom_z - EPSILON &&
                    band.span.height >= window.minimum - EPSILON && band.span.height <= window.maximum + EPSILON)
                    bottoms.push_back(band.span.bottom_z);
            }
            for (double low : bottoms) {
                check_cancel(cancel);
                const double high = owner.span.top_z;
                std::vector<size_t> eligible;
                std::vector<double> levels{low, high};
                Polygons area = to_polygons(owner.area), blocked;
                for (size_t i = 0; i < plan.tasks.size(); ++i) {
                    const auto &part = plan.tasks[i];
                    if (part.area.empty() || !overlaps(low, high, part.span.bottom_z, part.span.top_z)) continue;
                    const bool contained = part.span.bottom_z >= low && part.span.top_z <= high;
                    if (contained && (i == index || merge_compatible(owner, part, dense))) {
                        eligible.push_back(i);
                        levels.push_back(part.span.bottom_z); levels.push_back(part.span.top_z);
                    } else add(blocked, to_polygons(part.area));
                }
                // Never partly consume a source span: incompatible or partly
                // intersected native columns remain at their original thickness.
                if (!blocked.empty())
                    area = support_clipping_rings(diff(area, union_(blocked)));
                std::sort(levels.begin(), levels.end());
                levels.erase(std::unique(levels.begin(), levels.end()), levels.end());
                for (size_t j = 1; j < levels.size() && !area.empty(); ++j) {
                    if (levels[j] <= levels[j - 1] + EPSILON) continue;
                    Polygons covered;
                    for (size_t i : eligible) {
                        const auto &part = plan.tasks[i];
                        if (part.span.bottom_z <= levels[j - 1] && part.span.top_z >= levels[j])
                            add(covered, to_polygons(part.area));
                    }
                    area = support_clipping_rings(intersection(area, union_(covered)));
                }
                if (area.empty()) continue;
                SupportTask merged = owner;
                support_span(merged, low, high);
                support_area(merged, support_clipping_islands(clipped_area(source, model, area, low, high)));
                if (merged.area.empty()) continue;
                merged.sources.clear();
                merged.selection_reason += "; optional native-volume merge within nozzle window";
                for (size_t i : eligible) {
                    auto &part = plan.tasks[i];
                    if (support_overlap(part.area, merged.area).empty()) continue;
                    merged.sources.insert(merged.sources.end(), part.sources.begin(), part.sources.end());
                    support_area(part, support_clipping_islands(diff(part.area, merged.area)));
                }
                plan.tasks.emplace_back(std::move(merged));
                ++merged_count;
                break;
            }
        }
    }
    plan.tasks.erase(std::remove_if(plan.tasks.begin(), plan.tasks.end(), [](const auto &t) { return t.area.empty(); }), plan.tasks.end());
    size_t thin = 0, thick = 0, transitions = 0;
    for (const auto &task : plan.tasks) {
        if (task.actual_height < task.nozzle.heights.minimum - EPSILON) {
            ++thin;
            if (thin <= 12)
                BOOST_LOG_TRIVIAL(warning) << "[K3 support native retained] object=" << source.id().id
                    << " kind=" << int(task.kind) << " material=" << task.nozzle.filament_id + 1
                    << " physical_nozzle=" << task.nozzle.physical_nozzle_id << " diameter=" << task.nozzle.diameter
                    << " bottom=" << task.span.bottom_z << " top=" << task.span.top_z
                    << " actual_height=" << task.actual_height << " merge_minimum=" << task.nozzle.heights.minimum
                    << " reason=retain_native_span";
        }
        if (task.actual_height > task.nozzle.heights.maximum + EPSILON) ++thick;
        if (task.kind == SupportTaskKind::Transition) ++transitions;
    }
    BOOST_LOG_TRIVIAL(warning) << "[K3 support merge] object=" << source.id().id
        << " attempted=" << attempted_count << " merged=" << merged_count << " retained_thin=" << thin
        << " retained_above_window=" << thick << " transition_tasks=" << transitions << " final_rows=" << plan.tasks.size();
}

// Ordinary supports are generated per object. Reserve previous supports
// and neighboring models before settling a new object's native demand.
// Use actual support endpoints: two independent spans in a single model
// layer need not overlap in Z.
void clip_placed_support(const PrintObject &source, const ModelPlanning::PlacedModelSlices &placed,
                         SupportMergePlan &plan, const std::function<void()> &cancel)
{
    if (plan.tasks.empty() || (source.print()->objects().size() == 1 && source.instances().size() == 1)) return;
    LayerGrid grid;
    BoundingBox bounds;
    double clearance = 0.;
    for (const SupportTask &task : plan.tasks) {
        check_cancel(cancel);
        bounds.merge(get_extents(task.area));
        clearance = std::max(clearance, double(task.nozzle.diameter));
        if (task.span.bottom_z > EPSILON) grid.print_z.push_back(task.span.bottom_z);
        grid.print_z.push_back(task.span.top_z);
    }
    auto &tops = grid.print_z;
    std::sort(tops.begin(), tops.end());
    tops.erase(std::unique(tops.begin(), tops.end()), tops.end());
    bounds.offset(scale_(clearance));
    const auto nearby = placed.neighbors(source, grid, cancel, &bounds);
    if (nearby.empty()) return;

    size_t clipped = 0;
    for (SupportTask &task : plan.tasks) {
        check_cancel(cancel);
        // The native outline and its end caps may extend past the nominal
        // mask. Reserve one nozzle width, then check emitted paths as usual.
        const auto margin = scale_(task.nozzle.diameter);
        const BoundingBox box = get_extents(task.area).inflated(margin);
        const size_t first = std::upper_bound(tops.begin(), tops.end(), task.span.bottom_z + EPSILON) - tops.begin();
        ExPolygons blocked;
        for (size_t i = first; i < nearby.size() && bottom(grid, i) < task.span.top_z - EPSILON; ++i)
            for (const ExPolygon &part : nearby[i])
                if (box.overlap(get_extents(part))) blocked.push_back(part);
        if (blocked.empty()) continue;
        const auto limit = offset_ex(union_ex(blocked), margin);
        if (support_overlap(task.area, limit).empty()) continue;
        support_area(task, support_clipping_islands(diff(task.area, limit)));
        ++clipped;
    }
    if (clipped) {
        plan.tasks.erase(std::remove_if(plan.tasks.begin(), plan.tasks.end(),
            [](const SupportTask &task) { return task.area.empty(); }), plan.tasks.end());
        BOOST_LOG_TRIVIAL(info) << "[K3 placed support] object=" << source.id().id << " clipped=" << clipped;
    }
}

ValidationResult finalize_native_support_plan(SupportPlanningWorkspace &workspace, const PrintObject &source,
    const ModelWallPlan &model, SupportMergePlan &plan, const std::function<void()> &cancel,
    const ModelPlanning::PlacedModelSlices *placed)
{
    const auto started = std::chrono::steady_clock::now();
    auto stage = [&](const char *name) {
        BOOST_LOG_TRIVIAL(warning) << "[K3 support planning stage] object=" << source.id().id
            << " stage=" << name << " rows=" << plan.tasks.size() << " elapsed_ms="
            << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    };
    if (auto issue = normalize_support_z(source, plan, cancel)) return issue;
    if (placed) clip_placed_support(source, *placed, plan, cancel);
    const auto native = plan.tasks;
    stage("native_occupancy");
    reconcile_native_support(plan, cancel);
    if (auto issue = validate_support_coverage(source, native, plan.tasks, cancel)) return issue;
    const auto settled_native = plan.tasks;
    stage("optional_merge");
    merge_native_support(source, model, plan, cancel);
    ValidationResult candidate_issue = validate_support_coverage(source, native, plan.tasks, cancel);
    if (!candidate_issue) {
        for (size_t i = 0; i < plan.tasks.size(); ++i) plan.tasks[i].id = i + 1;
        stage("merged_paths");
        candidate_issue = generate_final_paths(workspace, source, model, plan, cancel);
        // Grouping can expose overlap even when the total coverage is unchanged.
        // Validate the candidate before committing to the optional merge.
        if (!candidate_issue) candidate_issue = validate_support_merge_plan(source, model, plan, cancel);
        if (!candidate_issue) { stage("done"); return std::nullopt; }
        if (candidate_issue->code != PlanErrorCode::MissingPath &&
            candidate_issue->code != PlanErrorCode::ObjectGeometryConflict) return candidate_issue;
    }
    // A merge is accepted only when its complete result, including all native
    // remainders, generates paths. Roll back the entire optional stage once;
    // do not enter another geometric retry loop or manufacture thinner cells.
    BOOST_LOG_TRIVIAL(warning) << "[K3 support merge rollback] object=" << source.id().id
        << " reason=" << candidate_issue->message << " restored_rows=" << settled_native.size();
    plan.tasks = settled_native;
    for (size_t i = 0; i < plan.tasks.size(); ++i) plan.tasks[i].id = i + 1;
    stage("native_fallback_paths");
    auto native_issue = generate_final_paths(workspace, source, model, plan, cancel, true);
    if (!native_issue) native_issue = validate_support_merge_plan(source, model, plan, cancel);
    stage(native_issue ? "failed" : "done");
    return native_issue;
}

// Keep native loops and multipaths intact, including their direction/no_sort
// semantics. Only nested collections may mix support roles or bead heights.
using TreePathKey = std::pair<ExtrusionRole, double>;
std::optional<TreePathKey> tree_atomic_key(const ExtrusionEntity &entity)
{
    std::optional<TreePathKey> result;
    const auto accept = [&](const ExtrusionPath &path) {
        const auto role = path.role();
        if ((role != erSupportMaterial && role != erSupportMaterialInterface && role != erSupportTransition) ||
            !std::isfinite(path.height) || path.height <= EPSILON) return false;
        const TreePathKey key {role, double(path.height)};
        if (result && *result != key) return false;
        result = key;
        return true;
    };
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        if (!accept(*path)) return std::nullopt;
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const auto &path : loop->paths) if (!accept(path)) return std::nullopt;
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const auto &path : multi->paths) if (!accept(path)) return std::nullopt;
    }
    return result;
}

bool collect_tree_path_keys(const ExtrusionEntity &entity, std::set<TreePathKey> &keys)
{
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity))
        return std::all_of(collection->entities.begin(), collection->entities.end(), [&](const auto *child) {
            return child && collect_tree_path_keys(*child, keys);
        });
    if (auto key = tree_atomic_key(entity)) { keys.insert(*key); return true; }
    return false;
}

void append_tree_group(const ExtrusionEntity &entity, const TreePathKey &key, ExtrusionEntityCollection &out)
{
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        ExtrusionEntityCollection selected;
        selected.no_sort = collection->no_sort;
        if (!collection->can_reverse()) selected.set_reverse();
        for (const auto *child : collection->entities)
            if (child) append_tree_group(*child, key, selected);
        if (!selected.empty()) out.append(std::move(selected));
    } else if (auto actual = tree_atomic_key(entity); actual && *actual == key)
        out.append(entity);
}

SupportMergePlanningResult build_native_tree_support(const PrintObject &source,
    const ModelWallPlan &model, const std::function<void()> &cancel,
    const ModelPlanning::PlacedModelSlices *placed)
{
    SupportMergePlan plan;
    plan.stamp = model.stamp; plan.object_id = source.id().id; plan.native_tree_paths = true;
    const double low = model.grid.bottom_z, high = model.grid.print_z.back();
    const auto bases = support_nozzles(source, model, RegionRole::SupportBase);
    if (bases.empty())
        return error(source, RegionRole::SupportBase, low, high, PlanErrorCode::InvalidMapping,
            "no legal material for the native tree; check explicit slots and material-use restrictions");
    const bool interfaces_enabled = source.config().support_interface_top_layers.value != 0;
    const auto interfaces = interfaces_enabled ?
        support_nozzles(source, model, RegionRole::SupportInterface) : bases;
    if (interfaces.empty())
        return error(source, RegionRole::SupportInterface, low, high, PlanErrorCode::InvalidMapping,
            "no legal interface material for the native tree; check explicit slots");
    // The native tree uses the object's fine grid at the bed. Keep the usual
    // material preference among nozzles that can actually deposit that layer.
    // Keep an explicit slot even when the fine grid is thinner than its
    // preferred minimum. The tree can fold its bed footprint before extrusion.
    const ZSpan first_layer{low, model.grid.print_z.front(), model.grid.print_z.front() - low};
    const auto bed_nozzle = [&](const std::vector<NozzleAssignment> &options) -> const NozzleAssignment & {
        const auto found = std::find_if(options.begin(), options.end(), [&](const NozzleAssignment &nozzle) {
            return !validate_height_policy(first_layer, nozzle, ModelHeightPolicy::Normal, std::nullopt);
        });
        if (found != options.end()) return *found;
        const auto thin = std::find_if(options.begin(), options.end(), [&](const NozzleAssignment &nozzle) {
            return first_layer.height <= nozzle.heights.maximum + EPSILON;
        });
        return thin == options.end() ? options.front() : *thin;
    };
    const NozzleAssignment &base = bed_nozzle(bases);
    const NozzleAssignment &interface = interfaces_enabled ? bed_nozzle(interfaces) : base;
    // Resolve against the live object before entering the detached layer workspace.
    const SupportMaterialStyle style = SupportParameters::resolve_style(source);
    SupportPlanningWorkspace workspace(source, model);
    workspace.set_tree_style(style);
    workspace.set_materials(base.filament_id, interface.filament_id);
    TreeSupport tree(*workspace.object, workspace.object->slicing_parameters(), true);
    if (placed) {
        const BoundingBox bounds = tree.obstacle_bounds();
        tree.add_placed_obstacles(placed->neighbors(source, model.grid, cancel, &bounds), cancel);
    }
    const bool adaptive_base = source.config().tree_support_adaptive_layer_height.value;
    if (adaptive_base)
        tree.set_branch_layer_height_range(base.heights.minimum, base.heights.maximum);
    tree.throw_on_cancel = cancel;
    BOOST_LOG_TRIVIAL(warning) << "[K3 tree support] object=" << source.id().id
        << " stage=native_geometry state=begin base_material=" << base.filament_id + 1
        << " base_nozzle=" << base.physical_nozzle_id << " base_diameter=" << base.diameter
        << " interface_material=" << interface.filament_id + 1
        << " interface_nozzle=" << interface.physical_nozzle_id << " interface_diameter=" << interface.diameter
        << " style=" << int(style)
        << " adaptive_base=" << adaptive_base << " base_min_height=" << base.heights.minimum
        << " base_max_height=" << base.heights.maximum << " selection=resolved_object_material_pair";
    tree.generate();
    check_cancel(cancel);

    size_t thin = 0, above_window = 0, removed_empty_loops = 0, base_tasks = 0, interface_tasks = 0, transition_tasks = 0;
    size_t native_roofs = 0, native_floors = 0, folded_base_tasks = 0;
    const auto &path_config = source.print()->default_region_config();
    for (const SupportLayer *layer : workspace.object->support_layers()) {
        check_cancel(cancel);
        if (!layer || layer->support_fills.empty()) continue;
        native_roofs += layer->tree_roof_area_count(); native_floors += layer->tree_floor_area_count();
        std::set<TreePathKey> keys;
        if (!collect_tree_path_keys(layer->support_fills, keys))
            return error(source, RegionRole::SupportBase, layer->print_z - layer->height, layer->print_z,
                PlanErrorCode::UnsupportedMode, "native tree produced an invalid role/height or mixed continuous extrusion");
        for (const auto &key : keys) {
            const ExtrusionRole role = key.first;
            SupportTask task;
            task.id = plan.tasks.size() + 1;
            task.role = role == erSupportMaterialInterface ? RegionRole::SupportInterface : RegionRole::SupportBase;
            task.kind = role == erSupportMaterialInterface ? SupportTaskKind::Interface :
                        role == erSupportTransition ? SupportTaskKind::Transition : SupportTaskKind::Base;
            task.nozzle = task.role == RegionRole::SupportInterface ? interface : base;
            // Actual path thickness is authoritative, including a native thin
            // contact or a first-layer Flow differing from the storage layer.
            task.actual_height = key.second;
            task.span = {layer->print_z - task.actual_height, layer->print_z, task.actual_height};
            // A folded base reaches the bed even when the storage layer does not.
            // Normalize only an exact float Flow match to the double top Z.
            if (std::abs(task.span.bottom_z) <= EPSILON && task.actual_height == double(float(layer->print_z)))
                task.span = {0., layer->print_z, layer->print_z};
            task.bed_contact = task.span.bottom_z <= EPSILON;
            task.base_filament_id = base.filament_id;
            task.interface_filament_id = interface.filament_id;
            const bool folded_base = task.actual_height > layer->height + EPSILON && !task.bed_contact;
            if (folded_base && (!adaptive_base || role != erSupportMaterial ||
                task.actual_height < base.heights.minimum - EPSILON || task.actual_height > base.heights.maximum + EPSILON))
                return error(source, task.role, task.span.bottom_z, task.span.top_z, PlanErrorCode::InvalidHeight,
                    "tree branch span differs from its allowed base nozzle window or role", task.nozzle.filament_id);
            task.selection_reason = folded_base ? "tree base folded along its native branch" :
                "native tree regenerated with resolved object materials; actual native span and Flow retained";
            append_tree_group(layer->support_fills, key, task.paths);
            if (task.paths.empty()) continue;
            const size_t omitted = remove_native_empty_loops(task.paths, path_config,
                task.nozzle.diameter, task.bed_contact, cancel);
            removed_empty_loops += omitted;
            if (task.paths.empty()) continue;
            // Tree contours can be hollow; repairs and the built-in bed expansion
            // can extend beyond an AreaGroup. Derive the exported view from the
            // final paths rather than clipping them back to nominal branch circles.
            task.area = union_ex(task.paths.polygons_covered_by_spacing());
            task.sources.push_back({task.id, task.kind, invalid_index});
            if (role == erSupportMaterialInterface && layer->tree_floor_area_count() != 0)
                task.sources.push_back({task.id, SupportTaskKind::BottomContact, invalid_index});
            if (task.actual_height < task.nozzle.heights.minimum - EPSILON) ++thin;
            if (task.actual_height > task.nozzle.heights.maximum + EPSILON) ++above_window;
            if (task.kind == SupportTaskKind::Transition) ++transition_tasks;
            else if (task.role == RegionRole::SupportInterface) ++interface_tasks;
            else ++base_tasks;
            if (folded_base) ++folded_base_tasks;
            plan.tasks.push_back(std::move(task));
        }
    }
    BOOST_LOG_TRIVIAL(warning) << "[K3 tree support] object=" << source.id().id
        << " stage=native_paths state=done native_layers=" << workspace.object->support_layer_count()
        << " tasks=" << plan.tasks.size() << " base=" << base_tasks << " interface=" << interface_tasks
        << " transition=" << transition_tasks << " native_roof_areas=" << native_roofs << " native_floor_areas=" << native_floors
        << " retained_thin=" << thin << " retained_above_window=" << above_window
        << " removed_native_empty_loops=" << removed_empty_loops << " folded_base_tasks=" << folded_base_tasks;
    if (auto issue = validate_support_merge_plan(source, model, plan, cancel)) return *issue;
    return plan;
}
} // namespace

double limit_thin_support_speed(double speed, double role_speed, double height, double diameter)
{
    if (diameter <= EPSILON || height >= multi_nozzle_min_layer_height(diameter, 0.) - EPSILON)
        return speed;
    // Automatic role speed (zero) has already been resolved by the exporter.
    const double reference = role_speed > 0. ? role_speed : speed;
    return std::min(speed, std::max(10., reference * height / (0.5 * diameter)));
}

bool supports_tree_merge_plan(const PrintObject &object)
{
    return is_tree(object.config().support_type.value) && SupportParameters::resolve_style(object) != smsTreeOrganic;
}

bool uses_support_merge_plan(const PrintObject &object)
{
    const Print &print = *object.print();
    // This is a lifecycle/ownership gate, also called while Print::apply still
    // has old slicing state. Preserve authored defaults for every tree here;
    // effective-style capability is checked after the final model was sliced.
    return print.uses_multi_diameter_execution() && object.has_support() &&
        !object.has_raft() && !object.belt();
}

SupportMergePlanningResult build_support_merge_plan(const PrintObject &source,
    const ModelWallPlan &model, const std::function<void()> &cancel,
    const ModelPlanning::PlacedModelSlices *placed)
{
    SupportMergePlan plan; plan.stamp = model.stamp; plan.object_id = source.id().id;
    if (!source.has_support()) return plan;
    if (!uses_support_merge_plan(source) || support_interface_ironing_enabled(source.config()) ||
        (is_tree(source.config().support_type.value) && !supports_tree_merge_plan(source)))
        return error(source, RegionRole::SupportBase, 0., 0., PlanErrorCode::UnsupportedMode,
            "the controlled support planner excludes Organic (including effective Default), raft, belt and support ironing");
    if (auto issue = validate_model_wall_plan_source(source, model)) return *issue;
    if (model.grid.print_z.empty()) return plan;
    if (auto issue = ModelPlanning::validate_settled_model_geometry(model)) return *issue;
    check_cancel(cancel);
    if (is_tree(source.config().support_type.value)) return build_native_tree_support(source, model, cancel, placed);

    // One native projection owns contacts, their backing and the gaps around
    // the model. Per-layer material selection and optional merging operate on
    // this partition; neither can create a competing copy of a support column.
    const auto bases = support_nozzles(source, model, RegionRole::SupportBase);
    if (bases.empty())
        return error(source, RegionRole::SupportBase, model.grid.bottom_z, model.grid.print_z.back(),
            PlanErrorCode::InvalidMapping, "no legal support body material; check explicit slots and material-use restrictions");
    const bool top_interfaces = source.config().support_interface_top_layers.value != 0;
    const bool bottom_interfaces = top_interfaces && source.config().support_interface_bottom_layers.value != 0;
    const auto interfaces = top_interfaces ? support_nozzles(source, model, RegionRole::SupportInterface) : bases;
    if (interfaces.empty())
        return error(source, RegionRole::SupportInterface, model.grid.bottom_z, model.grid.print_z.back(),
            PlanErrorCode::InvalidMapping, "no legal support interface material; check explicit slots");
    // Keep authored tools. Defaults use the coarsest body and finest interface
    // of this object. After merging, a thin body may use an active model tool
    // at that height; contacts keep the Flow that determined their clearance.
    const NozzleAssignment &base = bases.front();
    const NozzleAssignment &interface = top_interfaces ? interfaces.front() : base;
    SupportPlanningWorkspace workspace(source, model);
    workspace.set_materials(base.filament_id, interface.filament_id);
    PrintObjectSupportMaterial native(workspace.object.get(), workspace.object->slicing_parameters());
    size_t contacts_kept = 0, removed_precision_islands = 0;
    std::array<size_t, 5> source_counts{};
    native.generate(*workspace.object, [&](SupportGeneratorLayersPtr &contacts) {
        contacts.erase(std::remove_if(contacts.begin(), contacts.end(), [&](auto *contact) {
            check_cancel(cancel);
            actual_top_contact(source, model, *workspace.object, *contact);
            return contact->print_z <= EPSILON || contact_footprint(*contact).empty();
        }), contacts.end());
        std::stable_sort(contacts.begin(), contacts.end(), [](const auto *a, const auto *b) {
            return a->print_z < b->print_z;
        });
        contacts_kept = contacts.size();
    }, [&](const auto &lower, const auto &top, const auto &body, const auto &dense, const auto &transition) {
        std::set<const SupportGeneratorLayer *> retained;
        auto retain = [&](const SupportGeneratorLayersPtr &rows, SupportTaskKind kind, RegionRole role) {
            for (const auto *row : rows) {
                check_cancel(cancel);
                if (!row || row->polygons.empty() || !retained.insert(row).second) continue;
                SupportTask task;
                task.area = retain_support_islands(union_ex(row->polygons), &removed_precision_islands);
                if (task.area.empty()) continue;
                task.id = plan.tasks.size() + 1;
                task.kind = kind; task.role = role;
                task.nozzle = role == RegionRole::SupportInterface ? interface : base;
                task.span = {row->print_z - row->height, row->print_z, row->height};
                task.actual_height = row->height;
                task.cross_section = row->bridging ? DepositionCrossSection::RoundBridge : DepositionCrossSection::Ordinary;
                task.bed_contact = task.span.bottom_z <= EPSILON;
                task.upper_transition = row->up;
                task.base_filament_id = base.filament_id;
                task.interface_filament_id = interface.filament_id;
                task.contact_layer = kind == SupportTaskKind::TopContact ? row->idx_object_layer_above :
                    kind == SupportTaskKind::BottomContact ? row->idx_object_layer_below : invalid_index;
                if (row->overhang_polygons) task.overhang = *row->overhang_polygons;
                task.selection_reason = "single native support projection";
                task.sources.push_back({task.id, task.kind, task.contact_layer});
                ++source_counts[size_t(kind)];
                plan.tasks.emplace_back(std::move(task));
            }
        };
        // Contacts can share storage with interfaces. Keep their semantics once.
        retain(lower, SupportTaskKind::BottomContact, bottom_interfaces ? RegionRole::SupportInterface : RegionRole::SupportBase);
        retain(top, SupportTaskKind::TopContact, top_interfaces ? RegionRole::SupportInterface : RegionRole::SupportBase);
        retain(dense, SupportTaskKind::Interface, top_interfaces ? RegionRole::SupportInterface : RegionRole::SupportBase);
        retain(transition, SupportTaskKind::Transition, RegionRole::SupportBase);
        retain(body, SupportTaskKind::Base, RegionRole::SupportBase);
    });
    check_cancel(cancel);
    BOOST_LOG_TRIVIAL(info) << "[K3 native support demand] object=" << source.id().id
        << " authored_base=" << source.config().support_filament.value
        << " authored_interface=" << source.config().support_interface_filament.value
        << " base_material=" << base.filament_id + 1 << " interface_material=" << interface.filament_id + 1
        << " contacts=" << contacts_kept << " source_tasks=" << plan.tasks.size()
        << " base=" << source_counts[size_t(SupportTaskKind::Base)]
        << " interface=" << source_counts[size_t(SupportTaskKind::Interface)]
        << " top_contact=" << source_counts[size_t(SupportTaskKind::TopContact)]
        << " bottom_contact=" << source_counts[size_t(SupportTaskKind::BottomContact)]
        << " transition=" << source_counts[size_t(SupportTaskKind::Transition)]
        << " removed_precision_islands=" << removed_precision_islands;
    if (auto issue = finalize_native_support_plan(workspace, source, model, plan, cancel, placed)) return *issue;
    return plan;
}

ValidationResult validate_support_merge_plan(const PrintObject &source, const ModelWallPlan &model,
    const SupportMergePlan &plan, const std::function<void()> &cancel)
{
    if (plan.object_id != source.id().id || plan.stamp.owner_id != model.stamp.owner_id ||
        plan.stamp.revision != model.stamp.revision || plan.stamp.schema_version != model.stamp.schema_version)
        return error(source, RegionRole::SupportBase, 0., 0., PlanErrorCode::StalePlan, "support/model source identity differs");
    if (auto issue = validate_model_wall_plan_source(source, model)) return issue;
    if ((!plan.tasks.empty() && plan.native_tree_paths != is_tree(source.config().support_type.value)) ||
        (plan.native_tree_paths && !supports_tree_merge_plan(source)))
        return error(source, RegionRole::SupportBase, 0., 0., PlanErrorCode::InvalidReference,
            "support geometry provenance differs from the effective generator");
    std::set<PlanId> ids;
    for (const auto &task : plan.tasks) {
        check_cancel(cancel);
        if (auto issue = validate_nozzle_assignment(source.print()->config(), task.nozzle)) return issue;
        const int pinned = task.role == RegionRole::SupportInterface ?
            (source.config().support_interface_top_layers.value == 0 ? 0 : source.config().support_interface_filament.value) :
            source.config().support_filament.value;
        if ((task.role != RegionRole::SupportBase && task.role != RegionRole::SupportInterface) ||
            (pinned > 0 && task.nozzle.filament_id + 1 != unsigned(pinned)) ||
            task.nozzle.filament_id != (task.role == RegionRole::SupportInterface ? task.interface_filament_id : task.base_filament_id))
            return error(source, task.role, task.span.bottom_z, task.span.top_z, PlanErrorCode::InvalidMapping,
                "task role/material differs from its resolved relationship or explicit selection", task.nozzle.filament_id);
        if (task.cross_section == DepositionCrossSection::RoundBridge &&
            (task.kind != SupportTaskKind::BottomContact || task.bed_contact))
            return error(source, task.role, task.span.bottom_z, task.span.top_z, PlanErrorCode::InvalidHeight,
                "only an above-model bottom contact may use a round support bead", task.nozzle.filament_id);
        if (!task.id || !ids.insert(task.id).second || task.paths.empty() || task.area.empty())
            return error(source, task.role, task.span.bottom_z, task.span.top_z, PlanErrorCode::MissingPath,
                "task identity, final geometry or native path ownership is incomplete", task.nozzle.filament_id);
        if (auto issue = validate_support_height(source, task)) return issue;
        std::function<bool(const ExtrusionEntity &)> valid = [&](const ExtrusionEntity &entity) {
            if (auto path = dynamic_cast<const ExtrusionPath *>(&entity))
                return path->polyline.size() >= 2 && std::isfinite(path->mm3_per_mm) && path->mm3_per_mm > 0. &&
                    std::isfinite(path->width) && path->width > 0. && std::abs(path->height - task.actual_height) <= EPSILON &&
                    (task.role == RegionRole::SupportBase ?
                        (path->role() == erSupportMaterial || (task.kind == SupportTaskKind::Transition && path->role() == erSupportTransition)) :
                        path->role() == erSupportMaterialInterface);
            if (auto loop = dynamic_cast<const ExtrusionLoop *>(&entity))
                return !loop->paths.empty() && std::all_of(loop->paths.begin(), loop->paths.end(), [&](const auto &p) { return valid(p); });
            if (auto multi = dynamic_cast<const ExtrusionMultiPath *>(&entity))
                return !multi->paths.empty() && std::all_of(multi->paths.begin(), multi->paths.end(), [&](const auto &p) { return valid(p); });
            if (auto collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity))
                return !collection->entities.empty() && std::all_of(collection->entities.begin(), collection->entities.end(), [&](const auto *p) { return p && valid(*p); });
            return false;
        };
        if (!valid(task.paths)) return error(source, task.role, task.span.bottom_z, task.span.top_z, PlanErrorCode::InvalidReference,
            "native support entity role, height or extrusion is inconsistent", task.nozzle.filament_id);
    }
    // Ordinary tasks partition filled volumes. Native tree tasks retain whole
    // branches, thin roofs and contour repairs: their bead envelopes may touch or
    // overlap, just as native wall/infill beads do. They are not competing owners
    // of a filled polygon. Identity, role, material and actual-height checks above
    // still apply to every tree path; no tree geometry is re-filled here.
    if (plan.native_tree_paths) return std::nullopt;
    for (size_t i = 0; i < plan.tasks.size(); ++i)
        for (size_t j = i + 1; j < plan.tasks.size(); ++j) {
            const auto &a = plan.tasks[i]; const auto &b = plan.tasks[j];
            if (overlaps(a.span.bottom_z, a.span.top_z, b.span.bottom_z, b.span.top_z) &&
                !support_overlap(a.area, b.area).empty())
                return error(source, b.role, b.span.bottom_z, b.span.top_z, PlanErrorCode::ObjectGeometryConflict,
                    "planned support volumes overlap after role/band assignment", b.nozzle.filament_id);
        }
    return std::nullopt;
}
} // namespace Slic3r::MultiDiameter
