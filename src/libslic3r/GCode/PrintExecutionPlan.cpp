#include "PrintExecutionPlan.hpp"
#include "../PrintConfig.hpp"

#include "../libslic3r.h"

#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace Slic3r {
namespace MultiDiameter {
namespace {

PlanError error(PlanErrorCode code, const char *message, PlanId id = 0)
{
    PlanError result {code, message, std::nullopt, std::nullopt, std::nullopt, 0};
    result.task_id = id;
    return result;
}

bool valid_region(const RegionRef &region)
{
    return region.object_id != 0 && region.region_id != invalid_index;
}

bool same_region(const RegionRef &left, const RegionRef &right)
{
    return left.object_id == right.object_id && left.region_id == right.region_id;
}

bool model_role(RegionRole role)
{
    return role == RegionRole::Wall || role == RegionRole::SparseInfill ||
           role == RegionRole::SolidInfill || role == RegionRole::Bridge;
}

bool support_role(RegionRole role)
{
    return role == RegionRole::SupportBase || role == RegionRole::SupportInterface;
}

ValidationResult validate_transaction(const PrintConfig &config, const ExecutionTransaction &transaction)
{
    const FilamentChangeTopology &topology = transaction.topology;
    if (topology.next_filament_id < 0 || topology.next_physical_nozzle_id < 0)
        return error(PlanErrorCode::InvalidTransaction, "Transaction has no target material or nozzle.");
    const NozzleResolution target = resolve_nozzle_assignment(config, unsigned(topology.next_filament_id));
    if (const auto *failure = std::get_if<PlanError>(&target))
        return *failure;
    if (std::get<NozzleAssignment>(target).physical_nozzle_id != unsigned(topology.next_physical_nozzle_id))
        return error(PlanErrorCode::InvalidTransaction, "Transaction target does not match the material mapping.");
    if (topology.target_residency_known != (topology.target_resident_filament_id >= 0) ||
        topology.target_resident_filament_id < -1 ||
        topology.requires_initialization_flush == topology.target_residency_known)
        return error(PlanErrorCode::InvalidTransaction, "Transaction residency metadata is inconsistent.");
    if (topology.target_residency_known) {
        const NozzleResolution resident = resolve_nozzle_assignment(config, unsigned(topology.target_resident_filament_id));
        if (const auto *failure = std::get_if<PlanError>(&resident))
            return *failure;
        if (std::get<NozzleAssignment>(resident).physical_nozzle_id != unsigned(topology.next_physical_nozzle_id))
            return error(PlanErrorCode::InvalidTransaction, "Resident material belongs to another physical nozzle.");
    }

    bool cross = false, replace = false, initialize = false;
    for (const FilamentChangeAction &action : topology.actions) {
        switch (action.type) {
        case FilamentChangeActionType::CrossNozzleSwitch:
            if (cross || replace || initialize)
                return error(PlanErrorCode::InvalidTransaction, "Nozzle switch must occur once, before material actions.");
            cross = true;
            break;
        case FilamentChangeActionType::SameNozzleSwitch:
            if (replace || initialize)
                return error(PlanErrorCode::InvalidTransaction, "Transaction repeats or mixes material actions.");
            replace = true;
            break;
        case FilamentChangeActionType::InitializeTargetNozzle:
            if (initialize || replace)
                return error(PlanErrorCode::InvalidTransaction, "Transaction repeats or mixes material actions.");
            initialize = true;
            break;
        default:
            return error(PlanErrorCode::InvalidTransaction, "Unknown filament change action.");
        }
    }
    const bool needs_replacement = topology.target_residency_known &&
                                  topology.target_resident_filament_id != topology.next_filament_id;
    if (initialize != topology.requires_initialization_flush || replace != needs_replacement)
        return error(PlanErrorCode::InvalidTransaction, "Transaction actions disagree with its residency declaration.");
    // No previous active tool or recorder is consulted here. A real transaction
    // replay must still verify the residency declaration and cross-nozzle action.
    return std::nullopt;
}

ValidationResult validate_deposition(const PrintConfig &config, const PlanValidationContext &context,
                                     const ExecutionEvent &event)
{
    const ExecutionDeposition &deposition = *event.deposition;
    if (auto failure = validate_geometry_ref(deposition.path, GeometryKind::ExtrusionPath, context))
        return failure;
    if (auto failure = validate_nozzle_assignment(config, deposition.nozzle))
        return failure;
    if (support_role(deposition.role) || deposition.role == RegionRole::Adhesion) {
        // Native support/adhesion retain their actual Flow thickness rather
        // than borrowing a model merge window or model-height recovery.
        // Their immutable task bindings prove the real span and extrusion.
        if (auto failure = validate_z_span(deposition.span))
            return failure;
        if (deposition.height_policy != ModelHeightPolicy::Normal || deposition.height_recovery)
            return error(PlanErrorCode::InvalidHeight, "Native support/adhesion must preserve its actual span without model height recovery.");
        if (deposition.cross_section == DepositionCrossSection::RoundBridge &&
            (!std::isfinite(deposition.actual_height) ||
             std::abs(deposition.actual_height - deposition.span.height) > EPSILON ||
             deposition.actual_height > deposition.nozzle.diameter + EPSILON))
            return error(PlanErrorCode::InvalidHeight, "Rounded support requires its actual bead span within the selected nozzle diameter, without model recovery.");
    } else if (auto failure = validate_height_policy(deposition.span, deposition.nozzle,
                                                     deposition.height_policy, deposition.height_recovery))
        return failure;
    if (deposition.height_policy == ModelHeightPolicy::CombinedSparse && deposition.role != RegionRole::SparseInfill)
        return error(PlanErrorCode::InvalidHeight, "Only sparse infill may use the combined infill height.");
    if (deposition.height_policy != ModelHeightPolicy::Normal && !model_role(deposition.role))
        return error(PlanErrorCode::InvalidReference, "A model height policy cannot authorize an auxiliary/support height.");
    const bool compact_tower = config.wipe_tower_no_sparse_layers.value && config.enable_prime_tower.value &&
        deposition.role == RegionRole::Tower;
    if ((compact_tower ? deposition.span.top_z > event.print_z + EPSILON :
                         std::abs(event.print_z - deposition.span.top_z) > EPSILON) ||
        !std::isfinite(deposition.actual_height) || deposition.actual_height <= 0.)
        return error(PlanErrorCode::InvalidHeight, "Deposition Z, span or actual height is invalid.");
    switch (deposition.cross_section) {
    case DepositionCrossSection::Ordinary:
        if (std::abs(deposition.actual_height - deposition.span.height) > EPSILON)
            return error(PlanErrorCode::InvalidHeight, "Ordinary path height differs from its planned span.");
        break;
    case DepositionCrossSection::ThinBridge:
        if ((deposition.role != RegionRole::Bridge && deposition.role != RegionRole::SparseInfill &&
             deposition.role != RegionRole::SolidInfill && !support_role(deposition.role)) ||
            std::abs(deposition.actual_height - deposition.span.height) > EPSILON)
            return error(PlanErrorCode::InvalidHeight, "Thin bridge must preserve its assigned model/support band height.");
        break;
    case DepositionCrossSection::RoundBridge:
        // Geometry clearance is proved by the bound final model/support task,
        // not these scalars. A support task still cannot borrow model D recovery.
        if ((deposition.role != RegionRole::Bridge && !support_role(deposition.role)) || deposition.bed_contact ||
            deposition.actual_height < deposition.span.height - EPSILON ||
            deposition.span.top_z - deposition.actual_height < -EPSILON)
            return error(PlanErrorCode::InvalidHeight, "Rounded bridge cannot cover its band or crosses the bed.");
        break;
    default:
        return error(PlanErrorCode::InvalidEvent, "Unknown deposition cross-section.");
    }
    if (deposition.bed_contact && std::abs(deposition.span.bottom_z) > EPSILON)
        return error(PlanErrorCode::InvalidEvent, "Bed-contact deposition does not start at the bed.");
    if (deposition.region && !valid_region(*deposition.region))
        return error(PlanErrorCode::InvalidIdentity, "Deposition has an invalid region identity.");
    if (deposition.region && event.layer && deposition.region->object_id != event.layer->object_id)
        return error(PlanErrorCode::InvalidReference, "Deposition region and layer belong to different objects.");

    switch (deposition.role) {
    case RegionRole::Wall:
    case RegionRole::SparseInfill:
    case RegionRole::SolidInfill:
    case RegionRole::Bridge:
        if (!deposition.region || !event.layer || event.layer->kind != ExecutionLayerKind::Model)
            return error(PlanErrorCode::InvalidReference, "Model deposition requires its region and model layer.");
        break;
    case RegionRole::SupportBase:
    case RegionRole::SupportInterface:
        if (!event.layer || event.layer->kind != ExecutionLayerKind::Support)
            return error(PlanErrorCode::InvalidReference, "Support deposition requires a support layer.");
        break;
    case RegionRole::Adhesion:
        if (!event.layer || event.layer->kind != ExecutionLayerKind::Adhesion || deposition.region)
            return error(PlanErrorCode::InvalidReference, "Adhesion deposition requires its independent task reference.");
        break;
    case RegionRole::Tower:
        if (event.layer || deposition.region)
            return error(PlanErrorCode::InvalidReference, "Tower deposition is plate-local and cannot borrow an object region or layer.");
        break;
    default:
        return error(PlanErrorCode::InvalidEvent, "Unknown deposition role.");
    }
    return std::nullopt;
}

} // namespace

ValidationResult validate_execution_plan_structure(const PrintConfig &config,
                                                   const PlanValidationContext &context,
                                                   const PrintExecutionPlan &plan)
{
    if (plan.cancelled)
        return error(PlanErrorCode::Cancelled, "Cancelled execution plans cannot be consumed.");
    if (auto failure = validate_plan_stamp(plan.stamp, context.stamp))
        return failure;

    std::unordered_set<PlanId> ids;
    std::unordered_map<PlanId, const ExecutionTransaction *> transactions;
    for (const ExecutionTransaction &transaction : plan.transactions) {
        if (transaction.id == 0)
            return error(PlanErrorCode::InvalidIdentity, "Transaction ID is missing.");
        if (!ids.insert(transaction.id).second)
            return error(PlanErrorCode::DuplicateId, "Repeated execution-plan ID.", transaction.id);
        if (auto failure = validate_transaction(config, transaction)) {
            failure->task_id = transaction.id;
            return failure;
        }
        transactions.emplace(transaction.id, &transaction);
    }

    std::unordered_map<PlanId, const ExecutionEvent *> events;
    std::optional<PlanId> current_transaction;
    std::unordered_set<PlanId> finished_transaction_groups;
    for (const ExecutionEvent &event : plan.events) {
        if (event.id == 0)
            return error(PlanErrorCode::InvalidIdentity, "Event ID is missing.");
        if (!ids.insert(event.id).second)
            return error(PlanErrorCode::DuplicateId, "Repeated execution-plan ID.", event.id);
        if (!std::isfinite(event.print_z) || event.print_z < 0.)
            return error(PlanErrorCode::InvalidHeight, "Event Z is invalid.", event.id);
        if (event.layer && (event.layer->object_id == 0 || event.layer->layer_index == invalid_index ||
            event.layer->instance_index == invalid_index ||
            (event.layer->kind != ExecutionLayerKind::Model && event.layer->kind != ExecutionLayerKind::Support &&
             event.layer->kind != ExecutionLayerKind::Adhesion)))
            return error(PlanErrorCode::InvalidReference, "Event layer reference is invalid.", event.id);
        if (event.pause_index && event.kind != ExecutionEventKind::Pause)
            return error(PlanErrorCode::InvalidEvent, "Only a pause event may reference a plate pause control.", event.id);
        switch (event.kind) {
        case ExecutionEventKind::Travel:
        case ExecutionEventKind::Pause:
            if (event.deposition || event.transaction_id)
                return error(PlanErrorCode::InvalidEvent, "Non-extrusion event carries deposition or a transaction binding.", event.id);
            break;
        case ExecutionEventKind::Extrusion:
            if (!event.deposition)
                return error(PlanErrorCode::MissingPath, "Extrusion event has no deposition metadata.", event.id);
            if (auto failure = validate_deposition(config, context, event)) {
                failure->task_id = event.id;
                failure->region = event.deposition->region;
                failure->filament_id = event.deposition->nozzle.filament_id;
                failure->print_z = event.print_z;
                return failure;
            }
            if (event.transaction_id) {
                const auto transaction = transactions.find(*event.transaction_id);
                if (transaction == transactions.end())
                    return error(PlanErrorCode::InvalidTransaction, "Extrusion references a missing transaction.", event.id);
                const FilamentChangeTopology &topology = transaction->second->topology;
                const NozzleAssignment &nozzle = event.deposition->nozzle;
                if (unsigned(topology.next_filament_id) != nozzle.filament_id ||
                    unsigned(topology.next_physical_nozzle_id) != nozzle.physical_nozzle_id)
                    return error(PlanErrorCode::InvalidTransaction, "Extrusion material/nozzle does not match its transaction.", event.id);
                if (current_transaction != event.transaction_id) {
                    if (finished_transaction_groups.count(*event.transaction_id) != 0)
                        return error(PlanErrorCode::InvalidTransaction, "A transaction is referenced again after another transaction began.", event.id);
                    if (current_transaction)
                        finished_transaction_groups.insert(*current_transaction);
                    current_transaction = event.transaction_id;
                }
                // Only an explicit different transaction ends a group. Events
                // without a binding do not imply a tool-state transition here.
            } else if (current_transaction) {
                const FilamentChangeTopology &topology = transactions.at(*current_transaction)->topology;
                const NozzleAssignment &nozzle = event.deposition->nozzle;
                if (unsigned(topology.next_filament_id) != nozzle.filament_id ||
                    unsigned(topology.next_physical_nozzle_id) != nozzle.physical_nozzle_id)
                    return error(PlanErrorCode::InvalidTransaction, "Unbound extrusion changes the current transaction target; a new transaction is required.", event.id);
            }
            break;
        default:
            return error(PlanErrorCode::InvalidEvent, "Unknown execution event kind.", event.id);
        }
        events.emplace(event.id, &event);
    }

    for (const MergedGridCoverage &coverage : plan.merged_grid_coverage) {
        if (!valid_region(coverage.region) || coverage.grid_layer == invalid_index)
            return error(PlanErrorCode::InvalidIdentity, "Merged-grid coverage has no valid owner or grid layer.");
        if (auto failure = validate_z_span(coverage.grid_span))
            return failure;
        if (auto failure = validate_geometry_ref(coverage.path, GeometryKind::ExtrusionPath, context))
            return failure;
        const auto carrier = events.find(coverage.extrusion_event_id);
        if (carrier == events.end() || carrier->second->kind != ExecutionEventKind::Extrusion || !carrier->second->deposition)
            return error(PlanErrorCode::MissingPath, "Merged grid has no actual extrusion event.", coverage.extrusion_event_id);
        const ExecutionEvent &event = *carrier->second;
        const ExecutionDeposition &deposition = *event.deposition;
        if (!deposition.region || !same_region(coverage.region, *deposition.region) ||
            !model_role(deposition.role) || !event.layer || event.layer->kind != ExecutionLayerKind::Model ||
            event.layer->object_id != coverage.region.object_id || event.layer->layer_index <= coverage.grid_layer ||
            deposition.path.index != coverage.path.index)
            return error(PlanErrorCode::InvalidReference, "Merged-grid carrier is not the matching model region/path.", event.id);
        if (coverage.grid_span.bottom_z < deposition.span.bottom_z - EPSILON ||
            coverage.grid_span.top_z >= deposition.span.top_z - EPSILON)
            return error(PlanErrorCode::InvalidReference, "Merged grid is not below and inside its carrier span.", event.id);
    }
    return std::nullopt;
}

} // namespace MultiDiameter
} // namespace Slic3r
