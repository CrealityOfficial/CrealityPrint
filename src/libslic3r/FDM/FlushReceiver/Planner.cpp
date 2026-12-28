#include "Plan.hpp"
#include "Diagnostics.hpp"
#include "Motion.hpp"
#include "../../ExtrusionEntityCollection.hpp"
#include "../../Fill/Fill.hpp"
#include "../../Flow.hpp"
#include "../../GCode/ToolOrdering.hpp"
#include "../../Layer.hpp"
#include "../../Print.hpp"
#include "../../support_new/SupportParameters.hpp"
#include "../NoWipeTowerMaterialChange.hpp"
#include "Execution.hpp"
#include "Program.hpp"
#include "ProgramInternal.hpp"
#include "Support.hpp"

#include <algorithm>
#include <boost/log/trivial.hpp>
#include <cctype>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace Slic3r {
namespace FlushReceiver {

namespace {

constexpr std::size_t no_position = std::numeric_limits<std::size_t>::max();

struct Description {
    QualificationReason reason;
    const char* option;
    const char* message;
    const char* unit;
};
// Prefer failures of actual candidate/source/transition checks over absent
// layers or protected boundary layers. Fixed priority and bounded UI output
// keep explanations stable; every nonzero counter is still logged once.
static constexpr Description descriptions[] = {
    {QualificationReason::TreeRegionProtectionWindow, "tree_region_protection_window", "The incoming tool is after a related protected root's safe region window", "transition-group checks"},
    {QualificationReason::TreeGlobalProtectionWindow, "tree_global_protection_window", "Unproven region separation requires a whole-layer window, which the incoming tool exceeds", "transition-group checks"},
    {QualificationReason::TreeProtectionIdentity, "tree_protection_identity", "The complete tree protection recipe or its finalized layer identity is missing, stale or invalid", "layer/group checks"},
    {QualificationReason::TreePredecessorToolOrder, "tree_predecessor_tool_order", "Every protected tree-wall predecessor must finish with an earlier tool in the frozen event", "transition-group checks"},
    {QualificationReason::TreePredecessorIdentity, "tree_predecessor_identity", "A tree-wall predecessor has a missing, duplicate, stale or invalid final root identity", "group checks"},
    {QualificationReason::CandidateToolWindow, "support_receiver_tool_order", "The incoming tool occurs after a protected interface/contact window", "transition-group checks"},
    {QualificationReason::OrdinaryProgramIdentity, "ordinary_support_program_identity", "A complete native ordinary shell program is missing or its sealed source identity is stale", "layer/program checks"},
    {QualificationReason::OrdinaryProgramMembers, "ordinary_support_program_members", "An ordinary shell program has an incomplete, duplicate or unsupported native member", "program checks"},
    {QualificationReason::OrdinaryProgramMixedIroning, "ordinary_support_program_mixed_ironing", "A native interface/ironing pass could print the ordinary shell program with another tool", "program checks"},
    {QualificationReason::OrganicProgramIdentity, "organic_support_program_identity", "A complete native organic Base program is missing or its sealed source identity is stale", "layer/program checks"},
    {QualificationReason::OrganicProgramMembers, "organic_support_program_members", "An organic Base program has an incomplete, duplicate or unsupported native member", "program checks"},
    {QualificationReason::OrganicProgramMixedIroning, "organic_support_program_mixed_ironing", "A native interface/ironing pass could print the organic Base program with another tool", "program checks"},
    {QualificationReason::FoundationCoverage, "support_receiver_foundation_coverage", "An earlier foundation does not cover every nominal generator footprint in the group", "group checks"},
    {QualificationReason::FoundationZContact, "support_receiver_foundation_z", "No earlier support event matches a body path's actual bottom Z", "group checks"},
    {QualificationReason::FoundationUnavailable, "support_receiver_foundation_missing", "The matched bottom-Z support event has no usable normal foundation", "group checks"},
    {QualificationReason::SupportProtectedSource, "support_receiver_protected_source", "Unbundled support roots must be pure BodyInfill; protected, mixed or unknown sources were rejected", "group checks"},
    {QualificationReason::SupportImpureGroup, "support_receiver_group_shape", "Support groups contain an unsupported role, loop, nonplanar, zero-E or invalid path", "group checks"},
    {QualificationReason::TransitionDemandFloor, "filament_minimal_purge_on_wipe_tower", "Required flushing does not exceed the non-transferable external floor", "transition checks"},
    {QualificationReason::TransitionMaterial, "receiver_transition_material", "Old and incoming filament families or temperature ranges are incompatible", "transition checks"},
    {QualificationReason::CandidateMaterial, "receiver_source_material", "Source and incoming filament families or temperature ranges are incompatible", "transition-group checks"},
    {QualificationReason::CandidateInterfaceMaterial, "support_interface_not_for_body", "The incoming interface-only filament cannot print support body", "transition-group checks"},
    {QualificationReason::TransitionFlow, "filament_flow_ratio", "Incoming filament flow is missing or not finite and positive", "transition checks"},
    {QualificationReason::CandidateVolume, "receiver_effective_volume", "Incoming-flow-adjusted group volume is not finite and positive", "transition-group checks"},
    {QualificationReason::CandidateAlreadyReserved, "receiver_already_reserved", "This instance group is already reserved by an earlier transition", "transition-group checks"},
    {QualificationReason::SupportVolume, "support_receiver_volume", "Support group volume is not finite and positive", "group checks"},
    {QualificationReason::SupportFlow, "support_receiver_print_flow", "Default support print flow is not finite and positive", "object checks"},
    {QualificationReason::TreeStyle, "tree_style_not_supported", "Tree receivers require finalized Strong, Hybrid, Slim or Organic native source programs", "object/layer checks"},
    {QualificationReason::TreeMetadataMissing, "tree_finalization_stale", "Tree metadata is missing or does not match the final geometry generation", "layer/group checks"},
    {QualificationReason::TreeInsufficientBearing, "tree_insufficient_bearing", "The native tree section lacks sufficient touching lower support", "tree checks"},
    {QualificationReason::TreeSmallCrossSection, "tree_receiver_small_cross_section", "A tree source section is too small or lacks measured area", "tree checks"},
    {QualificationReason::TreeCoolingObligation, "tree_cooling_obligation", "The generated tree interior retains a native cooling obligation", "group checks"},
    {QualificationReason::TreeStructuralObligation, "tree_structural_obligation", "The tree interior retains an extra-wall, repair or unsupported structural obligation", "group checks"},
    {QualificationReason::TreeIdentityBinding, "tree_identity_binding", "A generated tree interior or one of its complete prerequisites lost final identity binding", "group checks"},
    {QualificationReason::TreeOrderedDependency, "tree_ordered_dependency", "The tree interior belongs to an unsupported ordered ancestor or cross-root execution dependency", "group checks"},
    {QualificationReason::TreeUnknownDependency, "tree_unknown_dependency", "The generated tree interior's execution dependency is unknown", "group checks"},
    {QualificationReason::TreeMixedIroning, "tree_mixed_ironing", "The native interface/ironing pass can print required body walls again with another tool", "group checks"},
    {QualificationReason::TreeDependency, "tree_same_layer_dependency", "Legacy or unclassified tree metadata cannot prove a detachable execution group", "group checks"},
    {QualificationReason::TreeFoundationMissing, "tree_foundation_missing", "The actual bottom-Z tree event has no generated nominal foundation", "group checks"},
    {QualificationReason::TreeFoundationZContact, "tree_foundation_z", "No earlier tree support event meets the actual bottom Z", "group checks"},
    {QualificationReason::TreeFoundationCoverage, "tree_foundation_coverage", "The nominal footprint is outside the eligible lower tree domains", "group checks"},
    {QualificationReason::TreeNoInfill, "tree_no_real_infill", "No existing eligible tree interior paths were generated", "layer checks"},
    {QualificationReason::SupportInterfaceWindow, "support_receiver_interface_window", "Interface/contact sources cannot establish a valid tool window", "layer checks"},
    {QualificationReason::SkeletonImpureGroup, "skeleton_receiver_group_shape", "The group is not pure supported locked-zag skeleton infill", "group checks"},
    {QualificationReason::SkeletonVolume, "skeleton_receiver_volume", "Skeleton group volume is not finite and positive", "group checks"},
    {QualificationReason::SkeletonFlow, "skeleton_receiver_print_flow", "Skeleton region print flow is not finite and positive", "region checks"},
    {QualificationReason::SkeletonUnusedSkin, "skeleton_unused_skin", "Unused model region released its protective skin and is not a receiving source", "region checks"},
    {QualificationReason::SkeletonRegion, "skin_infill_depth", "Skeleton region or configured skin depth is invalid", "region checks"},
    {QualificationReason::SupportFixedFilament, "support_filament", "Support body filament must be automatic", "object checks"},
    {QualificationReason::SupportRaft, "raft_layers", "Support paths touching or crossing the raft are protected", "source checks"},
    {QualificationReason::SupportTypeStyle, "support_type", "Support type/style is outside ordinary default, grid or snug support", "object checks"},
    {QualificationReason::ObjectZaa, "receiver_object_zaa", DiagnosticMessage::object_zaa, "object checks"},
    {QualificationReason::EventLegacyOverride, "receiver_event_legacy_override", "Existing legacy wipe overrides prevent shared receiver ownership", "layer checks"},
    {QualificationReason::EventMixedTools, "receiver_event_mixed_tools", "The mixed-filament schedule is not resolved into a valid physical tool order", "layer checks"},
    {QualificationReason::TransitionMixedLowerSublayer, "receiver_pending_mixed_sublayer", "Lower mixed sublayers must finish before full-height receivers can print", "transition checks"},
    {QualificationReason::SkeletonMixedSublayer, "receiver_mixed_sublayer_infill", "Mixed sublayer infill retains its original component paths and cannot supply receiver capacity", "region checks"},
    {QualificationReason::EventCustomCode, "receiver_event_custom_gcode", "Custom G-code events cannot allocate receivers", "layer checks"},
    {QualificationReason::SupportOriginalToolMissing, "support_receiver_original_tool", "The original automatic support tool is absent from the frozen event", "layer checks"},
    {QualificationReason::SkeletonOriginalToolMissing, "skeleton_receiver_original_tool", "The skeleton source tool is absent from the frozen event", "region checks"},
    {QualificationReason::SupportInvalidLayer, "support_receiver_layer_invalid", "Support layer identity, type or canonical Z is invalid", "layer checks"},
    {QualificationReason::SupportModelLayerMissing, "support_receiver_model_same_z", "An actual support layer has no same-Z model layer on its own object", "layer checks"},
    {QualificationReason::SkeletonModelLayerMissing, "skeleton_receiver_model_same_z", "The object has no same-Z model layer for skeleton receivers", "layer checks"},
    {QualificationReason::EventWithoutModel, "receiver_event_support_only", "Support-only canonical Z events cannot receive flushing in this adapter", "layer checks"},
    {QualificationReason::SupportLayerMissing, "support_receiver_layer_missing", "This object has no actual support layer at the canonical Z", "layer checks"},
    {QualificationReason::SupportEmpty, "support_receiver_empty_layer", "The matched support layer contains no extrusion groups", "layer checks"},
    {QualificationReason::SkeletonEmpty, "skeleton_receiver_empty_region", "The matched skeleton region contains no fill groups", "region checks"},
    {QualificationReason::SupportFirstLayer, "support_receiver_first_layer", "The first support layer is protected", "layer checks"},
    {QualificationReason::SkeletonProtectedLayer, "skeleton_receiver_protected_layer", "Skeleton source lies in a first, last or configured protected layer", "layer checks"},
    {QualificationReason::EventWithoutTransition, "receiver_event_no_transition", "No actual tool change occurs at this canonical Z", "layer checks"}
};
static_assert(sizeof(descriptions) / sizeof(descriptions[0]) == static_cast<std::size_t>(QualificationReason::Count),
              "Every qualification counter needs a stable diagnostic description.");

// Aggregate only the immutable first-rejection counters produced by the original
// qualification pass. These are checks, not unique paths: one prototype can be
// considered in several events, incoming-tool windows or instance candidates.
QualificationAudit frozen_qualification_audit(const ToolOrdering& ordering)
{
    QualificationAudit audit;
    for (const LayerTools& layer : ordering)
        audit.merge(layer.wiping_extrusions().flush_receiver_plan().qualification_audit);
    return audit;
}

struct SourceCandidate {
    ReceiverReservation reservation;
    std::size_t last_transition = std::numeric_limits<std::size_t>::max();
    std::size_t last_receiver = 0;
    // Many instance candidates and roots share one region proof. Only a
    // successful reservation copies its value recipe into the public ledger;
    // a large global fallback rejected by tool order is never copied per copy.
    std::shared_ptr<const TreeProtectionWindowReservation> tree_protection;
    // Model-independent geometry volume, before the incoming tool's actual flow.
    double geometric_mm3 = 0.;
    double xy_rounding_loss_mm3 = 0.;
    double print_flow_ratio = 0.;
    // Complete native/simulated leaf count for the shared E5 lower bound.
    // Zero is unknown and may never supply cleaning credit.
    std::size_t e_quantization_steps = 0;
    // Freeze the physical interface tool together with automatic body mapping.
    // A virtual mixed slot must never be compared directly with incoming T.
    unsigned int original_interface_extruder = std::numeric_limits<unsigned int>::max();
    // Only DensityPlanningLayer::evaluate() may set this on null-entity
    // virtual model groups. Formal adapters and the actual native baseline keep
    // FormalOnly. This is separate from the truthful geometry/step metrics.
    DensityModelCreditGuard model_planning_guard = DensityModelCreditGuard::FormalOnly;
    // Each program member retains its own nominal geometry, seam clipping and
    // E bound. Incoming flow is applied only at the common allocation point.
    std::vector<ReceiverRootMetrics> support_member_metrics;
    // Dependent tree interiors may run only after their original body tool has
    // completed every protected wall. Independent groups keep the old lower bound.
    std::size_t earliest_tool_position = 0;
    // Moving body after an already printed contact/interface is not allowed.
    std::size_t latest_tool_position = no_position;
};

std::size_t tool_position(const LayerTools& tools, unsigned int tool)
{
    const auto it = std::find(tools.extruders.begin(), tools.extruders.end(), tool);
    return it == tools.extruders.end() ? no_position : std::size_t(it - tools.extruders.begin());
}

bool positive_finite(double value)
{
    return std::isfinite(value) && value > 0.;
}

// Do not infer eligibility from a collection's aggregate role: one protected
// descendant makes the entire, unsplit execution group ineligible. Loops,
// nonplanar/sloped paths and zero-E connectors are deliberately unsupported.
bool pure_group(const ExtrusionEntity& entity, ReceiverKind kind)
{
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity)) {
        const ExtrusionRole required_role = kind == ReceiverKind::SupportBody ? erSupportMaterial : erInternalInfill;
        return path->role() == required_role && !path->is_force_no_extrusion() &&
            path->path3() == nullptr && dynamic_cast<const ExtrusionPathSloped*>(path) == nullptr &&
            path->zaa_path_policy() == ZaaPathPolicy::Conventional &&
            (kind != ReceiverKind::Skeleton || path->is_locked_zag_skeleton()) &&
            path->polyline.size() >= 2 && positive_finite(path->mm3_per_mm) &&
            positive_finite(path->width) && positive_finite(path->height) && positive_finite(receiver_motion_volume(*path));
    }
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        return !multi->paths.empty() && std::all_of(multi->paths.begin(), multi->paths.end(),
            [kind](const ExtrusionPath& path) { return pure_group(path, kind); });
    }
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        return !collection->entities.empty() && std::all_of(collection->entities.begin(), collection->entities.end(),
            [kind](const ExtrusionEntity* child) { return child != nullptr && pure_group(*child, kind); });
    }
    return false;
}

// Match the exact simulation count without flattening or changing any root.
// Failure rejects the WHOLE source; an overflowing/unknown suffix cannot leave
// a seemingly valid prefix that overstates available cleaning credit.
bool group_e_quantization_steps(const ExtrusionEntity& entity, std::size_t& steps)
{
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity))
        return accumulate_receiver_e_quantization_steps(receiver_motion_point_count(path->polyline), steps);
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        if (multi->paths.empty()) return false;
        for (const ExtrusionPath& path : multi->paths)
            if (!group_e_quantization_steps(path, steps)) return false;
        return true;
    }
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        if (collection->entities.empty()) return false;
        for (const ExtrusionEntity* child : collection->entities)
            if (child == nullptr || !group_e_quantization_steps(*child, steps)) return false;
        return true;
    }
    return false;
}

std::string material_family(std::string value)
{
    const auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) { return char(std::toupper(ch)); });
    return value;
}

bool ordinary_material(const PrintConfig& config, unsigned int tool)
{
    return tool < config.filament_diameter.size() && !config.filament_type.values.empty() &&
        !config.filament_soluble.values.empty() && !config.filament_is_support.values.empty() &&
        !config.filament_soluble.get_at(tool) && !config.filament_is_support.get_at(tool) &&
        !material_family(config.filament_type.get_at(tool)).empty();
}

bool compatible_materials(const PrintConfig& config, unsigned int source, unsigned int incoming)
{
    if (!ordinary_material(config, source) || !ordinary_material(config, incoming) ||
        material_family(config.filament_type.get_at(source)) != material_family(config.filament_type.get_at(incoming)) ||
        config.nozzle_temperature_range_low.values.empty() || config.nozzle_temperature_range_high.values.empty() ||
        config.nozzle_temperature.values.empty())
        return false;
    const int source_low = config.nozzle_temperature_range_low.get_at(source);
    const int source_high = config.nozzle_temperature_range_high.get_at(source);
    const int target_low = config.nozzle_temperature_range_low.get_at(incoming);
    const int target_high = config.nozzle_temperature_range_high.get_at(incoming);
    const int temperature = config.nozzle_temperature.get_at(incoming);
    return source_low > 0 && target_low > 0 && source_high >= source_low && target_high >= target_low &&
        temperature >= std::max(source_low, target_low) && temperature <= std::min(source_high, target_high);
}

// Static qualification authorizes the handoff shape, including fixed templates.
// Export still validates the lifecycle and actual internal deposition.
bool supported_template(const PrintConfig& config, EligibilityIssues* issues)
{
    // Raw syntax only establishes a planning capability. It does not authorize
    // a budget or promise which conditional branch executes. The G-code path
    // still proves the unique expanded T and physical flush/receiver output.
    bool eligible = true;
    const auto reject = [&](const char* option, const char* message) {
        eligible = false;
        if (issues != nullptr) issues->push_back({option, message});
    };
    if (config.manual_filament_change.value)
        reject("manual_filament_change", "Automatic internal flushing is unavailable with manual filament changes.");
    if (!config.change_extrusion_role_gcode.value.empty())
        reject("change_extrusion_role_gcode", "The extrusion-role-change script must be empty to reuse internal flushing receivers.");
    const TemplateAdmission admission = inspect_flush_receiver_template(config.change_filament_gcode.value);
    switch (admission.failure) {
    case TemplateAdmissionFailure::None:
        break;
    case TemplateAdmissionFailure::EmptyTemplate:
        reject("change_filament_gcode", "The change-filament template is empty.");
        break;
    case TemplateAdmissionFailure::MissingTargetTool:
        reject("change_filament_gcode", "The change-filament template must contain a real target command T[next_extruder] or T{next_extruder}.");
        break;
    case TemplateAdmissionFailure::InvalidFlushMarkers:
        reject("change_filament_gcode", "The change-filament template must contain paired, non-nested standalone '; FLUSH_START' and '; FLUSH_END' comment lines.");
        break;
    }
    return eligible;
}

// Mirror process_layer's automatic-support resolution without adding a tool to
// LayerTools. In particular, interface_not_for_body is a material constraint.
SupportTools resolve_original_support_tools(const PrintConfig& config, const PrintObject& object, const LayerTools& tools)
{
    const auto& object_config = object.config();
    SupportTools result {tools.support_filament(object_config.support_filament.value),
                         tools.support_filament(object_config.support_interface_filament.value)};
    const bool automatic_body = object_config.support_filament.value == 0;
    const bool automatic_interface = object_config.support_interface_filament.value == 0;
    unsigned int automatic = tools.extruders.front();
    if (automatic_body && !automatic_interface) {
        for (unsigned int tool : tools.extruders) {
            if (config.filament_soluble.get_at(tool) ||
                (tool == result.interface_tool && object_config.support_interface_not_for_body.value))
                continue;
            automatic = tool;
            break;
        }
        result.body = automatic;
    } else if (automatic_body || automatic_interface) {
        if (config.filament_soluble.get_at(automatic))
            for (unsigned int tool : tools.extruders)
                if (!config.filament_soluble.get_at(tool)) {
                    automatic = tool;
                    break;
                }
        if (automatic_body)
            result.body = automatic;
        if (automatic_interface)
            result.interface_tool = automatic;
    }
    return result;
}

bool boundary_source(SupportFlushPathSource source)
{
    switch (source) {
    case SupportFlushPathSource::TopContact:
    case SupportFlushPathSource::BottomContact:
    case SupportFlushPathSource::Interface:
    case SupportFlushPathSource::InterfaceAsBase:
    case SupportFlushPathSource::BaseInterface:
    case SupportFlushPathSource::Raft:
    case SupportFlushPathSource::Transition:
    case SupportFlushPathSource::Ironing:
    case SupportFlushPathSource::Unknown:
    case SupportFlushPathSource::Mixed:
    case SupportFlushPathSource::TreeRepair:
        return true;
    default:
        return false;
    }
}

struct BodyWindow {
    bool valid = true;
    std::size_t last = no_position;
};

std::size_t protection_tool_position(const ExtrusionEntity& entity, const LayerTools& tools,
                                     const SupportTools& original)
{
    return entity.role() == erSupportMaterialInterface ? tool_position(tools, original.interface_tool) :
        entity.role() == erSupportMaterial ? tool_position(tools, original.body) :
        std::min(tool_position(tools, original.body), tool_position(tools, original.interface_tool));
}

BodyWindow interface_window(const SupportLayer& layer, const LayerTools& tools, const SupportTools& original)
{
    std::size_t last = no_position;
    for (std::size_t index = 0; index < layer.support_fills.entities.size(); ++index) {
        const ExtrusionEntity* entity = layer.support_fills.entities[index];
        if (entity == nullptr)
            return {false, 0}; // An incomplete source cannot prove a later safe window.
        if (entity->role() != erSupportMaterialInterface && !boundary_source(layer.support_fills.support_flush_source(index)))
            continue;
        const std::size_t position = protection_tool_position(*entity, tools, original);
        if (position == no_position)
            return {false, 0};
        last = std::min(last, position);
    }
    return {true, last};
}

// Resolve each dependency component once for this frozen tool order, then
// query roots in constant time. A connected island may contain many roots.
std::vector<BodyWindow> support_component_windows(const SupportLayer& layer, const LayerTools& tools,
    const SupportTools& original, const NativeSupportDependencies* dependencies)
{
    if (!dependencies) return {interface_window(layer, tools, original)};
    std::vector<BodyWindow> windows(dependencies->components.size());
    for (std::size_t component = 0; component < windows.size(); ++component) {
        auto& window = windows[component];
        if (component < dependencies->interface_protected_components.size() &&
            dependencies->interface_protected_components[component]) {
            window.valid = false; // Keep the complete local group in normal support output.
            continue;
        }
        for (const auto index : dependencies->components[component]) {
            if (index >= layer.support_fills.size() || !layer.support_fills.entities[index]) {
                window.valid = false;
                break;
            }
            const auto& entity = *layer.support_fills.entities[index];
            if (entity.role() != erSupportMaterialInterface && !boundary_source(layer.support_fills.support_flush_source(index)))
                continue;
            const auto position = protection_tool_position(entity, tools, original);
            if (position == no_position) { window.valid = false; break; }
            window.last = std::min(window.last, position);
        }
    }
    return windows;
}

BodyWindow support_root_window(const NativeSupportDependencies* dependencies,
    const std::vector<BodyWindow>& windows, std::size_t root)
{
    if (!dependencies) return windows.empty() ? BodyWindow{false, 0} : windows.front();
    if (root >= dependencies->root_components.size()) return {false, 0};
    const auto component = dependencies->root_components[root];
    return component < windows.size() ? windows[component] : BodyWindow{false, 0};
}

BodyWindow support_program_window(const NativeSupportDependencies* dependencies,
    const std::vector<BodyWindow>& windows, const NativeSupportProgram& program)
{
    BodyWindow result;
    for (const auto& member : program.members) {
        const auto window = support_root_window(dependencies, windows, member.root_index);
        if (!window.valid) return window;
        result.last = std::min(result.last, window.last);
    }
    return result;
}

// Organic producer exclusions describe unresolved native dependencies, not
// merely a tool deadline. Keep the current and adjacent support events closed
// whenever their SEALED producer partition contains an excluded bucket. Do not
// recreate that partition by scanning OrganicContour tags. A metadata-free
// neighbor is safe only when the same immutable source-stack receipt explicitly
// proves the query and returns an empty exclusion set.
bool organic_exclusion_window_clear(const PrintObject& object, const SupportLayer& layer,
    const detail::NativeTreeValidationScope* scope = nullptr)
{
    const auto layers = object.support_layers();
    const auto current = std::find(layers.begin(), layers.end(), &layer);
    if (current == layers.end())
        return false;
    const std::size_t index = std::size_t(current - layers.begin());
    const std::size_t first = index == 0 ? 0 : index - 1;
    const std::size_t end = std::min(layers.size(), index + 2);
    std::vector<const ExtrusionEntity*> excluded;
    for (std::size_t neighbor = first; neighbor < end; ++neighbor) {
        if (layers[neighbor] == nullptr ||
            !(scope ? detail::organic_support_excluded_roots_scoped(object, *layers[neighbor], excluded, scope) :
                      organic_support_excluded_roots(object, *layers[neighbor], excluded)) || !excluded.empty())
            return false;
    }
    return true;
}

std::shared_ptr<const detail::NativeTreeValidationScope> make_organic_collection_scope(
    const PrintObject& object)
{
    if (!no_tower_receiver_selection(object.print()->config(), object.config()).support ||
        SupportParameters::resolve_style(object) != smsTreeOrganic)
        return {};
    for (const auto* layer : object.support_layers())
        if (layer && layer->organic_receiver_metadata && layer->organic_receiver_metadata->native_snapshot)
            return detail::make_native_tree_stack_validation_scope(object, *layer);
    return {};
}

struct BoundTreeProtection {
    std::shared_ptr<const TreeProtectionWindowReservation> proof;
    std::size_t last = no_position;
};

// Producer metadata owns the COMPLETE set of related upper-bound roots and
// distinguishes a proven region component from a conservative global fallback.
// Bind only immutable identity and native tools here; this is not a spatial
// guess based on a receiver bbox, nor another expensive geometry/foundation pass.
BoundTreeProtection bind_tree_protection(const TreeReceiverProtectionProof& source,
                                         const SupportLayer& layer, const LayerTools& tools,
                                         const SupportTools& original)
{
    BoundTreeProtection result;
    if (source.source_generation == 0 || source.geometry_fingerprint == 0 ||
        !layer.tree_receiver_metadata || source.source_generation != layer.tree_receiver_metadata->source_generation ||
        source.region_index >= layer.tree_receiver_metadata->regions.size())
        return result;
    auto proof = std::make_shared<TreeProtectionWindowReservation>();
    proof->source_generation = source.source_generation;
    proof->region_index = source.region_index;
    proof->component_id = source.component_id;
    proof->region_scoped = source.region_scoped;
    proof->geometry_fingerprint = source.geometry_fingerprint;
    proof->roots.reserve(source.roots.size());
    std::size_t previous = no_position;
    for (const auto& root : source.roots) {
        const auto& fills = layer.support_fills;
        if (root.root_index >= fills.size() || root.geometry_fingerprint == 0 ||
            (previous != no_position && root.root_index <= previous) || fills.entities[root.root_index] == nullptr ||
            fills.support_flush_source(root.root_index) != root.source)
            return result;
        previous = root.root_index;
        const ExtrusionEntity* entity = fills.entities[root.root_index];
        if (entity->role() != erSupportMaterialInterface && !boundary_source(root.source))
            return result; // Earlier walls and ordinary body are not upper guards.
        const std::size_t position = protection_tool_position(*entity, tools, original);
        if (position == no_position)
            return result;
        proof->roots.push_back({root.root_index, entity, source.source_generation,
                                root.geometry_fingerprint, tools.extruders[position]});
        result.last = std::min(result.last, position);
    }
    result.proof = std::move(proof);
    return result;
}

void collect_support(const Print& print, const LayerTools& tools, const PrintObject& object, std::size_t object_id,
                     const Layer* object_layer, std::vector<SourceCandidate>& candidates, QualificationAudit& audit,
                     const detail::NativeTreeValidationScope* scope = nullptr)
{
    const auto& config = object.config();
    if (!no_tower_receiver_selection(print.config(), config).support)
        return;
    // Fixed body-material assignments are outside this adapter's contract,
    // including candidates whose assigned tool happens to match the incoming tool.
    if (config.support_filament.value != 0) {
        audit.record(QualificationReason::SupportFixedFilament);
        return;
    }
    const bool tree_type = config.support_type.value == stTree || config.support_type.value == stTreeAuto;
    // Default tree style can resolve to Organic OR Hybrid depending on the
    // native slicing conditions. Use the producer's actual resolution, never
    // reinterpret Organic's normal SupportLayer as a TreeMetadata region.
    const bool organic_enabled = tree_type && SupportParameters::resolve_style(object) == smsTreeOrganic;
    const bool tree_enabled = tree_type && !organic_enabled;
    if (!tree_enabled && !organic_enabled && ((config.support_type.value != stNormal && config.support_type.value != stNormalAuto) ||
        (config.support_style.value != smsDefault && config.support_style.value != smsGrid && config.support_style.value != smsSnug))) {
        audit.record(QualificationReason::SupportTypeStyle);
        return;
    }
    std::vector<const SupportLayer*> layers;
    for (const SupportLayer* layer : object.support_layers())
        layers.push_back(layer);
    // A source-Z lookup distinguishes a real support layer with no model event
    // from an event where this object has no support. Never inspect geometry
    // until all of the original qualification prerequisites still pass.
    const auto first = std::lower_bound(layers.begin(), layers.end(), tools.print_z - EPSILON,
        [](const SupportLayer* source, double z) { return source->print_z < z; });
    if (first == layers.end() || (*first)->print_z > tools.print_z + EPSILON) {
        audit.record(QualificationReason::SupportLayerMissing);
        return;
    }
    if (object_layer == nullptr) {
        audit.record(QualificationReason::SupportModelLayerMissing);
        return;
    }
    const double print_flow = print.default_region_config().print_flow_ratio.value;
    if (!positive_finite(print_flow)) {
        audit.record(QualificationReason::SupportFlow);
        return;
    }
    const SupportTools original = original_support_tools(print.config(), object, tools);
    if (!tools.has_extruder(original.body)) {
        audit.record(QualificationReason::SupportOriginalToolMissing);
        return;
    }
    // Match SupportParameters' constant generator spacing before with_height()
    // adjusts extrusion flow for independent body layers. Per-path flow spacing
    // and the aggregate SupportLayer::height describe different quantities.
    const double reference_spacing = support_material_flow(&object, float(object.slicing_parameters().layer_height)).spacing();
    // PrintObject's lookup APIs rely on non-null support layers sorted by Z.
    // Keep the canonical-Z window; foundation lookup resolves each leaf's own
    // bottom Z, which may skip an unrelated intervening contact-only layer.
    for (auto it = first; it != layers.end() && (*it)->print_z <= tools.print_z + EPSILON; ++it) {
        const std::size_t layer_index = std::size_t(it - layers.begin());
        if (layer_index == 0) {
            audit.record(QualificationReason::SupportFirstLayer);
            continue;
        }
        const SupportLayer* layer = *it;
        if (layer != nullptr && layer->id() == 0) {
            audit.record(QualificationReason::SupportFirstLayer);
            continue;
        }
        if (layer == nullptr || layer->support_type != (tree_enabled ? stInnerTree : stInnerNormal) ||
            !std::isfinite(layer->print_z) || std::abs(layer->print_z - tools.print_z) > EPSILON) {
            audit.record(QualificationReason::SupportInvalidLayer);
            continue;
        }
        if (organic_enabled && !organic_exclusion_window_clear(object, *layer, scope)) {
            audit.record(QualificationReason::OrganicProgramIdentity);
            continue;
        }
        // Both native families use sealed local ownership; incomplete evidence
        // keeps the whole-layer deadline rather than guessing from path bounds.
        const auto* dependencies = organic_enabled ?
            (scope ? detail::organic_support_dependencies_scoped(object, *layer, scope) :
                     organic_support_dependencies(object, *layer)) :
            (!tree_enabled ? ordinary_support_dependencies(object, *layer) : nullptr);
        const BodyWindow window = tree_enabled || dependencies ? BodyWindow{} : interface_window(*layer, tools, original);
        if (!window.valid) {
            audit.record(QualificationReason::SupportInterfaceWindow);
            continue;
        }
        const auto component_windows = !tree_enabled ?
            support_component_windows(*layer, tools, original, dependencies) : std::vector<BodyWindow>{};
        if (layer->support_fills.empty())
            audit.record(QualificationReason::SupportEmpty);
        const auto append_candidate = [&](const ExtrusionEntity* entity, std::size_t index,
                                          SupportReceiverSource source, std::uint64_t generation,
                                          const std::vector<TreePredecessorReservation>& predecessors,
                                          std::size_t earliest_position, std::size_t latest_position,
                                          const std::shared_ptr<const TreeProtectionWindowReservation>& protection) {
            const double geometric_mm3 = receiver_motion_volume(*entity);
            std::size_t e_steps = 0;
            if (!group_e_quantization_steps(*entity, e_steps)) {
                audit.record(QualificationReason::SupportImpureGroup);
                return;
            }
            for (std::size_t copy = 0; copy < object.instances().size(); ++copy) {
                SourceCandidate candidate;
                auto& reservation = candidate.reservation;
                reservation.kind = ReceiverKind::SupportBody;
                reservation.support_source = source;
                reservation.source_generation = generation;
                reservation.support_dependency_generation = dependencies ? dependencies->generation : 0;
                reservation.tree_predecessors = predecessors;
                reservation.object = &object;
                reservation.object_id = object_id;
                reservation.instance_id = copy;
                reservation.source_layer = layer;
                reservation.support_layer = layer;
                reservation.entity = entity;
                reservation.source_layer_id = layer->id();
                reservation.source_entity_index = index;
                reservation.original_extruder = original.body;
                candidate.original_interface_extruder = original.interface_tool;
                candidate.tree_protection = protection;
                candidate.geometric_mm3 = geometric_mm3;
                candidate.xy_rounding_loss_mm3 = entity ? receiver_motion_rounding_loss(*entity) : 0.;
                candidate.print_flow_ratio = print_flow;
                candidate.e_quantization_steps = e_steps;
                candidate.earliest_tool_position = earliest_position;
                candidate.latest_tool_position = latest_position;
                candidates.emplace_back(std::move(candidate));
            }
        };
        if (tree_enabled) {
            // A complete layer seal is checked once before any local proof is
            // used. Export repeats this once per layer/generation, then may use
            // the cheap shared validation helper while the source stays frozen.
            if (!layer->tree_receiver_metadata) {
                audit.record(QualificationReason::TreeMetadataMissing);
                continue;
            }
            if (!validate_tree_protection_metadata(*layer, layer->tree_receiver_metadata->source_generation)) {
                audit.record(QualificationReason::TreeProtectionIdentity);
                continue;
            }
            std::map<const TreeReceiverProtectionProof*, BoundTreeProtection> protections;
            std::set<std::size_t> program_roots;
            // The complete region is reassigned as ONE execution program. Its
            // walls are owned members, not old-tool prerequisites. Only the
            // qualified prefix receives transition credit; any clean-material
            // tail stays owned with zero credit. Protected roots remain outside
            // the program and retain the complete upper-bound recipe.
            const double nozzle = print.config().nozzle_diameter.get_at(0);
            const double seam_gap = print.default_region_config().seam_gap.get_abs_value(nozzle);
            for (const auto& program : collect_tree_receiver_programs(object, *layer, audit, true)) {
                if (config.ironing_support_layer.value && !config.support_interface_not_for_body.value &&
                    original.body != original.interface_tool) {
                    audit.record(QualificationReason::TreeMixedIroning);
                    continue;
                }
                if (program.members.empty() || program.source_generation == 0 || program.geometry_fingerprint == 0 ||
                    program.protection == nullptr) {
                    audit.record(QualificationReason::TreeIdentityBinding);
                    continue;
                }
                auto bound = protections.find(program.protection);
                if (bound == protections.end())
                    bound = protections.emplace(program.protection,
                        bind_tree_protection(*program.protection, *layer, tools, original)).first;
                if (!bound->second.proof) {
                    audit.record(QualificationReason::TreeProtectionIdentity);
                    continue;
                }
                SourceCandidate prototype;
                auto& reservation = prototype.reservation;
                reservation.kind = ReceiverKind::SupportBody;
                reservation.support_source = SupportReceiverSource::TreeProgram;
                reservation.source_generation = program.source_generation;
                reservation.support_program_id = program.program_id;
                reservation.support_program_fingerprint = program.geometry_fingerprint;
                reservation.object = &object;
                reservation.object_id = object_id;
                reservation.source_layer = layer;
                reservation.support_layer = layer;
                reservation.source_layer_id = layer->id();
                reservation.original_extruder = original.body;
                prototype.original_interface_extruder = original.interface_tool;
                prototype.print_flow_ratio = print_flow;
                prototype.tree_protection = bound->second.proof;
                prototype.latest_tool_position = bound->second.last;
                bool valid = true;
                std::set<std::size_t> members;
                for (const auto& member : program.members) {
                    if (member.entity == nullptr || member.root_index >= layer->support_fills.size() ||
                        layer->support_fills.entities[member.root_index] != member.entity ||
                        member.geometry_fingerprint == 0 || !members.insert(member.root_index).second ||
                        program_roots.count(member.root_index)) {
                        valid = false;
                        break;
                    }
                    ReceiverRootMetrics metrics;
                    if (!measure_receiver_root(*member.entity, seam_gap, metrics)) {
                        valid = false;
                        break;
                    }
                    SupportProgramMemberReservation value;
                    value.root_index = member.root_index;
                    value.entity = member.entity;
                    value.geometry_fingerprint = member.geometry_fingerprint;
                    value.is_wall = member.source == SupportFlushPathSource::TreeBranchShell;
                    reservation.support_members.push_back(value);
                    prototype.support_member_metrics.push_back(metrics);
                    prototype.geometric_mm3 += metrics.nominal_mm3;
                }
                for (const auto& predecessor : program.external_predecessors) {
                    if (!valid || predecessor.root_index >= layer->support_fills.size() ||
                        predecessor.geometry_fingerprint == 0 || members.count(predecessor.root_index) ||
                        layer->support_fills.entities[predecessor.root_index] == nullptr ||
                        layer->support_fills.support_flush_source(predecessor.root_index) != SupportFlushPathSource::TreeBranchShell ||
                        std::any_of(reservation.tree_predecessors.begin(), reservation.tree_predecessors.end(),
                            [&](const TreePredecessorReservation& item) { return item.root_index == predecessor.root_index; })) {
                        valid = false;
                        break;
                    }
                    reservation.tree_predecessors.push_back({predecessor.root_index,
                        layer->support_fills.entities[predecessor.root_index], program.source_generation,
                        predecessor.geometry_fingerprint, original.body});
                }
                if (!valid || !positive_finite(prototype.geometric_mm3)) {
                    audit.record(QualificationReason::TreeIdentityBinding);
                    continue;
                }
                prototype.earliest_tool_position = reservation.tree_predecessors.empty() ?
                    0 : tool_position(tools, original.body) + 1;
                reservation.source_entity_index = reservation.support_members.front().root_index;
                reservation.entity = reservation.support_members.front().entity;
                program_roots.insert(members.begin(), members.end());
                for (std::size_t copy = 0; copy < object.instances().size(); ++copy) {
                    SourceCandidate candidate = prototype;
                    candidate.reservation.instance_id = copy;
                    candidates.emplace_back(std::move(candidate));
                }
            }
            // Keep the old interior-only protocol for regions without a proven
            // program. Never expose both representations of an owned root.
            // Prove prototype geometry once; the common ledger still governs
            // instance identity, incoming flow, materials and protected windows.
            for (const auto& group : collect_tree_support_groups(object, *layer, audit, true)) {
                if (program_roots.count(group.root_index))
                    continue;
                // The native mixed interface/ironing pass may print body roots
                // again with the interface tool. A dependent interior cannot
                // borrow a wall whose full normal execution also occurs at a
                // later tool: preserve both native passes and external flushing.
                // Independent V1-A interiors retain their existing contract.
                if (!group.predecessors.empty() && config.ironing_support_layer.value &&
                    !config.support_interface_not_for_body.value && original.body != original.interface_tool) {
                    audit.record(QualificationReason::TreeMixedIroning);
                    continue;
                }
                const auto& fills = layer->support_fills;
                if (group.entity == nullptr || group.root_index >= fills.size() ||
                    fills.entities[group.root_index] != group.entity || group.source_generation == 0 ||
                    fills.support_flush_source(group.root_index) != SupportFlushPathSource::TreeBodyInfill ||
                    !layer->tree_receiver_metadata || !layer->tree_receiver_metadata->finalized ||
                    layer->tree_receiver_metadata->source_generation != group.source_generation) {
                    audit.record(QualificationReason::TreeMetadataMissing);
                    continue;
                }
                if (group.protection == nullptr || group.protection->source_generation != group.source_generation) {
                    audit.record(QualificationReason::TreeProtectionIdentity);
                    continue;
                }
                auto bound = protections.find(group.protection);
                if (bound == protections.end())
                    bound = protections.emplace(group.protection,
                        bind_tree_protection(*group.protection, *layer, tools, original)).first;
                if (!bound->second.proof) {
                    audit.record(QualificationReason::TreeProtectionIdentity);
                    continue;
                }
                // The adapter already proved complete, pure same-island walls
                // against final geometry. Bind those immutable roots to this
                // event's real automatic body tool; do not infer predecessors
                // from roles, add a tool, or move any protected wall path.
                std::vector<TreePredecessorReservation> predecessors;
                predecessors.reserve(group.predecessors.size());
                bool valid_predecessors = true;
                for (const auto& predecessor : group.predecessors) {
                    if (predecessor.root_index >= fills.size() || predecessor.root_index == group.root_index ||
                        predecessor.geometry_fingerprint == 0 || fills.entities[predecessor.root_index] == nullptr ||
                        fills.support_flush_source(predecessor.root_index) != SupportFlushPathSource::TreeBranchShell ||
                        std::any_of(predecessors.begin(), predecessors.end(), [&](const TreePredecessorReservation& existing) {
                            return existing.root_index == predecessor.root_index;
                        })) {
                        valid_predecessors = false;
                        break;
                    }
                    TreePredecessorReservation proof;
                    proof.root_index = predecessor.root_index;
                    proof.entity = fills.entities[predecessor.root_index];
                    proof.source_generation = group.source_generation;
                    proof.geometry_fingerprint = predecessor.geometry_fingerprint;
                    proof.original_extruder = original.body;
                    predecessors.push_back(proof);
                }
                if (!valid_predecessors) {
                    audit.record(QualificationReason::TreePredecessorIdentity);
                    continue;
                }
                const std::size_t original_position = tool_position(tools, original.body);
                if (!predecessors.empty() && original_position == no_position) {
                    audit.record(QualificationReason::TreePredecessorIdentity);
                    continue;
                }
                // All admitted predecessors are body-role roots. Automatic
                // support therefore prints them with this one original tool.
                // An incoming at the same position is too early: normal support
                // is emitted only after its tool-change/receiver entry point.
                const std::size_t earliest = predecessors.empty() ? 0 : original_position + 1;
                append_candidate(group.entity, group.root_index, SupportReceiverSource::TreeInterior,
                                 group.source_generation, predecessors, earliest,
                                 bound->second.last, bound->second.proof);
            }
            continue;
        }
        // A sheath and its associated native fill are one producer-owned
        // ordered unit, even when the native generator exposes several direct
        // roots. Source labels alone cannot reconstruct that cohort. Capture
        // and validation seal the complete source stack, including upper guards;
        // the old inset-based BodyInfill foundation is not a wall proof.
        // Producer ownership survives a failed seal. A damaged source tag must
        // not turn one sheath-associated fill root into an independently usable
        // legacy BodyInfill group. These identities only EXCLUDE fallback; they
        // never grant credit or reconstruct a missing complete program.
        // Each trusted producer owns a separate immutable capability. Sharing
        // execution must not change provenance or remint a program from tags.
        const NativeSupportReceiverMetadata* metadata = organic_enabled ?
            layer->organic_receiver_metadata.get() : layer->ordinary_receiver_metadata.get();
        const auto expected_source = organic_enabled ? SupportFlushPathSource::OrganicContour : SupportFlushPathSource::BodyShell;
        const auto expected_producer = organic_enabled ? NativeSupportProducer::OrganicTreeBase : NativeSupportProducer::OrdinaryBase;
        const auto identity_reason = organic_enabled ? QualificationReason::OrganicProgramIdentity : QualificationReason::OrdinaryProgramIdentity;
        const auto members_reason = organic_enabled ? QualificationReason::OrganicProgramMembers : QualificationReason::OrdinaryProgramMembers;
        const auto ironing_reason = organic_enabled ? QualificationReason::OrganicProgramMixedIroning : QualificationReason::OrdinaryProgramMixedIroning;
        // A mixed ordinary producer bucket protects the complete event,
        // including any companion roots. It must not fall back to per-root
        // BodyInfill receiving, even when capture failed or tags changed.
        if (!organic_enabled && metadata && !metadata->excluded_producer_roots.empty()) {
            audit.record(QualificationReason::SupportProtectedSource);
            continue;
        }
        std::set<const ExtrusionEntity*> declared_program_roots;
        if (metadata != nullptr)
            declared_program_roots.insert(metadata->producer_roots.begin(), metadata->producer_roots.end());
        std::set<std::size_t> program_roots;
        const auto programs = organic_enabled ?
            (scope ? detail::collect_organic_support_receiver_programs_scoped(object, *layer, scope) :
                     collect_organic_support_receiver_programs(object, *layer)) :
            collect_ordinary_support_receiver_programs(object, *layer);
        if (programs.empty() && (!declared_program_roots.empty() ||
            layer->support_fills.has_support_flush_source(expected_source)))
        {
            auto reason = identity_reason;
            if (organic_enabled && metadata != nullptr) {
                if (!tree_receiver_section_eligible(metadata->minimum_section_area_mm2))
                    reason = QualificationReason::TreeSmallCrossSection;
                else if (tree_receiver_has_rejection(metadata->organic_overhang_rejections, TreeReceiverRejection::InsufficientBearing))
                    reason = QualificationReason::TreeInsufficientBearing;
                else if (tree_receiver_has_rejection(metadata->organic_overhang_rejections, TreeReceiverRejection::StructuralObligation))
                    reason = QualificationReason::TreeStructuralObligation;
            }
            audit.record(reason);
        }
        const double seam_gap = print.default_region_config().seam_gap.get_abs_value(
            print.config().nozzle_diameter.get_at(0));
        for (const NativeSupportProgram* program : programs) {
            if (program == nullptr || program->members.empty() || program->source_generation == 0 ||
                program->geometry_fingerprint == 0 || program->producer != expected_producer) {
                audit.record(identity_reason);
                continue;
            }
            // A producer-owned program remains whole when any member touches
            // the raft. Never salvage the other members as independent roots.
            if (std::any_of(program->members.begin(), program->members.end(), [&](const auto& member) {
                    return !member.entity || !support_receiver_above_raft(*member.entity, *layer, object);
                })) {
                audit.record(QualificationReason::SupportRaft);
                continue;
            }
            // Preserve the existing native interface pass. It may repeat body
            // roots during ironing; moving only one such pass to a new tool
            // cannot be proven complete by a source-program reservation.
            if (config.ironing_support_layer.value && !config.support_interface_not_for_body.value &&
                original.body != original.interface_tool) {
                audit.record(ironing_reason);
                continue;
            }
            SourceCandidate prototype;
            auto& reservation = prototype.reservation;
            reservation.kind = ReceiverKind::SupportBody;
            reservation.support_source = organic_enabled ? SupportReceiverSource::OrganicShellProgram :
                                                               SupportReceiverSource::OrdinaryShellProgram;
            reservation.source_generation = program->source_generation;
            reservation.support_program_id = program->program_id;
            reservation.support_program_fingerprint = program->geometry_fingerprint;
            reservation.object = &object;
            reservation.object_id = object_id;
            reservation.source_layer = layer;
            reservation.support_layer = layer;
            reservation.source_layer_id = layer->id();
            reservation.original_extruder = original.body;
            prototype.original_interface_extruder = original.interface_tool;
            prototype.print_flow_ratio = print_flow;
            const auto program_window = support_program_window(dependencies, component_windows, *program);
            if (!program_window.valid) {
                audit.record(QualificationReason::SupportInterfaceWindow);
                continue;
            }
            reservation.support_dependency_generation = dependencies ? dependencies->generation : 0;
            prototype.latest_tool_position = program_window.last;
            bool valid = std::isfinite(seam_gap) && seam_gap >= 0.;
            std::set<std::size_t> members;
            std::size_t previous = no_position;
            for (const auto& member : program->members) {
                if (!valid || member.entity == nullptr || member.root_index >= layer->support_fills.size() ||
                    layer->support_fills.entities[member.root_index] != member.entity ||
                    member.source != expected_source ||
                    layer->support_fills.support_flush_source(member.root_index) != member.source ||
                    member.geometry_fingerprint == 0 || !members.insert(member.root_index).second ||
                    (previous != no_position && member.root_index <= previous) ||
                    program_roots.count(member.root_index)) {
                    valid = false;
                    break;
                }
                previous = member.root_index;
                ReceiverRootMetrics metrics;
                if (!measure_receiver_root(*member.entity, seam_gap, metrics)) {
                    valid = false;
                    break;
                }
                SupportProgramMemberReservation value;
                value.root_index = member.root_index;
                value.entity = member.entity;
                value.geometry_fingerprint = member.geometry_fingerprint;
                // A producer cohort is not a separate pure-wall proof.
                // Keep both BodyShell and OrganicContour source semantics;
                // do not relabel Organic roots as TreeBranchShell members.
                value.is_wall = false;
                reservation.support_members.push_back(value);
                prototype.support_member_metrics.push_back(metrics);
                prototype.geometric_mm3 += metrics.nominal_mm3;
            }
            if (!valid || !positive_finite(prototype.geometric_mm3)) {
                audit.record(members_reason);
                continue;
            }
            reservation.source_entity_index = reservation.support_members.front().root_index;
            reservation.entity = reservation.support_members.front().entity;
            program_roots.insert(members.begin(), members.end());
            for (std::size_t copy = 0; copy < object.instances().size(); ++copy) {
                SourceCandidate candidate = prototype;
                candidate.reservation.instance_id = copy;
                candidates.emplace_back(std::move(candidate));
            }
        }
        // Organic has only its complete native-program representation. A
        // missing/failed capture (or a mutated source label) cannot fall through
        // to legacy ordinary BodyInfill, even when the geometric role matches.
        if (organic_enabled)
            continue;
        for (std::size_t index = 0; index < layer->support_fills.entities.size(); ++index) {
            // A complete program and its physical members cannot also be
            // exposed as individually reusable single-root sources. Unproven
            // BodyShell roots remain ordinary native output with zero credit.
            if (program_roots.count(index) || declared_program_roots.count(layer->support_fills.entities[index]) ||
                layer->support_fills.support_flush_source(index) == SupportFlushPathSource::BodyShell)
                continue;
            const ExtrusionEntity* entity = layer->support_fills.entities[index];
            if (entity == nullptr) {
                audit.record(QualificationReason::SupportImpureGroup);
                continue;
            }
            if (layer->support_fills.support_flush_source(index) != SupportFlushPathSource::BodyInfill) {
                audit.record(QualificationReason::SupportProtectedSource);
                continue;
            }
            if (!pure_group(*entity, ReceiverKind::SupportBody)) {
                audit.record(QualificationReason::SupportImpureGroup);
                continue;
            }
            if (!support_receiver_above_raft(*entity, *layer, object)) {
                audit.record(QualificationReason::SupportRaft);
                continue;
            }
            // Qualify the entire unsplit group once. Diagnostics consume this
            // frozen outcome without generating footprints or clipping again.
            const FoundationResult foundation = evaluate_support_foundation(*entity, *layer, object, reference_spacing);
            const auto intervals = foundation == FoundationResult::OutsideRegion ?
                support_foundation_intervals(*entity, *layer, object, reference_spacing) :
                std::vector<SupportFoundationInterval>{};
            if (foundation != FoundationResult::Supported && intervals.empty()) {
                audit.record(foundation == FoundationResult::MissingLayer ? QualificationReason::FoundationUnavailable :
                    foundation == FoundationResult::VerticalGap ? QualificationReason::FoundationZContact :
                    foundation == FoundationResult::OutsideRegion ? QualificationReason::FoundationCoverage :
                    QualificationReason::SupportImpureGroup);
                continue;
            }
            const double volume = receiver_motion_volume(*entity);
            if (!positive_finite(volume)) {
                audit.record(QualificationReason::SupportVolume);
                continue;
            }
            // Recover only gap-free coverage of the complete ordinary path.
            // An uncovered prefix, suffix or interior would leave isolated
            // normal fragments; keep that native root whole instead.
            if (!intervals.empty() && (intervals.front().begin_mm3 > 0. || intervals.back().end_mm3 < volume ||
                std::adjacent_find(intervals.begin(), intervals.end(), [](const auto& a, const auto& b) {
                    return b.begin_mm3 > a.end_mm3;
                }) != intervals.end())) {
                audit.record(QualificationReason::FoundationCoverage);
                continue;
            }
            const auto candidate_window = support_root_window(dependencies, component_windows, index);
            if (!candidate_window.valid) {
                audit.record(QualificationReason::SupportInterfaceWindow);
                continue;
            }
            if (foundation == FoundationResult::Supported) {
                append_candidate(entity, index, SupportReceiverSource::Ordinary, 0, {}, 0, candidate_window.last, {});
            } else {
                std::size_t fragment_id = 1;
                for (const auto& interval : intervals) {
                    auto output = receiver_source_interval(*entity, interval.begin_mm3, interval.end_mm3, true);
                    std::size_t steps = 0;
                    if (!output || !group_e_quantization_steps(*output, steps)) continue;
                    const auto first = candidates.size();
                    append_candidate(entity, index, SupportReceiverSource::Ordinary, 0, {}, 0, candidate_window.last, {});
                    for (auto i = first; i < candidates.size(); ++i) {
                        auto& candidate = candidates[i];
                        auto& r = candidate.reservation;
                        r.ordinary_partial = true;
                        r.output = output;
                        r.source_begin_mm3 = interval.begin_mm3;
                        r.source_end_mm3 = interval.end_mm3;
                        r.source_fingerprint = support_receiver_entity_fingerprint(*entity);
                        r.output_fingerprint = support_receiver_entity_fingerprint(*output);
                        r.fragment_id = fragment_id;
                        candidate.geometric_mm3 = receiver_motion_volume(*output);
                        candidate.xy_rounding_loss_mm3 = receiver_motion_rounding_loss(*output);
                        candidate.e_quantization_steps = steps;
                    }
                    ++fragment_id;
                }
            }
        }
    }
}

struct SkeletonRegionSource {
    ReceiverReservation reservation;
    double print_flow_ratio = 0.;
};

// Authorization belongs to a real object/model layer/region, independently of
// whether its current paths or a temporary density simulation supply capacity.
// Keep this single qualification path for the final collector and the density
// oracle: a virtual group must never bypass a protected layer, invalid skin
// depth, missing original tool or incompatible print-flow configuration.
void collect_skeleton_regions(const Print& print, const LayerTools& tools, const PrintObject& object,
                              std::size_t object_id, const Layer* layer,
                              std::vector<SkeletonRegionSource>& regions,
                              QualificationAudit& audit, bool structural_only = false)
{
    if (!no_tower_receiver_selection(print.config(), object.config()).model_enabled())
        return;
    if (layer == nullptr) {
        audit.record(QualificationReason::SkeletonModelLayerMissing);
        return;
    }
    if (layer->lower_layer == nullptr || layer->upper_layer == nullptr || layer->bottom_z() <= EPSILON) {
        audit.record(QualificationReason::SkeletonProtectedLayer);
        return;
    }
    std::size_t index_in_object = no_position;
    const auto layers = object.layers();
    // Use the already resolved model layer's exact Z to find its vector index.
    // Keep pointer identity checking (and equal-Z duplicates) so protection is
    // based on the real source layer, never on a neighbouring canonical event.
    const auto first = std::lower_bound(layers.begin(), layers.end(), layer->print_z,
        [](const Layer* source, double z) { return source->print_z < z; });
    for (auto it = first; it != layers.end() && (*it)->print_z == layer->print_z; ++it)
        if (*it == layer) {
            index_in_object = std::size_t(it - layers.begin());
            break;
        }
    const std::size_t bottom_guard = std::size_t(std::max(1, print.config().bottom_fill_flush_layers.value));
    const std::size_t top_guard = std::size_t(std::max(1, print.config().top_fill_flush_layers.value));
    if (index_in_object == no_position || index_in_object < bottom_guard || top_guard >= layers.size() - index_in_object) {
        audit.record(QualificationReason::SkeletonProtectedLayer);
        return;
    }
    for (std::size_t region_index = 0; region_index < layer->regions().size(); ++region_index) {
        const LayerRegion* region = layer->regions()[region_index];
        if (region == nullptr || !std::isfinite(region->region().config().skin_infill_depth.value) ||
            region->region().config().skin_infill_depth.value < 0.) {
            audit.record(QualificationReason::SkeletonRegion);
            continue;
        }
        if (!model_receiver_is_full_height(tools, *region)) {
            audit.record(tools.mixed_group_by_slot(tools.sparse_infill_filament(*region)) != nullptr ?
                QualificationReason::SkeletonMixedSublayer : QualificationReason::SkeletonOriginalToolMissing);
            continue;
        }
        // Releasing an unused bright region's skin also retires its receiving
        // capacity. Dark/configured-zero hosts remain valid without a skin band.
        if (!structural_only && no_wipe_tower_skin_infill_depth(print.config(), *region) > EPSILON) {
            const float* resolved = print.lockedzag_skin_infill_depth(*region);
            if (resolved != nullptr && *resolved <= EPSILON) {
                audit.record(QualificationReason::SkeletonUnusedSkin);
                continue;
            }
        }
        const double print_flow = region->region().config().print_flow_ratio.value;
        if (!positive_finite(print_flow)) {
            audit.record(QualificationReason::SkeletonFlow);
            continue;
        }
        const unsigned int original = tools.sparse_infill_filament(*region);
        if (!tools.has_extruder(original)) {
            audit.record(QualificationReason::SkeletonOriginalToolMissing);
            continue;
        }
        SkeletonRegionSource source;
        source.reservation.kind = ReceiverKind::Skeleton;
        source.reservation.object = &object;
        source.reservation.object_id = object_id;
        source.reservation.source_layer = layer;
        source.reservation.region = region;
        source.reservation.source_layer_id = layer->id();
        source.reservation.region_id = region_index;
        source.reservation.original_extruder = original;
        source.print_flow_ratio = print_flow;
        regions.emplace_back(std::move(source));
    }
}

void append_skeleton_group(const SkeletonRegionSource& source, const ExtrusionEntity* entity,
                           std::size_t source_index, double geometric_mm3,
                           std::vector<SourceCandidate>& candidates, std::size_t e_steps)
{
    for (std::size_t copy = 0; copy < source.reservation.object->instances().size(); ++copy) {
        SourceCandidate candidate;
        candidate.reservation = source.reservation;
        candidate.reservation.instance_id = copy;
        candidate.reservation.entity = entity;
        candidate.reservation.source_entity_index = source_index;
        candidate.geometric_mm3 = geometric_mm3;
        candidate.xy_rounding_loss_mm3 = entity ? receiver_motion_rounding_loss(*entity) : 0.;
        candidate.print_flow_ratio = source.print_flow_ratio;
        candidate.e_quantization_steps = e_steps;
        candidates.emplace_back(std::move(candidate));
    }
}

void collect_skeleton(const Print& print, const LayerTools& tools, const PrintObject& object, std::size_t object_id,
                      const Layer* layer, std::vector<SourceCandidate>& candidates,
                      QualificationAudit& audit)
{
    std::vector<SkeletonRegionSource> regions;
    collect_skeleton_regions(print, tools, object, object_id, layer, regions, audit);
    for (const SkeletonRegionSource& source : regions) {
        const LayerRegion* region = source.reservation.region;
        if (region->fills.empty())
            audit.record(QualificationReason::SkeletonEmpty);
        for (std::size_t index = 0; index < region->fills.entities.size(); ++index) {
            const ExtrusionEntity* entity = region->fills.entities[index];
            if (entity == nullptr || !pure_group(*entity, ReceiverKind::Skeleton)) {
                audit.record(QualificationReason::SkeletonImpureGroup);
                continue;
            }
            const double volume = receiver_motion_volume(*entity);
            if (!positive_finite(volume)) {
                audit.record(QualificationReason::SkeletonVolume);
                continue;
            }
            std::size_t e_steps = 0;
            if (!group_e_quantization_steps(*entity, e_steps)) {
                audit.record(QualificationReason::SkeletonImpureGroup);
                continue;
            }
            append_skeleton_group(source, entity, index, volume, candidates, e_steps);
        }
    }
}

// A malformed flushing matrix must not silently become zero demand through the
// legacy helper's invalid-index fallback. Invalid cleaning demand prevents safe
// export independently of the host-color skin policy.
bool skeleton_participates(const Print& print, const LayerTools& tools, unsigned old_tool, unsigned new_tool)
{
    if (!tools.has_object || tools.custom_gcode != nullptr ||
        !full_height_receiver_window(tools, new_tool) ||
        !compatible_materials(print.config(), old_tool, new_tool))
        return false;
    for (std::size_t id = 0; id < print.objects().size(); ++id) {
        const PrintObject* object = print.objects()[id];
        if (object == nullptr || object->zaa_slice_decision().is_supported() ||
            no_tower_receiver_selection(print.config(), object->config()).model != NoTowerModelReceiver::Skeleton)
            continue;
        std::vector<SkeletonRegionSource> regions;
        QualificationAudit ignored;
        // Demand must not depend on trial density, released skins or whether
        // support happens to cover the demand before the model is consumed.
        collect_skeleton_regions(print, tools, *object, id,
            object->get_layer_at_printz(tools.print_z, EPSILON), regions, ignored, true);
        for (const auto& source : regions) {
            const LayerRegion& region = *source.reservation.region;
            if (compatible_materials(print.config(), source.reservation.original_extruder, new_tool) &&
                positive_finite(region.region().config().sparse_infill_density.value) &&
                std::any_of(region.fill_surfaces.surfaces.begin(), region.fill_surfaces.surfaces.end(),
                    [](const Surface& surface) { return surface.surface_type == stInternal && !surface.expolygon.empty(); }))
                return true;
        }
    }
    return false;
}

std::pair<double, double> cleaning_budget(const Print& print, const LayerTools& tools,
                                        unsigned int old_tool, unsigned int new_tool)
{
    const auto& config = print.config();
    const std::size_t count = config.filament_diameter.size();
    const auto matrix = get_flush_volumes_matrix(config.flush_volumes_matrix.values, 0,
                                                std::max<std::size_t>(1, config.nozzle_diameter.size()), count);
    if (count == 0 || old_tool >= count || new_tool >= count || matrix.size() != count * count ||
        !std::isfinite(config.flush_multiplier.value) || config.flush_multiplier.value < 0.)
        throw std::runtime_error("Support flushing receivers: invalid flushing matrix, filament index or multiplier; full external flushing cannot be determined.");
    const double raw = matrix[std::size_t(old_tool) * count + new_tool];
    double required = raw * config.flush_multiplier.value;
    if (!std::isfinite(raw) || raw < 0. || !std::isfinite(required) || required < 0.)
        throw std::runtime_error("Automatic no-tower flushing: invalid cleaning demand.");
    if (skeleton_participates(print, tools, old_tool, new_tool)) {
        const double cleaning = config.prime_volume.value;
        if (!std::isfinite(cleaning) || cleaning < 0.)
            throw std::runtime_error("Automatic no-tower flushing: invalid cleaning volume.");
        required = std::max(required, cleaning);
    }
    const double thermal = print.no_tower_thermal_purge_volume(tools.print_z, old_tool, new_tool);
    if (!std::isfinite(thermal) || thermal < 0.)
        throw std::runtime_error("Automatic no-tower flushing: invalid idle purge volume.");
    required = std::max(required, thermal);
    // All allowed sources share one complete transition demand Q. A
    // tower's minimum purge is not an independent compulsory outside floor.
    // Only complete conservative coverage replaces the outside trip. Otherwise
    // the manufacturer's full template owns external flushing without adaptation.
    // Export independently proves actual internal output before accepting credit.
    return {required, 0.};
}

bool event_may_receive(bool eligible, const LayerTools& tools)
{
    return eligible && !tools.wiping_extrusions().is_anything_overridden() &&
        tools.has_object && tools.custom_gcode == nullptr && !tools.extruders.empty() &&
        full_height_receiver_window(tools, tools.extruders.back());
}

// Regional capacity includes every eligible instance, but quotas are consumed
// in original source order. Ranking regions must not reorder their paths or
// let an early, partially selected region spend a later region's allocation.
std::vector<double> model_source_quotas(const std::vector<SourceCandidate>& sources,
                                      const std::vector<WholeGroupCandidate>& eligible,
                                      double remaining_mm3)
{
    using RegionKey = std::tuple<std::size_t, std::size_t, std::size_t, unsigned int>;
    struct Region {
        double capacity_mm3 = 0.;
        double ordering_capacity_mm3 = 0.;
        unsigned int host_filament = 0;
        std::vector<std::pair<std::size_t, double>> sources;
    };
    std::map<RegionKey, Region> regions;
    for (const auto& candidate : eligible) {
        const auto& reservation = sources[candidate.stable_index].reservation;
        auto& region = regions[{reservation.object_id, reservation.source_layer_id,
                                reservation.region_id, reservation.original_extruder}];
        region.capacity_mm3 = std::min(std::numeric_limits<double>::max() - candidate.volume_mm3,
                                      region.capacity_mm3) + candidate.volume_mm3;
        const int wall_filament = no_wipe_tower_host_wall_filament(*reservation.region);
        region.host_filament = wall_filament > 0 ? unsigned(wall_filament - 1) : reservation.original_extruder;
        region.sources.emplace_back(candidate.stable_index, candidate.volume_mm3);
    }
    // Like sort_bins(), freeze ranking by full trajectory capacity, including
    // sources used by earlier changes. Availability above still uses only the
    // currently qualified remainder, with incoming-flow/E uncertainty bounds.
    for (const auto& source : sources) {
        const auto& reservation = source.reservation;
        if (reservation.kind != ReceiverKind::Skeleton) continue;
        const auto found = regions.find({reservation.object_id, reservation.source_layer_id,
                                         reservation.region_id, reservation.original_extruder});
        if (found == regions.end()) continue;
        const double full_capacity = (source.geometric_mm3 + reservation.source_begin_mm3) * source.print_flow_ratio;
        auto& capacity = found->second.ordering_capacity_mm3;
        capacity = std::min(std::numeric_limits<double>::max() - full_capacity, capacity) + full_capacity;
    }
    std::vector<ModelRegionCandidate> candidates;
    std::vector<const Region*> ordered_regions;
    for (const auto& entry : regions) {
        candidates.push_back({entry.second.capacity_mm3, ordered_regions.size(),
                              entry.second.host_filament, entry.second.ordering_capacity_mm3});
        ordered_regions.push_back(&entry.second);
    }
    std::vector<double> quotas(sources.size(), 0.);
    for (const auto& allocation : allocate_model_receiver_regions(candidates, remaining_mm3)) {
        double remaining = allocation.volume_mm3;
        for (const auto& source : ordered_regions[allocation.stable_index]->sources) {
            const double take = std::min(source.second, remaining);
            quotas[source.first] = take;
            remaining -= take;
            if (remaining <= 0.) break;
        }
    }
    return quotas;
}



bool independent_ordinary_path(const ReceiverReservation& receiver)
{
    if (receiver.kind != ReceiverKind::SupportBody || receiver.support_source != SupportReceiverSource::Ordinary ||
        receiver.support_layer == nullptr || receiver.support_layer->support_fills.no_sort ||
        receiver.previous_part || !receiver.support_members.empty() || !receiver.tree_predecessors.empty())
        return false;
    const auto* source = dynamic_cast<const ExtrusionPath*>(receiver.entity);
    const auto* output = dynamic_cast<const ExtrusionPath*>(receiver.output_entity());
    return source && output && source->can_reverse() && output->can_reverse() &&
        source->first_point() != source->last_point() && output->first_point() != output->last_point();
}

// A continuity trial only; the complete layer is compared with the established
// allocator before any ownership or density result can escape.
std::vector<std::size_t> compact_ordinary_selection(const std::vector<WholeGroupCandidate>& eligible,
    const std::vector<SourceCandidate>& sources, double required, std::size_t incoming_position)
{
    auto ordered = eligible;
    std::stable_sort(ordered.begin(), ordered.end(), [&](const auto& left, const auto& right) {
        const bool left_urgent = left.latest_tool_position == incoming_position;
        const bool right_urgent = right.latest_tool_position == incoming_position;
        if (left_urgent != right_urgent) return left_urgent;
        const bool left_partial = sources[left.stable_index].reservation.ordinary_partial;
        const bool right_partial = sources[right.stable_index].reservation.ordinary_partial;
        if (left_partial != right_partial) return !left_partial;
        if (left.volume_mm3 != right.volume_mm3) return left.volume_mm3 > right.volume_mm3;
        return left.stable_index < right.stable_index;
    });
    std::vector<std::size_t> selected;
    double remaining = required;
    for (const auto& candidate : ordered) {
        if (remaining <= 0.) break;
        selected.push_back(candidate.stable_index);
        remaining = std::max(0., remaining - candidate.volume_mm3);
    }
    return selected;
}

std::pair<std::size_t, std::size_t> ordinary_fragment_cost(const LayerPlan& plan)
{
    std::set<ReceiverKey> roots;
    std::size_t parts = 0, receivers = 0;
    const auto add = [&](const ReceiverReservation& receiver) {
        if (!independent_ordinary_path(receiver)) return;
        auto key = receiver.key();
        key.fragment_id = 0;
        roots.insert(key);
        ++parts;
    };
    for (const auto& event : plan.transitions)
        for (const auto& receiver : event.receivers) {
            add(receiver);
            if (independent_ordinary_path(receiver)) ++receivers;
        }
    for (const auto& remainder : plan.remainders) add(remainder);
    return {parts - roots.size(), receivers};
}

bool preserves_other_receivers(const TransitionPlan& before, const TransitionPlan& after)
{
    std::vector<const ReceiverReservation*> old_receivers, new_receivers;
    for (const auto& receiver : before.receivers)
        if (!independent_ordinary_path(receiver)) old_receivers.push_back(&receiver);
    for (const auto& receiver : after.receivers)
        if (!independent_ordinary_path(receiver)) new_receivers.push_back(&receiver);
    if (old_receivers.size() != new_receivers.size()) return false;
    for (std::size_t i = 0; i < old_receivers.size(); ++i) {
        const auto& old = *old_receivers[i];
        const auto& next = *new_receivers[i];
        if (old.key() < next.key() || next.key() < old.key() || old.credit_mm3 != next.credit_mm3 ||
            old.expected_print_mm3 != next.expected_print_mm3 || old.output_fingerprint != next.output_fingerprint ||
            old.support_member_begin != next.support_member_begin || old.support_members.size() != next.support_members.size())
            return false;
    }
    return true;
}

double receiver_travel(const ReceiverReservation& from, const ReceiverReservation& to)
{
    const Point end = from.output_entity()->last_point() + from.object->instances()[from.instance_id].shift;
    const Point start = to.output_entity()->first_point() + to.object->instances()[to.instance_id].shift;
    return (end - start).cast<double>().norm();
}

double ordinary_travel_cost(const TransitionPlan& event)
{
    double travel = 0.;
    for (std::size_t i = 1; i < event.receivers.size(); ++i)
        if (independent_ordinary_path(event.receivers[i - 1]) && independent_ordinary_path(event.receivers[i]))
            travel += receiver_travel(event.receivers[i - 1], event.receivers[i]);
    return travel;
}

void order_independent_ordinary_paths(TransitionPlan& event)
{
    auto& receivers = event.receivers;
    std::vector<std::size_t> reordered;
    std::vector<std::pair<std::size_t, std::size_t>> interiors;
    double saved_travel = 0.;
    std::size_t begin = 0;
    while (begin < receivers.size()) {
        if (!independent_ordinary_path(receivers[begin])) { ++begin; continue; }
        std::size_t end = begin + 1;
        while (end < receivers.size() && independent_ordinary_path(receivers[end])) ++end;
        if (end - begin > 3) {
            // Keep both event/barrier boundaries and every native direction.
            std::vector<std::size_t> order;
            for (std::size_t i = begin; i < end; ++i) order.push_back(i);
            constexpr std::size_t lookahead = 64;
            for (std::size_t i = 1; i + 1 < order.size(); ++i) {
                const auto stop = std::min(order.size() - 1, i + lookahead);
                auto best = i;
                for (auto j = i + 1; j < stop; ++j)
                    if (receiver_travel(receivers[order[i - 1]], receivers[order[j]]) <
                        receiver_travel(receivers[order[i - 1]], receivers[order[best]]))
                        best = j;
                std::rotate(order.begin() + i, order.begin() + best, order.begin() + best + 1);
            }
            double previous = 0., proposed = 0.;
            for (std::size_t i = 1; i < order.size(); ++i) {
                previous += receiver_travel(receivers[begin + i - 1], receivers[begin + i]);
                proposed += receiver_travel(receivers[order[i - 1]], receivers[order[i]]);
            }
            if (proposed < previous) {
                if (reordered.empty())
                    for (std::size_t i = 0; i < receivers.size(); ++i) reordered.push_back(i);
                std::copy(order.begin(), order.end(), reordered.begin() + begin);
                interiors.emplace_back(begin + 1, end - 1);
                saved_travel += previous - proposed;
            }
        }
        begin = end;
    }
    if (reordered.empty()) return;
    const auto preserves_credit = [&] {
        double credit = 0.;
        for (const auto index : reordered) credit += receivers[index].credit_mm3;
        return credit >= event.internal_credit_mm3;
    };
    // Export re-sums credit in execution order. A one-ULP deficit would refund
    // the whole event. Try bounded adjacent alternatives within the same free
    // interiors, then keep the original order if none preserves full credit.
    // Neither credit values nor the validation tolerance may be changed.
    if (!preserves_credit()) {
        std::size_t attempts = 0, best = reordered.size();
        double best_delta = saved_travel;
        for (const auto& interior : interiors) {
            for (std::size_t i = interior.first; i + 1 < interior.second && attempts < 64; ++i, ++attempts) {
                const auto edge = [&](std::size_t a, std::size_t b) {
                    return receiver_travel(receivers[reordered[a]], receivers[reordered[b]]);
                };
                const double delta = edge(i - 1, i + 1) + edge(i + 1, i) + edge(i, i + 2) -
                    edge(i - 1, i) - edge(i, i + 1) - edge(i + 1, i + 2);
                if (delta >= best_delta) continue;
                std::swap(reordered[i], reordered[i + 1]);
                const bool feasible = preserves_credit();
                std::swap(reordered[i], reordered[i + 1]);
                if (feasible) { best = i; best_delta = delta; }
            }
        }
        if (best == reordered.size()) return;
        std::swap(reordered[best], reordered[best + 1]);
    }
    std::vector<ReceiverReservation> sorted;
    sorted.reserve(receivers.size());
    for (const auto index : reordered) sorted.emplace_back(std::move(receivers[index]));
    receivers = std::move(sorted);
}

template<class Evaluate>
LayerPlan improve_ordinary_continuity(std::vector<SourceCandidate> candidates, Evaluate evaluate)
{
    const bool has_ordinary = std::any_of(candidates.begin(), candidates.end(), [](const auto& source) {
        return independent_ordinary_path(source.reservation);
    });
    if (!has_ordinary) return evaluate(std::move(candidates), false);
    LayerPlan plan = evaluate(candidates, false);
    for (auto& event : plan.transitions) order_independent_ordinary_paths(event);
    if (ordinary_fragment_cost(plan).second > 1) {
        LayerPlan compact = evaluate(std::move(candidates), true);
        for (auto& event : compact.transitions) order_independent_ordinary_paths(event);
        bool preserves_coverage = compact.transitions.size() == plan.transitions.size();
        for (std::size_t i = 0; preserves_coverage && i < plan.transitions.size(); ++i) {
            const auto& before = plan.transitions[i];
            const auto& after = compact.transitions[i];
            preserves_coverage = (!before.full_internal_coverage() || after.full_internal_coverage()) &&
                after.remaining_credit_mm3() <= before.remaining_credit_mm3() &&
                preserves_other_receivers(before, after) &&
                ordinary_travel_cost(after) <= ordinary_travel_cost(before);
        }
        if (preserves_coverage && ordinary_fragment_cost(compact) < ordinary_fragment_cost(plan))
            plan = std::move(compact);
    }
    return plan;
}

void allocate_sources_provisional(const Print& print, LayerPlan& plan, TransitionPlan& transition,
                      std::vector<SourceCandidate>& candidates, std::size_t incoming_position,
                      std::vector<std::pair<std::size_t, SourceCandidate>>& saved_sources, bool compact_ordinary)
{
    const PrintConfig& config = print.config();
    QualificationAudit& audit = plan.qualification_audit;
    if (!compatible_materials(config, transition.old_filament_id, transition.new_filament_id)) {
        audit.record(QualificationReason::TransitionMaterial);
        return;
    }
    if (config.filament_flow_ratio.values.empty()) {
        audit.record(QualificationReason::TransitionFlow);
        return;
    }
    const double filament_flow = config.filament_flow_ratio.get_at(transition.new_filament_id);
    if (!positive_finite(filament_flow)) {
        audit.record(QualificationReason::TransitionFlow);
        return;
    }
    const double diameter = config.filament_diameter.get_at(transition.new_filament_id);
    const double incoming_area = 0.25 * PI * diameter * diameter;
    if (!positive_finite(diameter) || !positive_finite(incoming_area)) {
        audit.record(QualificationReason::TransitionFlow);
        return;
    }
    // Prediction and export share qualification and allocation. Support keeps
    // native group selection and its structural/tool windows. Only the model
    // stage assigns regional quotas, then consumes original paths in order.
    for (unsigned priority = 0; priority != 3; ++priority) {
        if (transition.remaining_credit_mm3() <= 0.) {
            return;
        }
        std::vector<WholeGroupCandidate> eligible;
        std::set<ReceiverKey> eligible_keys;
        std::vector<double> effective_volumes(candidates.size(), 0.);
        std::vector<double> available_credits(candidates.size(), 0.);
        std::vector<std::vector<double>> member_credits(candidates.size());
        eligible.reserve(candidates.size());
        for (std::size_t index = 0; index < candidates.size(); ++index) {
            const SourceCandidate& source = candidates[index];
            if (!positive_finite(source.geometric_mm3)) continue;
            const ReceiverKind kind = source.reservation.kind;
            const unsigned source_priority = kind == ReceiverKind::Skeleton ? 2 :
                (source.reservation.support_source == SupportReceiverSource::Ordinary ||
                 source.reservation.support_source == SupportReceiverSource::OrdinaryShellProgram) ? 0 : 1;
            if (source_priority != priority)
                continue;
            if (incoming_position < source.earliest_tool_position) {
                audit.record(QualificationReason::TreePredecessorToolOrder);
                continue;
            }
            if (incoming_position > source.latest_tool_position) {
                audit.record(source.tree_protection ?
                    (source.tree_protection->region_scoped ? QualificationReason::TreeRegionProtectionWindow :
                                                             QualificationReason::TreeGlobalProtectionWindow) :
                    QualificationReason::CandidateToolWindow);
                continue;
            }
            if (!compatible_materials(config, source.reservation.original_extruder, transition.new_filament_id)) {
                audit.record(QualificationReason::CandidateMaterial);
                continue;
            }
            if (kind == ReceiverKind::SupportBody && source.reservation.object->config().support_interface_not_for_body.value &&
                source.reservation.object->config().support_interface_filament.value != 0 &&
                (source.original_interface_extruder == std::numeric_limits<unsigned int>::max() ||
                 source.original_interface_extruder == transition.new_filament_id)) {
                audit.record(QualificationReason::CandidateInterfaceMaterial);
                continue;
            }
            const double effective_volume = source.geometric_mm3 * source.print_flow_ratio * filament_flow;
            double available_credit = 0.;
            if (is_support_program_source(source.reservation.support_source)) {
                // Combining roots must not erase per-leaf seam/E uncertainty.
                if (source.support_member_metrics.size() != source.reservation.support_members.size())
                    continue;
                member_credits[index].resize(source.support_member_metrics.size(), 0.);
                for (std::size_t member = 0; member < source.support_member_metrics.size(); ++member) {
                    const auto& metrics = source.support_member_metrics[member];
                    const double member_credit = receiver_available_credit_after_clipping_mm3(
                        metrics.nominal_mm3 * source.print_flow_ratio * filament_flow,
                        (metrics.seam_clip_loss_mm3 + metrics.xy_rounding_loss_mm3) * source.print_flow_ratio * filament_flow,
                        metrics.e_quantization_steps, incoming_area);
                    // Structural tails still need real positive output. They
                    // cannot clean the material that their own printing needs.
                    if (!positive_finite(member_credit)) {
                        available_credit = 0.;
                        break;
                    }
                    member_credits[index][member] = member_credit;
                    available_credit += member_credits[index][member];
                }
            } else {
                available_credit = receiver_available_credit_mm3(
                    std::max(0., effective_volume - source.xy_rounding_loss_mm3 * source.print_flow_ratio * filament_flow), source.e_quantization_steps, incoming_area);
            }
            if (source.model_planning_guard == DensityModelCreditGuard::OneAdditionalSerializationBound) {
                // A growth search must not sit exactly on its simulated formal
                // credit boundary. Reserve ONE additional, already quantified
                // per-leaf E5 allowance on virtual skeleton capacity. Apply it
                // after flow, using physical incoming area, exactly as the real
                // bound above; do not inflate steps, nominal volume or demand.
                // This is search headroom, not a proof of all reconstruction
                // errors. Final real paths still use only the original bound.
                available_credit = kind == ReceiverKind::Skeleton && source.reservation.entity == nullptr ?
                    receiver_available_credit_mm3(available_credit,
                        source.e_quantization_steps, incoming_area) : 0.;
            }
            if (!positive_finite(effective_volume) || !positive_finite(available_credit)) {
                audit.record(QualificationReason::CandidateVolume);
                continue;
            }
            bool reserved = plan.is_reserved(source.reservation.key());
            for (const auto& member : source.reservation.support_members) {
                ReceiverKey member_key = source.reservation.key();
                member_key.source_entity_index = member.root_index;
                reserved = reserved || plan.is_reserved(member_key);
            }
            if (reserved || !eligible_keys.insert(source.reservation.key()).second) {
                audit.record(QualificationReason::CandidateAlreadyReserved);
                continue;
            }
            effective_volumes[index] = effective_volume;
            available_credits[index] = available_credit;
            // Cover Q with conservative credit, while retaining the full native
            // print volume in the recipe. The same adjustment is used for real
            // roots and forecast groups; export must not subtract it twice.
            eligible.push_back({available_credit, index, source.earliest_tool_position, source.latest_tool_position});
        }
        std::vector<double> model_quotas;
        std::vector<std::size_t> selected_indices;
        if (priority == 2) {
            model_quotas = model_source_quotas(candidates, eligible, transition.remaining_credit_mm3());
            for (const auto& source : eligible)
                if (model_quotas[source.stable_index] > 0.) selected_indices.push_back(source.stable_index);
        } else if (compact_ordinary && priority == 0 &&
                   std::all_of(eligible.begin(), eligible.end(), [&](const auto& group) {
                       return independent_ordinary_path(candidates[group.stable_index].reservation);
                   })) {
            selected_indices = compact_ordinary_selection(eligible, candidates, transition.remaining_credit_mm3(), incoming_position);
        } else {
            selected_indices = select_receiver_groups_for_event(eligible,
                transition.remaining_credit_mm3(), incoming_position).indices;
        }
        auto unique_indices = selected_indices;
        std::sort(unique_indices.begin(), unique_indices.end());
        if (std::adjacent_find(unique_indices.begin(), unique_indices.end()) != unique_indices.end())
            throw std::logic_error("Flushing receiver selection duplicated a whole source group.");
        for (const std::size_t index : selected_indices) {
            if (transition.remaining_credit_mm3() <= 0.)
                return;
            if (index >= candidates.size() || !positive_finite(effective_volumes[index]))
                throw std::logic_error("Flushing receiver selection returned an unqualified source group.");
            SourceCandidate& source = candidates[index];
            // Copy potentially large tree protection recipes only for selected
            // sources. Their full predecessor/guard identities survive unchanged.
            ReceiverReservation reservation = source.reservation;
            if (source.tree_protection)
                reservation.tree_protection_window = *source.tree_protection;
            reservation.expected_print_mm3 = effective_volumes[index];
            double consumed_geometry = source.geometric_mm3;
            double consumed_end = reservation.entity ? receiver_motion_volume(*reservation.entity) :
                reservation.source_begin_mm3 + consumed_geometry;
            double selected_credit = available_credits[index];
            const double flow = source.print_flow_ratio * filament_flow;
            const double desired_credit = priority == 2 ?
                std::min(transition.remaining_credit_mm3(), model_quotas[index]) : transition.remaining_credit_mm3();
            if (is_support_program_source(reservation.support_source)) {
                std::size_t count = 0;
                double credit = 0.;
                while (count < member_credits[index].size() &&
                    (reservation.support_source == SupportReceiverSource::OrganicShellProgram ||
                     credit < transition.remaining_credit_mm3()))
                    credit += member_credits[index][count++];
                reservation.support_members.resize(count);
                reservation.expected_print_mm3 = 0.;
                consumed_geometry = 0.;
                for (std::size_t i = 0; i < count; ++i) {
                    consumed_geometry += source.support_member_metrics[i].nominal_mm3;
                    reservation.expected_print_mm3 += source.support_member_metrics[i].nominal_mm3 * flow;
                }
                selected_credit = credit;
            } else if (reservation.ordinary_partial) {
                // Qualified spans stay atomic: allocation cannot introduce a new
                // start closer to an uncovered boundary or reuse its unused credit.
                consumed_end = reservation.source_end_mm3;
            } else if (selected_credit > desired_credit || reservation.fragment_id != 0) {
                // Charge the complete source's E uncertainty to each proposed
                // part. Real parts are remeasured below; the metric-only oracle
                // therefore remains conservative even at a new split endpoint.
                const double allowance = (double(source.e_quantization_steps) *
                    (source.model_planning_guard == DensityModelCreditGuard::OneAdditionalSerializationBound ? 2. : 1.) + 4.) * 1e-5 * incoming_area;
                const double wanted = (desired_credit + allowance + 1e-8) / flow;
                const double begin = reservation.source_begin_mm3;
                const double end = reservation.entity ? receiver_source_interval_end(*reservation.entity, begin,
                    wanted, reservation.kind == ReceiverKind::Skeleton) : begin + std::min(wanted, source.geometric_mm3);
                consumed_end = end;
                consumed_geometry = end - begin;
                if (reservation.entity && (begin > 0. || end < receiver_motion_volume(*reservation.entity))) {
                    reservation.output = receiver_source_interval(*reservation.entity, begin, end);
                    if (!reservation.output) continue;
                    reservation.source_fingerprint = support_receiver_entity_fingerprint(*reservation.entity);
                    reservation.output_fingerprint = support_receiver_entity_fingerprint(*reservation.output);
                    if (!reservation.source_fingerprint || !reservation.output_fingerprint) continue;
                    reservation.source_end_mm3 = end;
                    reservation.expected_print_mm3 = receiver_motion_volume(*reservation.output) * flow;
                    std::size_t steps = 0;
                    if (!group_e_quantization_steps(*reservation.output, steps)) continue;
                    selected_credit = receiver_available_credit_mm3(reservation.expected_print_mm3 - receiver_motion_rounding_loss(*reservation.output) * flow, steps, incoming_area);
                } else if (!reservation.entity) {
                    reservation.expected_print_mm3 = consumed_geometry * flow;
                    selected_credit = receiver_available_credit_mm3(reservation.expected_print_mm3,
                        source.e_quantization_steps, incoming_area);
                    if (source.model_planning_guard == DensityModelCreditGuard::OneAdditionalSerializationBound)
                        selected_credit = receiver_available_credit_mm3(selected_credit, source.e_quantization_steps, incoming_area);
                }
            }
            for (std::size_t member_index = 0; member_index < reservation.support_members.size(); ++member_index) {
                auto& member = reservation.support_members[member_index];
                const auto& metrics = source.support_member_metrics[member_index];
                member.expected_print_mm3 = metrics.nominal_mm3 * source.print_flow_ratio * filament_flow;
                member.available_credit_mm3 = member_credits[index][member_index];
            }
            if (priority == 2) {
                // Regional subtraction and source-order ledger addition round
                // differently. Permit only their arithmetic error at the quota
                // cap, never unproved physical credit or extra geometry. This
                // lets measured split headroom close Q without hiding a real
                // shortage or spending another region's material allocation.
                const double arithmetic_bound = 8. * std::numeric_limits<double>::epsilon() *
                    std::max(1., transition.required_mm3) *
                    (double(eligible.size()) + double(transition.receivers.size()) + 1.);
                selected_credit = std::min(selected_credit, desired_credit + arithmetic_bound);
            }
            // A sub-output-resolution fragment may have positive E but no
            // provable XY deposition. Leave it native and keep the demand external.
            if (!positive_finite(selected_credit)) continue;
            const ReceiverKey selected_key = reservation.key();
            const std::size_t members_used = reservation.support_members.size();
            saved_sources.emplace_back(index, source);
            if (!plan.reserve(transition, std::move(reservation), selected_credit))
                throw std::logic_error("Flushing receiver selection lost qualified fragment ownership.");
            source.last_transition = plan.transitions.size() - 1;
            source.last_receiver = transition.receivers.size() - 1;
            source.geometric_mm3 = source.reservation.support_source == SupportReceiverSource::OrganicShellProgram ? 0. :
                std::max(0., source.geometric_mm3 - consumed_geometry);
            if (members_used != 0) {
                source.reservation.support_member_begin += members_used;
                source.reservation.support_members.erase(source.reservation.support_members.begin(),
                    source.reservation.support_members.begin() + members_used);
                source.support_member_metrics.erase(source.support_member_metrics.begin(),
                    source.support_member_metrics.begin() + members_used);
                source.reservation.previous_part = std::make_shared<ReceiverKey>(selected_key);
                if (!source.reservation.support_members.empty()) {
                    source.reservation.source_entity_index = source.reservation.support_members.front().root_index;
                    source.reservation.entity = source.reservation.support_members.front().entity;
                }
            } else if (source.reservation.ordinary_partial) {
                source.geometric_mm3 = 0.;
            } else {
                // Preserve the exact selected endpoint. Re-adding (end-begin)
                // can round below end and manufacture an unprintable suffix.
                source.reservation.source_begin_mm3 = consumed_end;
                if (source.reservation.entity)
                    source.geometric_mm3 = std::max(0., receiver_motion_volume(*source.reservation.entity) - source.reservation.source_begin_mm3);
                ++source.reservation.fragment_id;
            }
        }
    }
}

void allocate_sources(const Print& print, LayerPlan& plan, TransitionPlan& transition,
                      std::vector<SourceCandidate>& candidates, std::size_t incoming_position,
                      TransitionPlan* incomplete_evidence, bool compact_ordinary)
{
    // Save only selected sources. Failed events must return fragment endpoints,
    // member ownership and predecessor links before a later event can use them.
    std::vector<std::pair<std::size_t, SourceCandidate>> saved_sources;
    allocate_sources_provisional(print, plan, transition, candidates, incoming_position, saved_sources, compact_ordinary);
    if (!transition.full_internal_coverage()) {
        // Forecasts retain the measured deficit, but never ownership. A later
        // reachable event must see the same refunded sources as the final plan.
        if (incomplete_evidence != nullptr) *incomplete_evidence = transition;
        plan.release(transition);
        for (auto it = saved_sources.rbegin(); it != saved_sources.rend(); ++it)
            candidates[it->first] = std::move(it->second);
    }
}

// Complete structural tails must remain after every earlier program part,
// even when their native tool's normal slot occurred before the last receiver.
void finish_source_partitions(const Print& print, LayerPlan& plan, const std::vector<SourceCandidate>& candidates)
{
    std::map<ReceiverKey, std::vector<const ReceiverReservation*>> partial_roots;
    for (const auto& event : plan.transitions)
        for (const auto& receiver : event.receivers)
            if (receiver.ordinary_partial) {
                auto key = receiver.key(); key.fragment_id = 0;
                partial_roots[key].push_back(&receiver);
            }
    for (auto& entry : partial_roots) {
        auto& parts = entry.second;
        std::sort(parts.begin(), parts.end(), [](const auto* a, const auto* b) { return a->source_begin_mm3 < b->source_begin_mm3; });
        std::size_t id = 0;
        for (const auto* part : parts) id = std::max(id, part->fragment_id);
        double position = 0.;
        const auto append = [&](double begin, double end) {
            if (end <= begin) return;
            auto remainder = *parts.front();
            remainder.fragment_id = ++id;
            remainder.source_begin_mm3 = begin; remainder.source_end_mm3 = end;
            remainder.credit_mm3 = 0.; remainder.expected_print_mm3 = 0.;
            remainder.output = receiver_source_interval(*remainder.entity, begin, end, true);
            if (!remainder.output) throw std::logic_error("A partial support source lost its complement.");
            remainder.output_fingerprint = support_receiver_entity_fingerprint(*remainder.output);
            plan.remainders.push_back(std::move(remainder));
        };
        for (const auto* part : parts) {
            append(position, part->source_begin_mm3);
            position = part->source_end_mm3;
        }
        append(position, receiver_motion_volume(*parts.front()->entity));
    }
    for (const auto& source : candidates) {
        if (source.last_transition == std::numeric_limits<std::size_t>::max() || source.geometric_mm3 <= 0.) continue;
        const auto& last_event = plan.transitions[source.last_transition];
        const auto& last = last_event.receivers[source.last_receiver];
        if (is_support_program_source(source.reservation.support_source)) {
            auto tail = source.reservation.support_members;
            const double flow = source.print_flow_ratio * print.config().filament_flow_ratio.get_at(last_event.new_filament_id);
            const double diameter = print.config().filament_diameter.get_at(last_event.new_filament_id);
            const double area = PI * diameter * diameter * .25;
            for (std::size_t i = 0; i < tail.size(); ++i) {
                const auto& metrics = source.support_member_metrics[i];
                tail[i].expected_print_mm3 = metrics.nominal_mm3 * flow;
                tail[i].available_credit_mm3 = receiver_available_credit_after_clipping_mm3(
                    tail[i].expected_print_mm3, (metrics.seam_clip_loss_mm3 + metrics.xy_rounding_loss_mm3) * flow, metrics.e_quantization_steps, area);
                tail[i].credit_mm3 = 0.;
            }
            if (!plan.append_program_tail(last.key(), tail))
                throw std::logic_error("A native support tail lost its original ordered ownership.");
        } else if (source.reservation.entity && last.output) {
            auto remainder = source.reservation;
            remainder.source_end_mm3 = receiver_motion_volume(*remainder.entity);
            remainder.output = receiver_source_interval(*remainder.entity, remainder.source_begin_mm3, remainder.source_end_mm3);
            if (!remainder.output) {
                std::ostringstream detail;
                detail.precision(17);
                detail << "A source partition lost its native remainder: z=" << plan.transitions.front().print_z
                       << " object=" << remainder.object_id << " region=" << remainder.region_id
                       << " source=" << remainder.source_entity_index << " begin=" << remainder.source_begin_mm3
                       << " end=" << remainder.source_end_mm3 << " remaining=" << source.geometric_mm3;
                throw std::logic_error(detail.str());
            }
            remainder.source_fingerprint = support_receiver_entity_fingerprint(*remainder.entity);
            remainder.output_fingerprint = support_receiver_entity_fingerprint(*remainder.output);
            remainder.credit_mm3 = 0.;
            plan.remainders.push_back(std::move(remainder));
        }
    }
}

} // namespace

bool full_height_receiver_window(const LayerTools& tools, unsigned int incoming_tool)
{
    const auto incoming = tool_position(tools, incoming_tool);
    if (incoming == no_position) return false;
    for (unsigned int tool : tools.extruders)
        if ((tools.num_physical != 0 && tool >= tools.num_physical) ||
            std::count(tools.extruders.begin(), tools.extruders.end(), tool) != 1)
            return false;
    for (unsigned int slot : tools.raw_mixed_filament_ids_0based) {
        if (tools.mixed_group_by_slot(slot) != nullptr) continue;
        const auto resolved = tools.resolve_mixed_slot(slot);
        if (tools.num_physical == 0 || resolved >= tools.num_physical || !tools.has_extruder(resolved))
            return false;
    }
    std::set<unsigned int> slots;
    for (const auto& group : tools.mixed_sub_layer_groups) {
        if (tools.num_physical == 0 || group.mixed_slot_0based < tools.num_physical ||
            !slots.insert(group.mixed_slot_0based).second || group.components_0based.empty() ||
            group.components_0based.size() != group.sub_heights.size())
            return false;
        double total_height = 0.;
        std::size_t previous = no_position;
        for (std::size_t i = 0; i < group.components_0based.size(); ++i) {
            const auto component = group.components_0based[i];
            const auto position = tool_position(tools, component);
            if (component >= tools.num_physical || position == no_position ||
                (i != 0 && position <= previous) || !positive_finite(group.sub_heights[i]))
                return false;
            // Receivers run before the incoming tool's sublayers. Even a
            // different mixed region can lower Z later: check every group.
            if (i + 1 < group.components_0based.size() && position >= incoming)
                return false;
            previous = position;
            total_height += group.sub_heights[i];
        }
        if (!positive_finite(tools.layer_height) || !std::isfinite(total_height) ||
            std::abs(total_height - tools.layer_height) > EPSILON)
            return false;
    }
    return true;
}

bool model_receiver_is_full_height(const LayerTools& tools, const LayerRegion& region)
{
    const auto original = tools.sparse_infill_filament(region);
    return tools.mixed_group_by_slot(original) == nullptr && tools.has_extruder(original) &&
        (tools.num_physical == 0 || original < tools.num_physical);
}

SupportTools original_support_tools(const PrintConfig& config, const PrintObject& object, const LayerTools& tools)
{
    return resolve_original_support_tools(config, object, tools);
}

namespace {
bool validate_base_support_reservation(const Print& print, const LayerTools& tools,
                                      const ReceiverReservation& receiver,
                                      unsigned int incoming_tool, bool organic)
{
    // This is the shared static recipe contract for preflight, template entry
    // and actual program emission. Live withholding/output receipts remain
    // export-local. In particular, a valid native program does not grant a later
    // tool permission to pass its sealed interface dependency deadline.
    if (receiver.kind != ReceiverKind::SupportBody ||
        receiver.support_source != (organic ? SupportReceiverSource::OrganicShellProgram : SupportReceiverSource::OrdinaryShellProgram) ||
        receiver.object == nullptr || receiver.support_layer == nullptr || receiver.entity == nullptr ||
        receiver.source_layer != receiver.support_layer || receiver.source_generation == 0 ||
        receiver.support_program_fingerprint == 0 || receiver.support_members.empty() ||
        receiver.object_id >= print.objects().size() || print.objects()[receiver.object_id] != receiver.object ||
        receiver.instance_id >= receiver.object->instances().size() || receiver.region != nullptr ||
        receiver.source_layer_id != receiver.support_layer->id() ||
        !receiver.tree_predecessors.empty() || !receiver.tree_protection_window.roots.empty() ||
        receiver.tree_protection_window.source_generation != 0 ||
        receiver.tree_protection_window.geometry_fingerprint != 0 ||
        !std::isfinite(tools.print_z) || tools.extruders.empty() || !event_may_receive(true, tools) ||
        !automatic_no_wipe_tower_mode_enabled(print) || receiver.object->zaa_slice_decision().is_supported())
        return false;
    const PrintObject& object = *receiver.object;
    const SupportLayer& layer = *receiver.support_layer;
    const auto& object_config = object.config();
    if (!no_tower_receiver_selection(print.config(), object_config).support)
        return false;
    const bool valid_style = organic ?
        (is_tree(object_config.support_type.value) && SupportParameters::resolve_style(object) == smsTreeOrganic) :
        ((object_config.support_type.value == stNormal || object_config.support_type.value == stNormalAuto) &&
         (object_config.support_style.value == smsDefault || object_config.support_style.value == smsGrid ||
          object_config.support_style.value == smsSnug));
    if (object_config.support_filament.value != 0 ||
        !valid_style || layer.support_type != stInnerNormal || layer.id() == 0 ||
        !std::isfinite(layer.print_z) || std::abs(layer.print_z - tools.print_z) > EPSILON ||
        object.get_layer_at_printz(tools.print_z, EPSILON) == nullptr)
        return false;
    bool source_found = false;
    std::size_t source_index = 0;
    for (const SupportLayer* source : object.support_layers()) {
        if (source == &layer) {
            source_found = source_index != 0;
            break;
        }
        ++source_index;
    }
    if (!source_found || (organic && !organic_exclusion_window_clear(object, layer)) ||
        !(organic ? validate_organic_support_program(object, layer, receiver.support_program_id,
            receiver.source_generation, receiver.support_program_fingerprint) :
        validate_ordinary_support_program(object, layer, receiver.support_program_id,
            receiver.source_generation, receiver.support_program_fingerprint)))
        return false;
    const NativeSupportProgram* program = organic ? organic_support_program(layer, receiver.support_program_id,
        receiver.source_generation) : ordinary_support_program(layer, receiver.support_program_id, receiver.source_generation);
    if (program == nullptr || program->producer != (organic ? NativeSupportProducer::OrganicTreeBase : NativeSupportProducer::OrdinaryBase) ||
        (organic && (receiver.support_member_begin != 0 || receiver.support_members.size() != program->members.size())) ||
        receiver.support_member_begin >= program->members.size() ||
        receiver.support_members.size() > program->members.size() - receiver.support_member_begin ||
        receiver.source_entity_index != program->members[receiver.support_member_begin].root_index ||
        receiver.entity != program->members[receiver.support_member_begin].entity || print.config().filament_soluble.values.empty() ||
        print.config().filament_flow_ratio.values.empty() || print.config().nozzle_diameter.values.empty())
        return false;
    if (std::any_of(program->members.begin(), program->members.end(), [&](const auto& member) {
            return !member.entity || !support_receiver_above_raft(*member.entity, layer, object);
        })) return false;
    const SupportTools original = original_support_tools(print.config(), object, tools);
    const std::size_t incoming_position = tool_position(tools, incoming_tool);
    const auto* dependencies = receiver.support_dependency_generation ?
        (organic ? organic_support_dependencies(object, layer, receiver.support_dependency_generation) :
                   ordinary_support_dependencies(object, layer, receiver.support_dependency_generation)) : nullptr;
    if (receiver.support_dependency_generation && !dependencies) return false;
    const BodyWindow window = support_program_window(dependencies,
        support_component_windows(layer, tools, original, dependencies), *program);
    if (receiver.original_extruder != original.body || !tools.has_extruder(original.body) ||
        incoming_position == no_position || !window.valid || incoming_position > window.last ||
        !compatible_materials(print.config(), original.body, incoming_tool) ||
        (object_config.support_interface_not_for_body.value && object_config.support_interface_filament.value != 0 &&
         original.interface_tool == incoming_tool) ||
        (object_config.ironing_support_layer.value && !object_config.support_interface_not_for_body.value &&
         original.body != original.interface_tool))
        return false;
    const double print_flow = print.default_region_config().print_flow_ratio.value;
    const double filament_flow = print.config().filament_flow_ratio.get_at(incoming_tool);
    const double diameter = print.config().filament_diameter.get_at(incoming_tool);
    const double area = 0.25 * PI * diameter * diameter;
    const double seam_gap = print.default_region_config().seam_gap.get_abs_value(
        print.config().nozzle_diameter.get_at(0));
    if (!positive_finite(print_flow) || !positive_finite(filament_flow) || !positive_finite(diameter) ||
        !positive_finite(area) || !std::isfinite(seam_gap) || seam_gap < 0.)
        return false;
    const auto same_volume = [](double a, double c) {
        return std::isfinite(a) && std::isfinite(c) &&
            std::abs(a - c) <= 1e-7 * std::max(1., std::max(std::abs(a), std::abs(c)));
    };
    double expected_sum = 0.;
    double credit_sum = 0.;
    std::size_t previous = no_position;
    for (std::size_t index = 0; index < receiver.support_members.size(); ++index) {
        const auto& frozen = program->members[receiver.support_member_begin + index];
        const auto& member = receiver.support_members[index];
        if (member.root_index != frozen.root_index || member.entity != frozen.entity || member.entity == nullptr ||
            member.geometry_fingerprint != frozen.geometry_fingerprint || member.geometry_fingerprint == 0 ||
            member.root_index >= layer.support_fills.size() ||
            layer.support_fills.entities[member.root_index] != member.entity ||
            frozen.source != (organic ? SupportFlushPathSource::OrganicContour : SupportFlushPathSource::BodyShell) ||
            layer.support_fills.support_flush_source(member.root_index) != frozen.source || member.is_wall ||
            (previous != no_position && member.root_index <= previous) ||
            !positive_finite(member.expected_print_mm3) || !positive_finite(member.available_credit_mm3) ||
            !std::isfinite(member.credit_mm3) || member.credit_mm3 < 0. ||
            member.credit_mm3 > member.available_credit_mm3)
            return false;
        previous = member.root_index;
        ReceiverRootMetrics metrics;
        if (!measure_receiver_root(*member.entity, seam_gap, metrics))
            return false;
        const double expected = metrics.nominal_mm3 * print_flow * filament_flow;
        const double available = receiver_available_credit_after_clipping_mm3(expected,
            (metrics.seam_clip_loss_mm3 + metrics.xy_rounding_loss_mm3) * print_flow * filament_flow, metrics.e_quantization_steps, area);
        if (!positive_finite(available) || !same_volume(expected, member.expected_print_mm3) ||
            member.available_credit_mm3 > available + 1e-7 * std::max(1., available))
            return false;
        expected_sum += member.expected_print_mm3;
        credit_sum += member.credit_mm3;
    }
    return positive_finite(receiver.credit_mm3) && same_volume(expected_sum, receiver.expected_print_mm3) &&
        same_volume(credit_sum, receiver.credit_mm3);
}

} // namespace

namespace {
// The caller already validates the source stack for this read-only scope.
bool ordinary_window_matches(const LayerTools& tools, const SupportTools& original,
    const ReceiverReservation& receiver, unsigned incoming_tool,
    const NativeSupportDependencies* dependencies, const std::vector<BodyWindow>& windows)
{
    if (receiver.kind != ReceiverKind::SupportBody || receiver.support_source != SupportReceiverSource::Ordinary ||
        !receiver.object || !receiver.support_layer || !receiver.entity || receiver.source_layer != receiver.support_layer ||
        receiver.source_entity_index >= receiver.support_layer->support_fills.size() ||
        receiver.support_layer->support_fills.entities[receiver.source_entity_index] != receiver.entity ||
        (receiver.support_dependency_generation &&
            (!dependencies || dependencies->generation != receiver.support_dependency_generation))) return false;
    if (!support_receiver_above_raft(*receiver.entity, *receiver.support_layer, *receiver.object)) return false;
    const auto position = tool_position(tools, incoming_tool);
    const auto window = support_root_window(dependencies, windows, receiver.source_entity_index);
    return receiver.original_extruder == original.body && position != no_position && window.valid && position <= window.last;
}
} // namespace

bool validate_ordinary_support_window(const Print& print, const LayerTools& tools,
    const ReceiverReservation& receiver, unsigned int incoming_tool)
{
    if (!receiver.object || !receiver.support_layer || tools.extruders.empty()) return false;
    const auto original = original_support_tools(print.config(), *receiver.object, tools);
    const auto* dependencies = receiver.support_dependency_generation ?
        ordinary_support_dependencies(*receiver.object, *receiver.support_layer, receiver.support_dependency_generation) : nullptr;
    return ordinary_window_matches(tools, original, receiver, incoming_tool, dependencies,
        support_component_windows(*receiver.support_layer, tools, original, dependencies));
}

bool validate_ordinary_support_windows(const Print& print, const LayerTools& tools, const LayerPlan& plan)
{
    // Called after partition ownership validation, before any normal slot is
    // withheld. This scope is read-only; never reuse it across export events.
    struct CheckedWindows {
        const NativeSupportDependencies* dependencies = nullptr;
        std::vector<BodyWindow> windows;
    };
    using Key = std::tuple<const PrintObject*, const SupportLayer*, std::uint64_t>;
    std::map<Key, CheckedWindows> checked;
    for (const auto& transition : plan.transitions)
        for (const auto& receiver : transition.receivers) {
            if (receiver.kind != ReceiverKind::SupportBody || receiver.support_source != SupportReceiverSource::Ordinary) continue;
            if (!receiver.object || !receiver.support_layer || tools.extruders.empty()) return false;
            const auto original = original_support_tools(print.config(), *receiver.object, tools);
            const auto inserted = checked.emplace(Key{receiver.object, receiver.support_layer, receiver.support_dependency_generation}, CheckedWindows{});
            auto& proof = inserted.first->second;
            if (inserted.second) {
                if (receiver.support_dependency_generation)
                    proof.dependencies = ordinary_support_dependencies(*receiver.object, *receiver.support_layer,
                        receiver.support_dependency_generation);
                proof.windows = support_component_windows(*receiver.support_layer, tools, original, proof.dependencies);
            }
            if (!ordinary_window_matches(tools, original, receiver, transition.new_filament_id, proof.dependencies, proof.windows)) return false;
        }
    return true;
}

bool validate_ordinary_support_reservation(const Print& print, const LayerTools& tools,
                                           const ReceiverReservation& receiver,
                                           unsigned int incoming_tool)
{
    return validate_base_support_reservation(print, tools, receiver, incoming_tool, false);
}

bool validate_organic_support_reservation(const Print& print, const LayerTools& tools,
                                         const ReceiverReservation& receiver,
                                         unsigned int incoming_tool)
{
    return validate_base_support_reservation(print, tools, receiver, incoming_tool, true);
}

bool validate_tree_protection_reservation(const Print& print, const LayerTools& tools,
                                           const ReceiverReservation& receiver,
                                           unsigned int incoming_tool,
                                           bool metadata_already_validated)
{
    // This contract proves immutable source identity and tool bounds only.
    // Completion/Started receipts remain export-local and instance-specific.
    const bool program_source = receiver.support_source == SupportReceiverSource::TreeProgram;
    if (receiver.kind != ReceiverKind::SupportBody ||
        (!program_source && receiver.support_source != SupportReceiverSource::TreeInterior) ||
        receiver.object == nullptr || receiver.support_layer == nullptr ||
        receiver.source_layer != receiver.support_layer || receiver.entity == nullptr ||
        receiver.source_generation == 0 || tools.extruders.empty() ||
        !automatic_no_wipe_tower_mode_enabled(print) ||
        receiver.object->config().support_filament.value != 0 ||
        !std::isfinite(receiver.support_layer->print_z) || !std::isfinite(tools.print_z) ||
        std::abs(receiver.support_layer->print_z - tools.print_z) > EPSILON)
        return false;
    const auto& layer = *receiver.support_layer;
    // An export may hold a borrow from an earlier source generation. Check
    // current ownership before the raft predicate reads any entity geometry.
    if (receiver.source_entity_index >= layer.support_fills.size() ||
        layer.support_fills.entities[receiver.source_entity_index] != receiver.entity) return false;
    if (!support_receiver_above_raft(*receiver.entity, layer, *receiver.object)) return false;
    if (!metadata_already_validated && !validate_tree_protection_metadata(layer, receiver.source_generation))
        return false;
    if (!layer.tree_receiver_metadata) return false;
    const auto& recipe = receiver.tree_protection_window;
    const TreeReceiverProtectionProof* expected = nullptr;
    const auto& fills = layer.support_fills;
    if (program_source) {
        if (!validate_tree_receiver_program(*receiver.object, layer, receiver.support_program_id,
                receiver.source_generation, receiver.support_program_fingerprint, true))
            return false;
        const auto* program = tree_receiver_program(layer, receiver.support_program_id, receiver.source_generation);
        if (program == nullptr || program->members.empty() ||
            receiver.support_member_begin >= program->members.size() ||
            receiver.support_members.size() > program->members.size() - receiver.support_member_begin ||
            receiver.tree_predecessors.size() != program->external_predecessors.size())
            return false;
        for (std::size_t i = 0; i < receiver.support_members.size(); ++i) {
            const auto& member = receiver.support_members[i];
            const auto& frozen = program->members[receiver.support_member_begin + i];
            if (member.root_index != frozen.root_index || member.entity != frozen.entity ||
                member.geometry_fingerprint != frozen.geometry_fingerprint ||
                member.root_index >= fills.size() || fills.entities[member.root_index] != member.entity ||
                fills.support_flush_source(member.root_index) != frozen.source ||
                member.is_wall != (frozen.source == SupportFlushPathSource::TreeBranchShell) ||
                !positive_finite(member.expected_print_mm3) ||
                !std::isfinite(member.available_credit_mm3) || member.available_credit_mm3 < 0. ||
                member.available_credit_mm3 > member.expected_print_mm3 ||
                !std::isfinite(member.credit_mm3) || member.credit_mm3 < 0. ||
                member.credit_mm3 > member.available_credit_mm3)
                return false;
        }
        if (receiver.source_entity_index != program->members[receiver.support_member_begin].root_index ||
            receiver.entity != program->members[receiver.support_member_begin].entity)
            return false;
        for (std::size_t i = 0; i < program->external_predecessors.size(); ++i) {
            const auto& predecessor = receiver.tree_predecessors[i];
            const auto& frozen = program->external_predecessors[i];
            if (predecessor.root_index != frozen.root_index ||
                predecessor.geometry_fingerprint != frozen.geometry_fingerprint ||
                predecessor.source_generation != receiver.source_generation ||
                predecessor.root_index >= fills.size() || predecessor.entity == nullptr ||
                fills.entities[predecessor.root_index] != predecessor.entity ||
                std::any_of(receiver.support_members.begin(), receiver.support_members.end(),
                    [&](const SupportProgramMemberReservation& member) { return member.root_index == predecessor.root_index; }))
                return false;
        }
        expected = program->protection;
    } else {
        if (!receiver.support_members.empty() ||
            !validate_tree_receiver_protection(layer, receiver.source_entity_index, receiver.source_generation,
                                              recipe.geometry_fingerprint, true))
            return false;
        expected = tree_receiver_protection(layer, receiver.source_entity_index, receiver.source_generation);
        if (receiver.source_entity_index >= fills.size() || fills.entities[receiver.source_entity_index] != receiver.entity ||
            fills.support_flush_source(receiver.source_entity_index) != SupportFlushPathSource::TreeBodyInfill)
            return false;
    }
    if (recipe.source_generation != receiver.source_generation || recipe.geometry_fingerprint == 0 ||
        expected == nullptr || recipe.geometry_fingerprint != expected->geometry_fingerprint ||
        recipe.region_index != expected->region_index || recipe.component_id != expected->component_id ||
        recipe.region_scoped != expected->region_scoped || recipe.roots.size() != expected->roots.size() ||
        print.config().filament_soluble.values.empty())
        return false;
    const SupportTools original = original_support_tools(print.config(), *receiver.object, tools);
    const std::size_t incoming_position = tool_position(tools, incoming_tool);
    const std::size_t body_position = tool_position(tools, original.body);
    const bool organic = SupportParameters::resolve_style(*receiver.object) == smsTreeOrganic;
    if (layer.tree_receiver_metadata->resolved_style == smsTreeOrganic) return false;
    if (incoming_position == no_position || body_position == no_position ||
        receiver.original_extruder != original.body ||
        (!receiver.tree_predecessors.empty() && incoming_position <= body_position) ||
        ((program_source || !receiver.tree_predecessors.empty()) &&
         receiver.object->config().ironing_support_layer.value &&
         !receiver.object->config().support_interface_not_for_body.value && original.body != original.interface_tool))
        return false;
    for (const auto& predecessor : receiver.tree_predecessors)
        if (predecessor.original_extruder != original.body)
            return false;
    for (std::size_t index = 0; index < recipe.roots.size(); ++index) {
        const auto& root = recipe.roots[index];
        const auto& frozen = expected->roots[index];
        if (root.root_index != frozen.root_index || root.geometry_fingerprint != frozen.geometry_fingerprint ||
            root.source_generation != receiver.source_generation || root.root_index >= fills.size() ||
            root.root_index == receiver.source_entity_index || fills.entities[root.root_index] != root.entity ||
            root.entity == nullptr || fills.support_flush_source(root.root_index) != frozen.source ||
            (root.entity->role() != erSupportMaterialInterface && !boundary_source(frozen.source)) ||
            std::any_of(receiver.support_members.begin(), receiver.support_members.end(),
                [&](const SupportProgramMemberReservation& member) { return member.root_index == root.root_index; }))
            return false;
        const std::size_t position = protection_tool_position(*root.entity, tools, original);
        if (position == no_position || root.original_extruder != tools.extruders[position] || incoming_position > position)
            return false;
    }
    return true;
}

bool allocation_eligibility(const Print& print, EligibilityIssues* issues)
{
    bool eligible = global_eligibility(print, issues);
    const auto require = [&](bool condition, const char* option, const char* message) {
        if (!condition) {
            eligible = false;
            if (issues != nullptr)
                issues->push_back({option, message});
        }
    };
    require(!print.is_BBL_printer(), "printer_model", "This receiver adapter does not support BBL printers.");
    require(!print.config().exclude_object.value, "exclude_object",
        DiagnosticMessage::object_exclusion);
    require(print.calib_mode() == CalibMode::Calib_None, "calibration",
        "Calibration jobs cannot allocate flushing receivers.");
    // Keep each failed script prerequisite actionable. A role hook or manual
    // change must not masquerade as a missing T/FLUSH expression diagnostic.
    eligible = supported_template(print.config(), issues) && eligible;
    return eligible;
}

// A context contains values and read-only prototype identities, not references
// into a mutable LayerPlan. Trials can be discarded in any order without
// changing final ownership or accumulating their rejection counts in the job.
struct DensityPlanningLayer::Impl {
    struct Transition {
        unsigned int old_tool = 0;
        unsigned int incoming_tool = 0;
        std::size_t incoming_position = 0;
        double required_mm3 = 0.;
        double external_min_mm3 = 0.;
    };
    const Print* print = nullptr;
    double print_z = 0.;
    std::size_t tool_layer_index = 0;
    std::vector<const Layer*> model_layers;
    std::vector<SkeletonRegionSource> model_regions;
    std::vector<SourceCandidate> support_sources;
    std::vector<SourceCandidate> current_model_sources;
    std::vector<Transition> transitions;
    QualificationAudit qualification_audit;
    LayerPlan evaluate(std::vector<SourceCandidate> candidates, bool capacity_forecast = false) const;
    LayerPlan evaluate_once(std::vector<SourceCandidate> candidates, bool capacity_forecast, bool compact_ordinary) const;
};

double DensityPlanningLayer::print_z() const
{
    return m_impl ? m_impl->print_z : 0.;
}

std::size_t DensityPlanningLayer::tool_layer_index() const
{
    return m_impl ? m_impl->tool_layer_index : 0;
}

std::vector<const Layer*> DensityPlanningLayer::model_layers() const
{
    return m_impl ? m_impl->model_layers : std::vector<const Layer*>{};
}

std::vector<const LayerRegion*> DensityPlanningLayer::model_regions() const
{
    std::vector<const LayerRegion*> result;
    if (m_impl) {
        result.reserve(m_impl->model_regions.size());
        for (const SkeletonRegionSource& source : m_impl->model_regions)
            if (std::find(result.begin(), result.end(), source.reservation.region) == result.end())
                result.push_back(source.reservation.region);
    }
    return result;
}

double DensityPlanningLayer::current_model_volume_mm3() const
{
    double result = 0.;
    if (m_impl)
        for (const auto& source : m_impl->current_model_sources)
            result += source.geometric_mm3 * source.print_flow_ratio;
    return result;
}

LockedZagSkeletonGroupsByRegion DensityPlanningLayer::current_model_groups() const
{
    LockedZagSkeletonGroupsByRegion groups;
    if (!m_impl)
        return groups;

    // Collections have no length() implementation. Measure their printable leaves.
    const auto measure_length = [](const auto& self, const ExtrusionEntity& entity) -> double {
        if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity))
            return receiver_motion_length(path->polyline);
        double length = 0.;
        if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity))
            for (const ExtrusionPath& path : multi->paths)
                length += receiver_motion_length(path.polyline);
        else if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity))
            for (const ExtrusionEntity* child : collection->entities)
                length += self(self, *child);
        return length;
    };
    std::set<std::pair<const LayerRegion*, std::size_t>> seen;
    for (const auto& source : m_impl->current_model_sources) {
        const auto& receiver = source.reservation;
        if (receiver.entity == nullptr ||
            !seen.emplace(receiver.region, receiver.source_entity_index).second)
            continue;
        const double volume = source.geometric_mm3 - source.xy_rounding_loss_mm3;
        const double length = measure_length(measure_length, *receiver.entity);
        if (positive_finite(volume) && positive_finite(length))
            groups[receiver.region].push_back({length, volume, source.e_quantization_steps});
    }
    return groups;
}

double DensityPlanningLayer::simulated_model_volume_mm3(const LockedZagSkeletonGroupsByRegion& groups) const
{
    double result = 0.;
    if (m_impl)
        for (const auto& source : m_impl->model_regions) {
            const auto found = groups.find(source.reservation.region);
            if (found == groups.end())
                continue;
            for (const auto& metrics : found->second)
                if (positive_finite(metrics.extrusion_volume_mm3))
                    result += metrics.extrusion_volume_mm3 * source.print_flow_ratio *
                        double(source.reservation.object->instances().size());
        }
    return result;
}

LayerPlan DensityPlanningLayer::Impl::evaluate(std::vector<SourceCandidate> candidates, bool capacity_forecast) const
{
    std::sort(candidates.begin(), candidates.end(), [](const SourceCandidate& lhs, const SourceCandidate& rhs) {
        return lhs.reservation.key() < rhs.reservation.key();
    });
    return improve_ordinary_continuity(std::move(candidates), [&](auto sources, bool compact_ordinary) {
        return evaluate_once(std::move(sources), capacity_forecast, compact_ordinary);
    });
}

LayerPlan DensityPlanningLayer::Impl::evaluate_once(std::vector<SourceCandidate> candidates,
    bool capacity_forecast, bool compact_ordinary) const
{
    LayerPlan plan;
    plan.qualification_audit = qualification_audit;
    // Reuse the final allocator, including target-filament flow and material
    // compatibility. Ordinary support, qualified tree interiors and model
    // skeleton retain the final allocator's explicit source priorities. Tree
    // predecessors and region/global guards stay attached to each real group;
    // later transitions may consume only its qualified, unassigned remainder.
    // Selected density targets never reorder this frozen transition sequence.
    std::vector<std::pair<std::size_t, TransitionPlan>> incomplete;
    for (const Transition& event : transitions) {
        TransitionPlan& transition = plan.add_transition(print_z, event.old_tool, event.incoming_tool,
                                                         event.required_mm3, event.external_min_mm3);
        if (transition.required_mm3 <= transition.external_min_mm3)
            plan.qualification_audit.record(QualificationReason::TransitionDemandFloor);
        TransitionPlan evidence;
        allocate_sources(*print, plan, transition, candidates, event.incoming_position,
                         capacity_forecast ? &evidence : nullptr, compact_ordinary);
        if (capacity_forecast && !transition.full_internal_coverage())
            incomplete.emplace_back(plan.transitions.size() - 1, std::move(evidence));
    }
    finish_source_partitions(*print, plan, candidates);
    // Finalize tails while only actual owners are present. Incomplete evidence
    // may share their keys and must not intercept append_program_tail().
    for (auto& entry : incomplete) plan.transitions[entry.first] = std::move(entry.second);
    return plan;
}

LayerPlan DensityPlanningLayer::evaluate_current_model() const
{
    if (!m_impl || m_impl->print == nullptr)
        return {};
    std::vector<SourceCandidate> candidates = m_impl->support_sources;
    candidates.insert(candidates.end(), m_impl->current_model_sources.begin(), m_impl->current_model_sources.end());
    return m_impl->evaluate(std::move(candidates));
}

LayerPlan DensityPlanningLayer::evaluate(const LockedZagSkeletonGroupsByRegion& groups,
                                         DensityModelCreditGuard guard) const
{
    LayerPlan plan;
    if (!m_impl || m_impl->print == nullptr ||
        (guard != DensityModelCreditGuard::FormalOnly &&
         guard != DensityModelCreditGuard::OneAdditionalSerializationBound))
        return plan;
    std::vector<SourceCandidate> candidates = m_impl->support_sources;
    for (const SkeletonRegionSource& source : m_impl->model_regions) {
        const auto found = groups.find(source.reservation.region);
        if (found == groups.end())
            continue;
        // The simulator preserves native whole-source order. These indices only
        // identify trial groups; they are not indices into the real fills array.
        // Null entity is intentional and makes every virtual reservation fail
        // the normal export preflight even if a caller accidentally publishes it.
        for (std::size_t index = 0; index < found->second.size(); ++index) {
            const LockedZagSkeletonMetrics& metrics = found->second[index];
            if (!positive_finite(metrics.trajectory_length_mm) || !positive_finite(metrics.extrusion_volume_mm3) ||
                metrics.e_quantization_steps == 0)
                continue;
            const std::size_t first_candidate = candidates.size();
            append_skeleton_group(source, nullptr, index, metrics.extrusion_volume_mm3, candidates,
                                  metrics.e_quantization_steps);
            for (std::size_t candidate = first_candidate; candidate < candidates.size(); ++candidate)
                candidates[candidate].model_planning_guard = guard;
        }
    }
    return m_impl->evaluate(std::move(candidates), true);
}

std::vector<DensityPlanningLayer> density_planning_layers(
    const Print& print, const ToolOrdering& ordering, const std::set<double>* heights)
{
    std::vector<DensityPlanningLayer> result;
    // This builder is read-only. Finalized native tree programs enter
    // through the same finalized-source/foundation adapter as executable
    // allocation, including their external predecessors and upper window.
    // Missing/stale producer proof
    // contributes zero capacity; prediction must never manufacture that proof.
    // The caller finalizes native support before building these immutable oracles.
    if (!allocation_eligibility(print))
        return result;
    // Read-only collection shares remote native-source checks across layers;
    // current-layer roots stay fresh and the full stack is checked on return.
    TreeValidationBatch validation;
    // These capabilities die before return; contexts keep only source recipes.
    std::map<const PrintObject*, std::shared_ptr<const detail::NativeTreeValidationScope>> source_scopes;
    unsigned int previous_tool = ordering.first_extruder();
    for (auto it = ordering.begin(); it != ordering.end(); ++it) {
        const LayerTools& tools = *it;
        if (tools.extruders.empty())
            continue;
        if (heights && !heights->count(tools.print_z)) {
            previous_tool = tools.extruders.back();
            continue;
        }
        auto context = std::make_shared<DensityPlanningLayer::Impl>();
        context->tool_layer_index = std::size_t(it - ordering.begin());
        context->print = &print;
        context->print_z = tools.print_z;
        bool transferable_demand = false;
        // Update the cross-layer current tool even when this event cannot lend
        // sources. Each later oracle must see the same old/new pair as export.
        for (std::size_t position = 0; position < tools.extruders.size(); ++position) {
            const unsigned int incoming = tools.extruders[position];
            if (previous_tool != std::numeric_limits<unsigned int>::max() && previous_tool != incoming) {
                const auto budget = cleaning_budget(print, tools, previous_tool, incoming);
                // Unavailable early sublayer demand remains external. It must
                // not ask the model density search to grow unusable capacity.
                if (full_height_receiver_window(tools, incoming)) {
                    context->transitions.push_back({previous_tool, incoming, position, budget.first, budget.second});
                    transferable_demand = transferable_demand || budget.first > budget.second;
                }
            }
            previous_tool = incoming;
        }
        if (!event_may_receive(true, tools) || !transferable_demand)
            continue;
        std::size_t object_id = 0;
        for (const PrintObject* object : print.objects()) {
            if (object != nullptr && !object->zaa_slice_decision().is_supported()) {
                const Layer* layer = object->get_layer_at_printz(tools.print_z, EPSILON);
                auto scope = source_scopes.find(object);
                if (scope == source_scopes.end())
                    scope = source_scopes.emplace(object, make_organic_collection_scope(*object)).first;
                collect_support(print, tools, *object, object_id, layer, context->support_sources,
                                context->qualification_audit, scope->second.get());
                // Native baseline uses the actual formal group audit. It must
                // not be approximated by simulate_groups(0): simulation applies
                // a joint sparse/skeleton floor, while untouched native skeleton
                // can legitimately use the lower configured skeleton density.
                // Keep these trial counters separate from the context's single
                // region qualification pass and from the stored final job audit.
                QualificationAudit current_model_audit;
                collect_skeleton(print, tools, *object, object_id, layer, context->current_model_sources,
                                 current_model_audit);
                std::vector<SkeletonRegionSource> regions;
                collect_skeleton_regions(print, tools, *object, object_id, layer, regions,
                                         context->qualification_audit);
                bool has_model_region = false;
                for (SkeletonRegionSource& source : regions) {
                    const LayerRegion* region = source.reservation.region;
                    // Densification changes existing sparse internal geometry
                    // only. It never creates infill in a configured zero-density
                    // region or borrows top/bottom solid surfaces for capacity.
                    if (!positive_finite(region->region().config().sparse_infill_density.value) ||
                        !std::any_of(region->fill_surfaces.surfaces.begin(), region->fill_surfaces.surfaces.end(),
                            [](const Surface& surface) {
                                return surface.surface_type == stInternal && !surface.expolygon.empty();
                            }))
                        continue;
                    context->model_regions.emplace_back(std::move(source));
                    has_model_region = true;
                }
                // Shared followers alias their representative's prototype
                // geometry. Simulate each layer once; the source descriptors
                // above still preserve every object's independent instance IDs.
                if (has_model_region &&
                    std::find(context->model_layers.begin(), context->model_layers.end(), layer) == context->model_layers.end())
                    context->model_layers.push_back(layer);
            }
            ++object_id;
        }
        // Keep fixed-support-only events too: they can already satisfy density
        // targets at d=0 and must not be misreported as needing model material.
        result.push_back(DensityPlanningLayer(std::move(context)));
    }
    validation.validate_before_publish();
    return result;
}

std::string qualification_audit_comments(const Print& print, const ToolOrdering& ordering)
{
    if (!automatic_no_wipe_tower_mode_enabled(print))
        return {};
    const QualificationAudit audit = frozen_qualification_audit(ordering);
    std::string comments;
    // Unlike an actionable zero-allocation warning, audit evidence remains useful
    // after partial success. Persist ALL nonzero first-rejection check counters,
    // with their existing stable key and explicit stage unit. Do not reconstruct
    // source geometry, infer unique-group counts, or rerun any qualification.
    for (const Description& description : descriptions) {
        const std::size_t count = audit.count(description.reason);
        if (count != 0)
            comments += std::string("; flush_receiver_qualification = ") + description.option +
                " count=" + std::to_string(count) + " unit=" + description.unit + "\n";
    }
    return comments;
}

EligibilityIssues diagnose(const Print& print, const ToolOrdering& ordering)
{
    EligibilityIssues issues;
    if (!automatic_no_wipe_tower_mode_enabled(print))
        return issues;
    if (std::none_of(print.objects().begin(), print.objects().end(), [&](const PrintObject* object) {
            if (object == nullptr)
                return false;
            const auto selected = no_tower_receiver_selection(print.config(), object->config());
            return selected.support || selected.model_enabled();
        }))
        return issues;
    allocation_eligibility(print, &issues);
    if (!issues.empty())
        return issues;

    // Read the immutable results of the original qualification work. Counts
    // are first-stage rejections, not a new geometry pass or unique group count.
    QualificationAudit audit;
    std::size_t transitions = 0, tree_groups = 0;
    double required = 0., credit = 0., tree_credit = 0., tree_print = 0.;
    for (const LayerTools& layer : ordering) {
        const LayerPlan& plan = layer.wiping_extrusions().flush_receiver_plan();
        for (const TransitionPlan& transition : plan.transitions) {
            ++transitions;
            required += transition.required_mm3;
            credit += transition.internal_credit_mm3;
            for (const auto& receiver : transition.receivers)
                if (receiver.kind == ReceiverKind::SupportBody &&
                    (receiver.support_source == SupportReceiverSource::TreeInterior ||
                     receiver.support_source == SupportReceiverSource::TreeProgram)) {
                    ++tree_groups;
                    tree_credit += receiver.credit_mm3;
                    tree_print += receiver.expected_print_mm3;
                }
        }
    }
    if (transitions == 0) {
        issues.push_back({"filament", "No tool-change events are available for receiver allocation."});
        return issues;
    }
    if (required <= 0.) {
        issues.push_back({"flush_volumes_matrix", "The tool changes have no transferable flushing demand."});
        return issues;
    }
    // Automatic model sources remain eligible even when no support exists.
    // Frozen qualification counters explain missing/protected native paths;
    // absence of support alone is not evidence that the model has no capacity.
    // Tree jobs report partial allocation as well as zero allocation. Merge only
    // frozen counters; diagnostics must never repeat foundation clipping. Group
    // counts below are instance reservations, not unique prototype source paths.
    audit = frozen_qualification_audit(ordering);
    BOOST_LOG_TRIVIAL(info) << "[FLUSH_RECEIVER] tree instance_groups=" << tree_groups
            << ", credit_mm3=" << tree_credit << ", purpose_mm3=" << tree_print
            << ", total_credit_mm3=" << credit << ", required_mm3=" << required;

    constexpr std::size_t max_details = 10;
    std::size_t reasons = 0;
    for (const Description& description : descriptions) {
        const std::size_t count = audit.count(description.reason);
        if (count == 0)
            continue;
        const std::string message = std::string(description.message) + " (" + std::to_string(count) + " " + description.unit + ").";
        BOOST_LOG_TRIVIAL(info) << "[FLUSH_RECEIVER] qualification " << description.option << ": " << message;
        if (credit > 0.)
            continue; // Partial allocation is audit information, not a UI failure.
        if (reasons == 0)
            issues.push_back({"receiver_qualification_audit", DiagnosticMessage::qualification_audit});
        if (reasons < max_details)
            issues.push_back({description.option, message});
        ++reasons;
    }
    if (credit > 0.)
        return issues;
    if (reasons > max_details)
        issues.push_back({"receiver_qualification_more", std::to_string(reasons - max_details) + " additional qualification reasons are recorded in the slicing log."});
    if (reasons == 0)
        issues.push_back({"receiver_paths", DiagnosticMessage::no_credit});
    return issues;
}

void plan_receivers(const Print& print, ToolOrdering& tool_ordering, const std::set<double>* heights)
{
    const PrintConfig& config = print.config();
    const bool eligible = allocation_eligibility(print);
    TreeValidationBatch validation; // Source geometry is frozen for this ledger rebuild.
    std::map<const PrintObject*, std::shared_ptr<const detail::NativeTreeValidationScope>> source_scopes;
    unsigned int previous_tool = tool_ordering.first_extruder();
    // The complete tool sequence is frozen before this function. Only the
    // receiver ledger is rebuilt; no LayerTools extruder, custom event or path
    // is inserted, deleted, split, relabeled or reordered here.
    for (LayerTools& tools : tool_ordering.layer_tools()) {
        if (heights && !heights->count(tools.print_z)) {
            if (!tools.extruders.empty()) previous_tool = tools.extruders.back();
            continue;
        }
        WipingExtrusions& wiping = tools.wiping_extrusions();
        LayerPlan& plan = wiping.flush_receiver_plan();
        plan = LayerPlan{};
        if (tools.extruders.empty())
            continue;
        const bool may_receive = event_may_receive(eligible, tools);
        QualificationAudit& audit = plan.qualification_audit;
        if (eligible && !may_receive) {
            if (wiping.is_anything_overridden())
                audit.record(QualificationReason::EventLegacyOverride);
            else if (!tools.has_object)
                audit.record(QualificationReason::EventWithoutModel);
            else if (tools.has_mixed_filaments || !tools.mixed_sub_layer_groups.empty() || !tools.raw_mixed_filament_ids_0based.empty())
                audit.record(QualificationReason::EventMixedTools);
            else
                audit.record(QualificationReason::EventCustomCode);
        }
        // Foundation clipping is only useful if this frozen event has a real,
        // transferable cleaning demand. Empty tool changes retain their full
        // external-only plans without inspecting every tree path.
        bool transferable_demand = false;
        unsigned demand_previous = previous_tool;
        for (unsigned incoming : tools.extruders) {
            if (demand_previous != std::numeric_limits<unsigned>::max() && demand_previous != incoming) {
                const auto budget = cleaning_budget(print, tools, demand_previous, incoming);
                transferable_demand = transferable_demand ||
                    (budget.first > budget.second && full_height_receiver_window(tools, incoming));
            }
            demand_previous = incoming;
        }
        std::vector<SourceCandidate> candidates;
        if (may_receive && transferable_demand) {
            std::size_t object_id = 0;
            for (const PrintObject* object : print.objects()) {
                // The receiver emitter does not bind the per-instance ZAA
                // compensation plane. Preserve ordinary ZAA printing unchanged.
                if (object != nullptr && !object->zaa_slice_decision().is_supported()) {
                    const Layer* layer = object->get_layer_at_printz(tools.print_z, EPSILON);
                    auto scope = source_scopes.find(object);
                    if (scope == source_scopes.end())
                        scope = source_scopes.emplace(object, make_organic_collection_scope(*object)).first;
                    collect_support(print, tools, *object, object_id, layer, candidates, audit,
                                    scope->second.get());
                    collect_skeleton(print, tools, *object, object_id, layer, candidates, audit);
                } else if (object != nullptr) {
                    audit.record(QualificationReason::ObjectZaa);
                }
                ++object_id;
            }
            std::sort(candidates.begin(), candidates.end(), [](const SourceCandidate& lhs, const SourceCandidate& rhs) {
                return lhs.reservation.key() < rhs.reservation.key();
            });
        }
        plan = improve_ordinary_continuity(std::move(candidates), [&](auto sources, bool compact_ordinary) {
            LayerPlan result;
            result.qualification_audit = plan.qualification_audit;
            unsigned int current_tool = previous_tool;
            for (std::size_t position = 0; position < tools.extruders.size(); ++position) {
                const unsigned int incoming = tools.extruders[position];
                if (current_tool != std::numeric_limits<unsigned int>::max() && current_tool != incoming) {
                    const auto budget = cleaning_budget(print, tools, current_tool, incoming);
                    TransitionPlan& transition = result.add_transition(tools.print_z, current_tool, incoming, budget.first, budget.second);
                    if (may_receive && !full_height_receiver_window(tools, incoming))
                        result.qualification_audit.record(QualificationReason::TransitionMixedLowerSublayer);
                    else if (may_receive) {
                        if (transition.required_mm3 <= transition.external_min_mm3)
                            result.qualification_audit.record(QualificationReason::TransitionDemandFloor);
                        allocate_sources(print, result, transition, sources, position, nullptr, compact_ordinary);
                    }
                }
                current_tool = incoming;
            }
            finish_source_partitions(print, result, sources);
            return result;
        });
        previous_tool = tools.extruders.back();
        if (may_receive && plan.transitions.empty())
            audit.record(QualificationReason::EventWithoutTransition);
    }
    validation.validate_before_publish();
}

} // namespace FlushReceiver
} // namespace Slic3r
