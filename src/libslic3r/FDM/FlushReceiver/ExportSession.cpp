#include "ExportSession.hpp"
#include "ExportSessionInternal.hpp"

#include "../../Exception.hpp"
#include "../../ExtrusionEntityCollection.hpp"
#include "../../Flow.hpp"
#include "../../Layer.hpp"
#include "../../Print.hpp"
#include "../../PrintConfig.hpp"
#include "../../ShortestPath.hpp"
#include "../NoWipeTowerPrintStartInternal.hpp"
#include "Motion.hpp"
#include "Program.hpp"
#include "ProgramInternal.hpp"
#include "Support.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <boost/log/trivial.hpp>

namespace Slic3r::FlushReceiver {

namespace detail {

// Ordinary and Organic are distinct producer capabilities that share the same
// native whole-program dispatcher. Keep the source switch explicit: neither a
// support role nor an OrganicContour label may authorize another producer's
// immutable snapshot, and tree programs retain their regional proof protocol.
bool flush_receiver_is_base_program(FlushReceiver::SupportReceiverSource source)
{
    return source == FlushReceiver::SupportReceiverSource::OrdinaryShellProgram ||
           source == FlushReceiver::SupportReceiverSource::OrganicShellProgram;
}

bool flush_receiver_validate_base_programs(const Print& print, const LayerTools& tools, const TransitionPlan& transition)
{
    OrganicReservationValidation organic_validation;
    for (const auto& receiver : transition.receivers) {
        if (receiver.support_source == SupportReceiverSource::OrganicShellProgram) {
            if (!validate_organic_support_reservation(print, tools, receiver, transition.new_filament_id)) return false;
        } else if (receiver.support_source == SupportReceiverSource::OrdinaryShellProgram &&
                   !validate_ordinary_support_reservation(print, tools, receiver, transition.new_filament_id))
            return false;
    }
    return true;
}

} // namespace detail

using detail::flush_receiver_is_base_program;

// The small execution component has no dependency on the slicer's exception
// hierarchy. Translate a protocol violation at the boundary so ordinary export
// cleanup deletes the .tmp file and never publishes a partially valid job.
template<class Action>
static auto checked_flush_receiver_execution(Action&& action) -> decltype(action())
{
    try {
        return action();
    } catch (const std::logic_error& error) {
        throw Slic3r::SlicingError(std::string("Flush receiver execution: ") + error.what());
    }
}

const PrintObject* EventLayer::object() const
{
    const Layer* layer = object_layer != nullptr ? object_layer : support_layer;
    return layer != nullptr ? layer->object() : nullptr;
}

SourceContext ExportSession::source_context() const noexcept
{
    return {m_flush_receiver_object, m_flush_receiver_instance};
}

void ExportSession::set_source_context(SourceContext context) noexcept
{
    m_flush_receiver_object = context.object;
    m_flush_receiver_instance = context.instance;
}

const PreparedModelMotion* ExportSession::prepared_model_motion(const ReceiverKey& key) const
{
    const auto found = m_flush_receiver_model_motion.find(key);
    return found == m_flush_receiver_model_motion.end() ? nullptr : &found->second;
}

const PredecessorExecutionRequirement* ExportSession::predecessor_for(
    const Layer* layer, const ExtrusionEntity* entity) const
{
    if (m_flush_receiver_emitting)
        return nullptr;
    const auto found = m_flush_receiver_predecessors.find(
        {m_flush_receiver_object, m_flush_receiver_instance, layer, entity});
    return found == m_flush_receiver_predecessors.end() ? nullptr : &found->second;
}

ExportSession::AuditScope::AuditScope(bool& flag, bool value) noexcept
    : m_flag(&flag), m_previous(flag)
{
    flag = value;
}

ExportSession::AuditScope::AuditScope(AuditScope&& other) noexcept
    : m_flag(std::exchange(other.m_flag, nullptr)), m_previous(other.m_previous)
{
}

ExportSession::AuditScope::~AuditScope()
{
    if (m_flag != nullptr)
        *m_flag = m_previous;
}

ExportSession::AuditScope ExportSession::audit_predecessor(bool tracked) noexcept
{
    if (tracked && !m_flush_receiver_predecessor_active)
        m_native_motion_audit.invalidate();
    return AuditScope(m_flush_receiver_predecessor_active, m_flush_receiver_predecessor_active || tracked);
}

ExportSession::AuditScope ExportSession::audit_program_member() noexcept
{
    m_native_motion_audit.invalidate();
    return AuditScope(m_flush_receiver_program_member_active, true);
}

bool ExportSession::emitting() const noexcept
{
    return m_flush_receiver_emitting;
}

void ExportSession::begin_receiver_output() noexcept
{
    m_flush_receiver_emitting = true;
}

void ExportSession::end_receiver_output() noexcept
{
    m_flush_receiver_emitting = false;
}

bool ExportSession::native_motion_audit_required() const noexcept
{
    return m_flush_receiver_predecessor_active || m_flush_receiver_program_member_active;
}

bool ExportSession::program_member_audit_required() const noexcept
{
    return m_flush_receiver_program_member_active;
}

void ExportSession::finish_event() const
{
    checked_flush_receiver_execution([&] { m_flush_receiver_execution.require_event_complete(); });
}

bool ExportSession::recipe_matches(const std::string& raw_template) const
{
    return m_flush_receiver_toolchange_recipe.matches(raw_template);
}

void ExportSession::verify_recipe() const
{
    checked_flush_receiver_execution([&] {
        m_flush_receiver_execution.verify_recipe(m_flush_receiver_toolchange_recipe.stamp());
    });
}

ToolchangeRoute ExportSession::route_for(const TransitionPlan& transition) const
{
    return checked_flush_receiver_execution([&] {
        return m_flush_receiver_execution.route(ExecutionTransitionKey::from(transition));
    });
}

void ExportSession::begin_toolchange(const TransitionPlan& transition)
{
    checked_flush_receiver_execution([&] {
        m_flush_receiver_execution.begin_template(ExecutionTransitionKey::from(transition));
    });
}

void ExportSession::complete_toolchange(const TransitionPlan& transition)
{
    checked_flush_receiver_execution([&] {
        m_flush_receiver_execution.complete_template(ExecutionTransitionKey::from(transition));
    });
}

bool ExportSession::receiver_completed(const ReceiverKey& key) const
{
    return checked_flush_receiver_execution([&] { return m_flush_receiver_execution.completed(key); });
}

void ExportSession::require_previous_part(const ReceiverReservation& receiver) const
{
    if (receiver.previous_part) {
        const auto* previous = checked_flush_receiver_execution([&] {
            return m_flush_receiver_execution.state(*receiver.previous_part);
        });
        if (!previous || previous->output != ReceiverOutputState::Completed)
            throw Slic3r::SlicingError("A native support part started before its preceding part completed.");
    }
}

void ExportSession::begin_receiver(const ReceiverKey& key)
{
    checked_flush_receiver_execution([&] { m_flush_receiver_execution.begin_receiver(key); });
}

void ExportSession::begin_member(const ReceiverKey& key, size_t member_index)
{
    checked_flush_receiver_execution([&] { m_flush_receiver_execution.begin_member(key, member_index); });
}

void ExportSession::complete_member(const ReceiverKey& key, size_t member_index, double actual_mm3)
{
    checked_flush_receiver_execution([&] { m_flush_receiver_execution.complete_member(key, member_index, actual_mm3); });
}

void ExportSession::complete_receiver(const ReceiverKey& key)
{
    checked_flush_receiver_execution([&] { m_flush_receiver_execution.complete_receiver(key); });
}

void ExportSession::fail_receiver(const ReceiverKey& key)
{
    checked_flush_receiver_execution([&] { m_flush_receiver_execution.fail_receiver(key); });
}

void ExportSession::record_external_flush(double actual_mm3) noexcept
{
    m_flush_receiver_actual_external_mm3 = actual_mm3;
}

double ExportSession::actual_external_mm3() const noexcept
{
    return m_flush_receiver_actual_external_mm3;
}

void ExportSession::reset_export()
{
    m_native_motion_audit = {};
    m_flush_receiver_reserved.clear();
    m_flush_receiver_normal_fragments.clear();
    m_flush_receiver_model_motion.clear();
    m_oriented_infill.clear();
    m_flush_receiver_program_members.clear();
    m_flush_receiver_predecessors.clear();
    m_flush_receiver_predecessor_paths.clear();
    m_flush_receiver_protections.clear();
    m_flush_receiver_protection_paths.clear();
    m_flush_receiver_frozen_tools.clear();
    m_flush_receiver_predecessor_active = false;
    m_flush_receiver_program_member_active = false;
    m_flush_receiver_execution.reset_export();
    m_flush_receiver_object = nullptr;
    m_flush_receiver_instance = size_t(-1);
    m_flush_receiver_emitting = false;
}

// Mirror the shared allocator's per-leaf E-serialization lower bound. A
// malformed leaf rejects the WHOLE source group; no valid prefix is capacity.
// This revalidation never deducts the bound twice or adds it to external purge.
static bool flush_receiver_quantization_steps(const ExtrusionEntity& entity, size_t& steps)
{
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        if (collection->entities.empty()) return false;
        for (const ExtrusionEntity* child : collection->entities)
            if (child == nullptr || !flush_receiver_quantization_steps(*child, steps)) return false;
        return true;
    }
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        if (multi->paths.empty()) return false;
        for (const ExtrusionPath& path : multi->paths)
            if (!flush_receiver_quantization_steps(path, steps)) return false;
        return true;
    }
    const auto* path = dynamic_cast<const ExtrusionPath*>(&entity);
    return path != nullptr && FlushReceiver::accumulate_receiver_e_quantization_steps(FlushReceiver::receiver_motion_point_count(path->polyline), steps);
}

// Roles alone do not establish hidden support eligibility. Source metadata is
// checked against the original top-level container below; this recursive check
// additionally prevents a mixed collection from smuggling interfaces/contours
// into a credited whole group.
static bool flush_receiver_has_only_role(const ExtrusionEntity& entity, ExtrusionRole role, bool allow_loops = false)
{
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        if (collection->entities.empty())
            return false;
        for (const ExtrusionEntity* child : collection->entities)
            if (child == nullptr || !flush_receiver_has_only_role(*child, role, allow_loops))
                return false;
        return true;
    }
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity))
        return !multi->paths.empty() && std::all_of(multi->paths.begin(), multi->paths.end(),
            [role, allow_loops](const ExtrusionPath& path) { return flush_receiver_has_only_role(path, role, allow_loops); });
    if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity))
        return allow_loops && !loop->paths.empty() && std::all_of(loop->paths.begin(), loop->paths.end(),
            [role](const ExtrusionPath& path) { return flush_receiver_has_only_role(path, role); });
    const auto* path = dynamic_cast<const ExtrusionPath*>(&entity);
    // A support role alone does not distinguish a tree wall from its infill.
    // The independent source/proof check below supplies that semantic evidence;
    // this check only proves that every output leaf preserves the admitted
    // conventional extrusion contract. Only a separately proved complete native
    // program may admit Loops; this does not authorize them as legacy infill.
    if (!path || path->role() != role || path->is_force_no_extrusion() ||
        path->path3() || dynamic_cast<const ExtrusionPathSloped*>(path) ||
        path->zaa_path_policy() != ZaaPathPolicy::Conventional || path->polyline.size() < 2 ||
        !std::isfinite(path->height) || path->height <= 0. || !std::isfinite(path->width) || path->width <= 0. ||
        !std::isfinite(path->mm3_per_mm) || path->mm3_per_mm <= 0.)
        return false;
    const double volume = FlushReceiver::receiver_motion_volume(*path);
    return std::isfinite(volume) && volume > 0.;
}

ExtrusionEntity* ExportSession::normal_entity(const Layer* layer, ExtrusionEntity* entity)
{
    if (!m_flush_receiver_emitting && m_flush_receiver_object) {
        auto found = m_flush_receiver_normal_fragments.find(
            {m_flush_receiver_object, m_flush_receiver_instance, layer, entity});
        if (found != m_flush_receiver_normal_fragments.end()) {
            auto& fragment = found->second;
            if (fragment.visited)
                throw Slic3r::SlicingError("A source fragment's normal slot was traversed twice.");
            fragment.visited = true;
            for (const auto& key : fragment.claims)
                checked_flush_receiver_execution([&] { m_flush_receiver_execution.note_withheld(key); });
            return fragment.output.get();
        }
    }
    return withhold_normal(layer, entity) ? nullptr : entity;
}

// The nearest-endpoint algorithm reverses entities in place. An idle
// candidate must leave the planned roots intact for the next candidate.
// Keep the chosen direction visible to later copies on this same layer,
// but perform ownership/withholding lookups with the original pointers.
void ExportSession::chain_idle_infill(ExtrusionEntitiesPtr& paths, const Point& start)
{
    ExtrusionEntitiesPtr oriented = paths;
    for (auto*& path : oriented) {
        const auto found = m_oriented_infill.find(path);
        if (found != m_oriented_infill.end()) path = found->second.get();
    }
    const auto chain = chain_extrusion_entities(oriented, &start);
    for (const auto& [index, reverse] : chain) {
        if (!reverse || oriented[index] != paths[index]) continue;
        auto& copy = m_oriented_infill[paths[index]];
        if (!copy) copy.reset(paths[index]->clone());
        oriented[index] = copy.get();
    }
    reorder_extrusion_entities(oriented, chain);
    paths.swap(oriented);
}

bool ExportSession::support_order_is_frozen() const
{
    // Native programs and predecessor subtrees preserve their proven order.
    // Ordinary paths may rechain within their normal tool pass: the dispatcher
    // retains original identities for withholding and execution receipts.
    return m_flush_receiver_emitting || native_motion_audit_required();
}

bool ExportSession::withhold_normal(const Layer* layer, const ExtrusionEntity* entity)
{
    if (m_flush_receiver_emitting || m_flush_receiver_object == nullptr)
        return false;
    const auto found = m_flush_receiver_reserved.find(
        {m_flush_receiver_object, m_flush_receiver_instance, layer, entity});
    if (found == m_flush_receiver_reserved.end())
        return false;
    // This is a real normal-slot omission, not a read-only ownership query.
    // Completed may already be true when a later original tool is visited;
    // withholding is deliberately orthogonal and must not erase that receipt.
    if (m_flush_receiver_predecessor_active)
        throw Slic3r::SlicingError("A required normal tree wall contains a withheld receiver subtree.");
    if (m_flush_receiver_protection_paths.find(found->first) != m_flush_receiver_protection_paths.end())
        throw Slic3r::SlicingError("A related protection root contains a withheld receiver subtree.");
    const auto member = m_flush_receiver_program_members.find(found->first);
    checked_flush_receiver_execution([&] {
        if (member == m_flush_receiver_program_members.end())
            m_flush_receiver_execution.note_withheld(found->second);
        else
            m_flush_receiver_execution.note_withheld_member(found->second, member->second);
    });
    return true;
}

// These boundaries observe the existing normal support dispatcher; they never
// generate geometry, change tools, reorder roots or suppress a native pass.
// Protected paths close a receiver window at START, including an empty output.
// This differs deliberately from a predecessor's positive-motion completion.
std::string ExportSession::observe_protection(const Layer* layer, const ExtrusionEntity* entity,
    std::optional<unsigned int> actual_tool, bool complete)
{
    if (m_flush_receiver_emitting || m_flush_receiver_object == nullptr)
        return {};
    const auto found = m_flush_receiver_protections.find(
        {m_flush_receiver_object, m_flush_receiver_instance, layer, entity});
    if (found == m_flush_receiver_protections.end())
        return {};
    const auto& requirement = found->second;
    const auto* support_layer = dynamic_cast<const SupportLayer*>(layer);
    if (support_layer == nullptr || requirement.key.root_index >= support_layer->support_fills.size() ||
        support_layer->support_fills.entities[requirement.key.root_index] != entity ||
        !support_layer->tree_receiver_metadata || !support_layer->tree_receiver_metadata->finalized ||
        support_layer->tree_receiver_metadata->source_generation != requirement.key.source_generation ||
        !actual_tool)
        throw Slic3r::SlicingError("A related tree protection root lost its source identity during normal output.");
    const unsigned int tool = *actual_tool;
    const auto actual_position = std::find(m_flush_receiver_frozen_tools.begin(), m_flush_receiver_frozen_tools.end(), tool);
    const auto bound_position = std::find(m_flush_receiver_frozen_tools.begin(), m_flush_receiver_frozen_tools.end(),
                                          requirement.original_extruder);
    // A mixed boundary can have more than one original normal pass. Its saved
    // tool is the EARLIEST possible dispatch bound, not a unique output tool.
    // Static preparation verified that bound using the normal auto-tool resolver.
    if (actual_position == m_flush_receiver_frozen_tools.end() || bound_position == m_flush_receiver_frozen_tools.end() ||
        actual_position < bound_position)
        throw Slic3r::SlicingError("A related tree protection root printed outside its frozen original tool window.");
    const uint64_t actual_fingerprint = FlushReceiver::tree_support_entity_fingerprint(*entity);
    checked_flush_receiver_execution([&] {
        if (complete)
            m_flush_receiver_execution.complete_protection(requirement.key, actual_fingerprint);
        else
            m_flush_receiver_execution.begin_protection(requirement.key, actual_fingerprint);
    });
    // Audit only the referenced normal roots. These comments carry no receiver
    // purpose/cleaning credit and never update planning qualification counts.
    return std::string("; TREE_PROTECTION_") + (complete ? "COMPLETE" : "START") +
        " object=" + std::to_string(requirement.key.object_id) +
        " instance=" + std::to_string(requirement.key.instance_id) +
        " layer=" + std::to_string(requirement.key.source_layer_id) +
        " root=" + std::to_string(requirement.key.root_index) +
        " gen=" + std::to_string(requirement.key.source_generation) +
        " tool=" + std::to_string(tool) + "\n";
}

std::string ExportSession::complete_predecessor(const Layer* layer, const ExtrusionEntity* entity,
    const PredecessorExecutionRequirement& requirement, unsigned int tool, double motion_mm3)
{
    const auto* support_layer = dynamic_cast<const SupportLayer*>(layer);
    if (support_layer == nullptr || requirement.key.root_index >= support_layer->support_fills.size() ||
        support_layer->support_fills.entities[requirement.key.root_index] != entity ||
        support_layer->support_fills.support_flush_source(requirement.key.root_index) != SupportFlushPathSource::TreeBranchShell ||
        !support_layer->tree_receiver_metadata ||
        support_layer->tree_receiver_metadata->source_generation != requirement.key.source_generation)
        throw Slic3r::SlicingError("A required normal tree wall lost its frozen source identity during output.");
    const uint64_t actual_fingerprint = FlushReceiver::tree_support_entity_fingerprint(*entity);
    checked_flush_receiver_execution([&] {
        m_flush_receiver_execution.complete_predecessor(requirement.key, tool, actual_fingerprint, motion_mm3);
    });
    // A receipt follows the COMPLETE native root dispatch. It
    // carries no flush purpose/credit and is unique per instance.
    return "; TREE_PREDECESSOR_COMPLETE object=" + std::to_string(requirement.key.object_id) +
        " instance=" + std::to_string(requirement.key.instance_id) +
        " layer=" + std::to_string(requirement.key.source_layer_id) +
        " root=" + std::to_string(requirement.key.root_index) +
        " gen=" + std::to_string(requirement.key.source_generation) +
        " tool=" + std::to_string(tool) + " motion_mm3=" + std::to_string(motion_mm3) + "\n";
}

LayerPlan ExportSession::prepare_event(const PrepareInput& input, const LayerPlan& planned)
{
    const Print& print = input.print;
    const auto& layers = input.layers;
    const LayerTools& layer_tools = input.layer_tools;
    const double print_z = input.print_z;
    // The previous event was checked at layer end. Keep runtime identity only
    // for the current canonical Z; immutable plans already own the print-wide
    // reservations, and retaining every descendant here would duplicate them.
    checked_flush_receiver_execution([&] { m_flush_receiver_execution.begin_event(); });
    // Freeze exact template bytes BEFORE registering any claims. Route choice
    // follows source revalidation/refunds below, before any normal slot can pass.
    // Automatic no-tower behavior does not require an experimental protocol.
    m_flush_receiver_toolchange_recipe = FlushReceiver::FrozenToolchangeRecipe::prepare(
        print.config().change_filament_gcode.value);
    checked_flush_receiver_execution([&] {
        m_flush_receiver_execution.freeze_recipe(m_flush_receiver_toolchange_recipe.stamp());
    });
    m_flush_receiver_reserved.clear();
    m_flush_receiver_normal_fragments.clear();
    m_flush_receiver_model_motion.clear();
    m_oriented_infill.clear();
    m_flush_receiver_program_members.clear();
    m_flush_receiver_predecessors.clear();
    m_flush_receiver_predecessor_paths.clear();
    m_flush_receiver_protections.clear();
    m_flush_receiver_protection_paths.clear();
    m_flush_receiver_frozen_tools.clear();
    m_flush_receiver_predecessor_active = false;
    m_flush_receiver_program_member_active = false;
    m_flush_receiver_frozen_tools = layer_tools.extruders;
    FlushReceiver::LayerPlan executable = planned;
    const bool invalid_window = std::any_of(executable.transitions.begin(), executable.transitions.end(),
        [&](const auto& transition) {
            return !transition.receivers.empty() &&
                !FlushReceiver::full_height_receiver_window(layer_tools, transition.new_filament_id);
        });
    // Partition validation checks every native program reservation with its
    // incoming tool, including tree protection and producer-specific proofs.
    // Failures clear every receiver before claims can be bound. A rebuilt
    // plan and the subsequent emission each validate independently.
    if (invalid_window || !FlushReceiver::validate_receiver_partitions(print, layer_tools, executable)) {
        // A partition is one physical source transaction. Refund it before any
        // original slot is withheld; never keep only its surviving fragments.
        for (auto& transition : executable.transitions) {
            transition.receivers.clear();
            transition.internal_credit_mm3 = 0.;
            transition.external_mm3 = transition.required_mm3;
        }
        executable.remainders.clear();
        BOOST_LOG_TRIVIAL(warning) << "[FLUSH_RECEIVER] invalid source partition or full-height window; refund layer z=" << print_z;
    }
    // Policy ownership and execution capability are separate. Unsupported hooks,
    // firmware retraction or custom events disable ALL internal credit but keep
    // the automatic matrix-demand ledger and ordinary complete-template route.
    // Recheck here as well: stale source plans must not survive a capability edit.
    const bool state_capable = FlushReceiver::global_eligibility(print);
    // TreeInterior roots still need their own layer seal and foundation checks.
    std::map<std::pair<const SupportLayer*, uint64_t>, bool> protection_seals;
    // Copies share immutable source geometry. Revalidate the final tree proof
    // once per prototype root/generation in this canonical-Z event, while every
    // copy still receives independent identity, flow, claim and output checks.
    using TreeProofKey = std::tuple<const PrintObject*, const SupportLayer*, const ExtrusionEntity*, size_t, uint64_t>;
    std::map<TreeProofKey, bool> tree_proofs;
    // Only copies of a native program share these geometric measurements.
    // Never cache tool flow, credit decisions or anything across prepare_event calls.
    struct RootMeasurement {
        uint64_t generation;
        double clip_mm;
        ReceiverRootMetrics metrics;
    };
    std::unordered_map<const ExtrusionEntity*, RootMeasurement> measurements;
    auto measure_member = [&](const ReceiverReservation& receiver, const ExtrusionEntity& root,
                              double clip_mm, ReceiverRootMetrics& metrics) {
        if (receiver.object->instances().size() < 2)
            return measure_receiver_root(root, clip_mm, metrics);
        const auto it = measurements.find(&root);
        if (it != measurements.end() && it->second.generation == receiver.source_generation &&
            it->second.clip_mm == clip_mm) {
            metrics = it->second.metrics;
            return true;
        }
        if (!measure_receiver_root(root, clip_mm, metrics))
            return false;
        measurements.insert_or_assign(&root, RootMeasurement{receiver.source_generation, clip_mm, metrics});
        return true;
    };
    NoWipeTowerPrintStartHistory planned_starts = input.print_start_history;
    std::map<const Layer*, PrintStartWallIndex> wall_indices;
    auto prepare_model_motion = [&](const FlushReceiver::ReceiverReservation& receiver, unsigned int tool) {
        if (receiver.kind != FlushReceiver::ReceiverKind::Skeleton ||
            !no_wipe_tower_print_start_model_eligible(*receiver.output_entity()))
            return;
        const size_t nozzle_index = resolve_flow_nozzle_index(print, tool + 1);
        const double nozzle = print.config().nozzle_diameter.get_at(nozzle_index);
        const auto width_option = nozzle_variant_option(receiver.object->config().line_width, nozzle_index);
        double width = width_option.percent ? width_option.get_abs_value(nozzle) : width_option.value;
        if (width <= 0.)
            width = Flow::auto_extrusion_width(frPerimeter, float(nozzle));
        if (!std::isfinite(width) || width <= 0.)
            return;
        auto baseline = no_wipe_tower_print_start_baseline(*receiver.output_entity(), receiver.output_entity()->first_point());
        if (!baseline)
            return;
        PreparedModelMotion motion;
        motion.entrance = no_wipe_tower_material_change_entrance(*baseline, scale_(5. * width));
        if (!motion.entrance.valid && receiver.output) {
            // A demand-sized part may be shorter than the usual five widths.
            // Wipe only along a real contiguous path in this part, without
            // adding extrusion or extending into another part's ownership.
            const auto longest_path = [&](const auto& self, const ExtrusionEntity& entity) -> double {
                if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
                    double longest = 0.;
                    for (const auto* child : collection->entities) longest = std::max(longest, self(self, *child));
                    return longest;
                }
                const auto* path = dynamic_cast<const ExtrusionPath*>(&entity);
                return path ? path->polyline.length() : 0.;
            };
            const double distance = std::min(double(scale_(5. * width)), longest_path(longest_path, *baseline));
            if (distance > SCALED_EPSILON)
                motion.entrance = no_wipe_tower_material_change_entrance(*baseline, distance);
        }
        if (!motion.entrance.valid || motion.entrance.reverse_wipe.size() < 2)
            return;
        const Point original_start = baseline->first_point();
        motion.print_start.original_start = original_start;
        motion.print_start.region_idx = receiver.region->region().print_region_id();
        const Vec2d origin = unscale(receiver.object->instances()[receiver.instance_id].shift);
        const double avoid_distance = 2. * width;
        if (!planned_starts.separated(unscale(original_start) + origin, avoid_distance)) {
            const auto candidates = no_wipe_tower_print_start_candidates(*baseline);
            const double original_clearance = no_wipe_tower_wall_clearance(
                receiver.source_layer, original_start, avoid_distance, wall_indices);
            double best_clearance = -1.;
            double best_travel = std::numeric_limits<double>::max();
            for (const auto& candidate : candidates) {
                if (candidate.start == original_start ||
                    !planned_starts.separated(unscale(candidate.start) + origin, avoid_distance))
                    continue;
                const double clearance = no_wipe_tower_wall_clearance(
                    receiver.source_layer, candidate.start, avoid_distance, wall_indices);
                const double travel = candidate.start.distance_to(motion.entrance.reverse_wipe.last_point());
                if (clearance + EPSILON < original_clearance ||
                    clearance + EPSILON < best_clearance ||
                    (std::abs(clearance - best_clearance) <= EPSILON && travel >= best_travel))
                    continue;
                auto output = no_wipe_tower_print_start_clone(*baseline, candidate, true);
                if (!output)
                    continue;
                motion.print_start.output = std::move(output);
                motion.rotated = true;
                best_clearance = clearance;
                best_travel = travel;
            }
        }
        if (!motion.print_start.output) {
            // Freeze the baseline as well: parking must not become a new
            // nearest-neighbor reference which silently reorders this root.
            baseline->set_reverse();
            if (auto* collection = dynamic_cast<ExtrusionEntityCollection*>(baseline.get())) {
                collection->no_sort = true;
                for (ExtrusionEntity* child : collection->entities)
                    child->set_reverse();
            }
            motion.print_start.output = std::move(baseline);
        }
        planned_starts.remember(unscale(motion.print_start.output->first_point()) + origin);
        m_flush_receiver_model_motion.emplace(receiver.key(), std::move(motion));
    };
    const bool has_partitions = !executable.remainders.empty() || std::any_of(
        executable.transitions.begin(), executable.transitions.end(), [](const auto& transition) {
            return std::any_of(transition.receivers.begin(), transition.receivers.end(), [](const auto& r) {
                return bool(r.output) || r.previous_part || r.support_member_begin != 0;
            });
        });
    bool rejected_partition_source = false;
    bool refunded_incomplete_transition = false;
    for (auto& transition : executable.transitions) {
        auto accepted = transition.receivers.begin();
        double credit = 0.;
        for (auto& receiver : transition.receivers) {
            std::vector<FlushReceiver::PredecessorExecutionRequirement> predecessors;
            std::vector<FlushReceiverPathKey> predecessor_paths;
            std::vector<FlushReceiver::ProtectionExecutionRequirement> protections;
            std::vector<FlushReceiverPathKey> protection_paths;
            std::vector<FlushReceiver::ReceiverKey> physical_members;
            const bool tree_program = receiver.support_source == FlushReceiver::SupportReceiverSource::TreeProgram;
            const bool organic_composite = tree_program && receiver.support_layer &&
                receiver.support_layer->tree_receiver_metadata &&
                receiver.support_layer->tree_receiver_metadata->resolved_style == smsTreeOrganic;
            const bool organic_program = receiver.support_source == FlushReceiver::SupportReceiverSource::OrganicShellProgram;
            const bool base_program = flush_receiver_is_base_program(receiver.support_source);
            const bool support_program = FlushReceiver::is_support_program_source(receiver.support_source);
            const EventLayer* source_event = nullptr;
            for (const EventLayer& event : layers)
                if (event.original_object == receiver.object || event.object() == receiver.object) {
                    const Layer* actual_source = receiver.kind == FlushReceiver::ReceiverKind::SupportBody ?
                        static_cast<const Layer*>(event.support_layer) : event.object_layer;
                    if (actual_source == receiver.source_layer) {
                        source_event = &event;
                        break;
                    }
                }

            // Runtime exclusion makes even correctly tagged paths conditional.
            // Do not spend their capacity: the complete external template is the
            // safe fallback, and normal geometry keeps its existing skip labels.
            bool valid = state_capable && !input.exclude_objects && source_event != nullptr && receiver.object != nullptr &&
                !receiver.object->zaa_slice_decision().is_supported() &&
                receiver.object_id < print.objects().size() && print.objects()[receiver.object_id] == receiver.object &&
                receiver.instance_id < receiver.object->instances().size() &&
                receiver.source_layer != nullptr && receiver.entity != nullptr &&
                receiver.source_layer_id == receiver.source_layer->id() &&
                std::abs(transition.print_z - print_z) <= EPSILON &&
                std::abs(receiver.source_layer->print_z - print_z) <= EPSILON &&
                std::isfinite(receiver.credit_mm3) && receiver.credit_mm3 > 0. &&
                std::isfinite(receiver.expected_print_mm3) &&
                receiver.expected_print_mm3 + 1e-6 >= receiver.credit_mm3;
            if (valid) {
                const auto selection = no_tower_receiver_selection(print.config(), receiver.object->config());
                valid = receiver.kind == FlushReceiver::ReceiverKind::SupportBody ?
                    selection.support : selection.model_enabled();
            }
            if (valid && !support_program)
                valid = receiver.support_members.empty() && receiver.support_program_fingerprint == 0 &&
                    receiver.support_program_id == std::numeric_limits<size_t>::max();
            if (valid && receiver.kind == FlushReceiver::ReceiverKind::SupportBody) {
                valid = receiver.support_layer == source_event->support_layer &&
                    receiver.source_layer == receiver.support_layer && source_event->object_layer != nullptr;
                if (valid) {
                    const auto& fills = receiver.support_layer->support_fills;
                    // The anchor is the first member of either program type.
                    // Check its full role once here, and every other member below.
                    valid = receiver.source_entity_index < fills.entities.size() &&
                        fills.entities[receiver.source_entity_index] == receiver.entity &&
                        flush_receiver_has_only_role(*receiver.entity, erSupportMaterial, support_program);
                    if (valid && tree_program) {
                        // Whole-region programs are a separate qualification
                        // contract, never ordinary BodyInfill or an interior
                        // with its same walls also listed as old-tool receipts.
                        valid = receiver.source_generation != 0 && receiver.support_program_fingerprint != 0 &&
                            receiver.support_program_id != std::numeric_limits<size_t>::max() &&
                            !receiver.support_members.empty();
                        const TreeReceiverProgram* program = valid ? FlushReceiver::tree_receiver_program(
                            *receiver.support_layer, receiver.support_program_id, receiver.source_generation) : nullptr;
                        valid = valid && program != nullptr &&
                            program->geometry_fingerprint == receiver.support_program_fingerprint &&
                            receiver.support_member_begin < program->members.size() &&
                            receiver.support_members.size() <= program->members.size() - receiver.support_member_begin &&
                            program->external_predecessors.size() == receiver.tree_predecessors.size() &&
                            receiver.source_entity_index == receiver.support_members.front().root_index &&
                            receiver.entity == receiver.support_members.front().entity;
                        std::set<size_t> member_roots;
                        for (size_t index = 0; valid && index < receiver.support_members.size(); ++index) {
                            const auto& member = receiver.support_members[index];
                            const auto& expected = program->members[receiver.support_member_begin + index];
                            valid = member.root_index < fills.entities.size() && member.entity != nullptr &&
                                member_roots.insert(member.root_index).second &&
                                fills.entities[member.root_index] == member.entity &&
                                member.root_index == expected.root_index && member.entity == expected.entity &&
                                member.geometry_fingerprint != 0 && member.geometry_fingerprint == expected.geometry_fingerprint &&
                                fills.support_flush_source(member.root_index) == expected.source &&
                                member.is_wall == (expected.source == SupportFlushPathSource::TreeBranchShell) &&
                                (expected.source == SupportFlushPathSource::TreeBranchShell ||
                                 expected.source == SupportFlushPathSource::TreeBodyInfill ||
                                 (organic_composite && expected.source == SupportFlushPathSource::OrganicContour)) &&
                                (index == 0 || flush_receiver_has_only_role(*member.entity, erSupportMaterial, true));
                            if (valid) {
                                // Physical support identity belongs to its ONE
                                // source container. Program/region/category must
                                // not make an already owned root look available.
                                auto key = receiver.key();
                                key.region_id = 0;
                                key.source_entity_index = member.root_index;
                                physical_members.push_back(key);
                            }
                        }
                        std::set<size_t> predecessor_roots;
                        for (const auto& predecessor : receiver.tree_predecessors) {
                            if (!valid) break;
                            const auto expected = std::find_if(program->external_predecessors.begin(), program->external_predecessors.end(),
                                [&](const TreeReceiverPredecessor& item) { return item.root_index == predecessor.root_index; });
                            valid = predecessor.root_index < fills.entities.size() && predecessor.entity != nullptr &&
                                member_roots.count(predecessor.root_index) == 0 &&
                                predecessor_roots.insert(predecessor.root_index).second &&
                                fills.entities[predecessor.root_index] == predecessor.entity &&
                                fills.support_flush_source(predecessor.root_index) == SupportFlushPathSource::TreeBranchShell &&
                                predecessor.source_generation == receiver.source_generation &&
                                predecessor.original_extruder < input.config.filament_diameter.size() &&
                                predecessor.original_extruder != transition.new_filament_id &&
                                expected != program->external_predecessors.end() &&
                                expected->geometry_fingerprint == predecessor.geometry_fingerprint;
                        }
                    } else if (valid && base_program) {
                        // Bind this instance to the same typed producer and
                        // member range checked by validate_receiver_partitions.
                        valid = receiver.source_generation != 0 && receiver.support_program_fingerprint != 0 &&
                            receiver.support_program_id != std::numeric_limits<size_t>::max() &&
                            !receiver.support_members.empty() && receiver.tree_predecessors.empty() &&
                            receiver.tree_protection_window.source_generation == 0 &&
                            receiver.tree_protection_window.geometry_fingerprint == 0 &&
                            receiver.tree_protection_window.roots.empty();
                        const NativeSupportProgram* program = !valid ? nullptr : organic_program ?
                            FlushReceiver::organic_support_program(*receiver.support_layer, receiver.support_program_id, receiver.source_generation) :
                            FlushReceiver::ordinary_support_program(*receiver.support_layer, receiver.support_program_id, receiver.source_generation);
                        valid = valid && program != nullptr &&
                            program->producer == (organic_program ? NativeSupportProducer::OrganicTreeBase : NativeSupportProducer::OrdinaryBase) &&
                            (!organic_program || (receiver.support_member_begin == 0 && receiver.support_members.size() == program->members.size())) &&
                            program->geometry_fingerprint == receiver.support_program_fingerprint &&
                            receiver.support_member_begin < program->members.size() &&
                            receiver.support_members.size() <= program->members.size() - receiver.support_member_begin &&
                            receiver.source_entity_index == receiver.support_members.front().root_index &&
                            receiver.entity == receiver.support_members.front().entity;
                        std::set<size_t> member_roots;
                        for (size_t index = 0; valid && index < receiver.support_members.size(); ++index) {
                            const auto& member = receiver.support_members[index];
                            const auto& expected = program->members[receiver.support_member_begin + index];
                            valid = member.root_index < fills.entities.size() && member.entity != nullptr &&
                                member_roots.insert(member.root_index).second &&
                                fills.entities[member.root_index] == member.entity &&
                                member.root_index == expected.root_index && member.entity == expected.entity &&
                                member.geometry_fingerprint != 0 && member.geometry_fingerprint == expected.geometry_fingerprint &&
                                expected.source == (organic_program ? SupportFlushPathSource::OrganicContour : SupportFlushPathSource::BodyShell) &&
                                fills.support_flush_source(member.root_index) == expected.source && !member.is_wall &&
                                (index == 0 || flush_receiver_has_only_role(*member.entity, erSupportMaterial, true));
                            if (valid) {
                                auto key = receiver.key();
                                key.region_id = 0;
                                key.source_entity_index = member.root_index;
                                physical_members.push_back(key);
                            }
                        }
                    } else if (valid && receiver.support_source == FlushReceiver::SupportReceiverSource::TreeInterior) {
                        // Tree credit is never represented as ordinary BodyInfill.
                        // The finalizer has already bound this root and its proof
                        // after simplify/ZAA. Export only revalidates that immutable
                        // generation, provenance, dependency and geometry contract.
                        valid = receiver.source_generation != 0 &&
                            fills.support_flush_source(receiver.source_entity_index) == SupportFlushPathSource::TreeBodyInfill;
                        if (valid) {
                            const auto seal_key = std::make_pair(receiver.support_layer, receiver.source_generation);
                            auto seal = protection_seals.find(seal_key);
                            if (seal == protection_seals.end())
                                seal = protection_seals.emplace(seal_key, FlushReceiver::validate_tree_protection_metadata(
                                    *receiver.support_layer, receiver.source_generation)).first;
                            valid = seal->second && FlushReceiver::validate_tree_protection_reservation(
                                print, layer_tools, receiver, transition.new_filament_id, true);
                        }
                        if (valid) {
                            const TreeProofKey proof_key {receiver.object, receiver.support_layer, receiver.entity,
                                                          receiver.source_entity_index, receiver.source_generation};
                            auto proof = tree_proofs.find(proof_key);
                            if (proof == tree_proofs.end()) {
                                const bool supported = FlushReceiver::evaluate_tree_support_foundation(
                                    *receiver.object, *receiver.support_layer, receiver.source_entity_index,
                                    receiver.source_generation) == FlushReceiver::FoundationResult::Supported;
                                proof = tree_proofs.emplace(proof_key, supported).first;
                            }
                            valid = proof->second;
                        }
                        if (valid) {
                            // Static geometry readiness is not normal-output
                            // completion. Bind the COMPLETE finalizer list now;
                            // receipts are checked only at the incoming template.
                            const auto* descriptor = FlushReceiver::tree_receiver_descriptor(
                                *receiver.support_layer, receiver.source_entity_index);
                            valid = descriptor != nullptr &&
                                descriptor->predecessors.size() == receiver.tree_predecessors.size();
                            std::set<size_t> unique_roots;
                            for (const auto& predecessor : receiver.tree_predecessors) {
                                if (!valid)
                                    break;
                                const auto expected = std::find_if(descriptor->predecessors.begin(), descriptor->predecessors.end(),
                                    [&](const TreeReceiverPredecessor& item) { return item.root_index == predecessor.root_index; });
                                valid = predecessor.root_index < fills.entities.size() &&
                                    predecessor.root_index != receiver.source_entity_index &&
                                    unique_roots.insert(predecessor.root_index).second &&
                                    fills.entities[predecessor.root_index] == predecessor.entity && predecessor.entity != nullptr &&
                                    fills.support_flush_source(predecessor.root_index) == SupportFlushPathSource::TreeBranchShell &&
                                    predecessor.source_generation == receiver.source_generation &&
                                    predecessor.original_extruder == receiver.original_extruder &&
                                    predecessor.original_extruder < input.config.filament_diameter.size() &&
                                    predecessor.original_extruder != transition.new_filament_id &&
                                    expected != descriptor->predecessors.end() &&
                                    expected->geometry_fingerprint == predecessor.geometry_fingerprint;
                            }
                        }
                    } else if (valid) {
                        valid = receiver.support_source == FlushReceiver::SupportReceiverSource::Ordinary && receiver.source_generation == 0 &&
                            receiver.tree_protection_window.source_generation == 0 &&
                            receiver.tree_protection_window.geometry_fingerprint == 0 && receiver.tree_protection_window.roots.empty() &&
                            receiver.tree_predecessors.empty() &&
                            // Local dependency windows were batch-validated above,
                            // before any receiver could withhold a native path.
                            fills.support_flush_source(receiver.source_entity_index) == SupportFlushPathSource::BodyInfill;
                    }
                }
            } else if (valid) {
                valid = !support_program && receiver.support_source == FlushReceiver::SupportReceiverSource::Ordinary && receiver.source_generation == 0 &&
                    receiver.tree_predecessors.empty() && receiver.tree_protection_window.source_generation == 0 &&
                    receiver.tree_protection_window.geometry_fingerprint == 0 && receiver.tree_protection_window.roots.empty() &&
                    receiver.region != nullptr &&
                    receiver.source_layer == source_event->object_layer &&
                    std::find(receiver.source_layer->regions().begin(), receiver.source_layer->regions().end(), receiver.region) !=
                        receiver.source_layer->regions().end();
                if (valid) {
                    const auto& fills = receiver.region->fills.entities;
                    valid = receiver.source_entity_index < fills.size() &&
                        fills[receiver.source_entity_index] == receiver.entity &&
                        receiver.region->region().print_region_id() < print.num_print_regions() &&
                        flush_receiver_has_only_role(*receiver.entity, erInternalInfill) &&
                        FlushReceiver::model_receiver_is_full_height(layer_tools, *receiver.region) &&
                        layer_tools.sparse_infill_filament(*receiver.region) == receiver.original_extruder;
                }
            }
            if (valid) {
                // These settings have disjoint owners. Object overrides cannot
                // change them. A regionless support program uses the default
                // region for both flow and seam clipping, just as in planning.
                const auto& config = print.config();
                const auto& region = receiver.kind == FlushReceiver::ReceiverKind::SupportBody ?
                    print.default_region_config() : receiver.region->region().config();
                const double flow_ratio = region.print_flow_ratio.value *
                    config.filament_flow_ratio.get_at(transition.new_filament_id);
                const double diameter = config.filament_diameter.get_at(transition.new_filament_id);
                const double incoming_area = PI * diameter * diameter * .25;
                // Flow edits invalidate BOTH nominal output and its conservative
                // credit. Programs additionally account for native Loop clipping;
                // they never reuse the untrimmed closed polygon as real capacity.
                if (support_program) {
                    const size_t nozzle = get_physical_nozzle_index(config, transition.new_filament_id);
                    const double maximum_clip = region.seam_gap.get_abs_value(config.nozzle_diameter.get_at(nozzle));
                    double nominal_sum = 0., credit_sum = 0.;
                    valid = std::isfinite(flow_ratio) && flow_ratio > 0. &&
                        std::isfinite(maximum_clip) && maximum_clip >= 0.;
                    for (const auto& member : receiver.support_members) {
                        if (!valid) break;
                        FlushReceiver::ReceiverRootMetrics metrics;
                        valid = measure_member(receiver, *member.entity, maximum_clip, metrics);
                        const double nominal = metrics.nominal_mm3 * flow_ratio;
                        const double available = FlushReceiver::receiver_available_credit_after_clipping_mm3(
                            nominal, (metrics.seam_clip_loss_mm3 + metrics.xy_rounding_loss_mm3) * flow_ratio, metrics.e_quantization_steps, incoming_area);
                        valid = valid && std::isfinite(nominal) && nominal > 0. && available > 0. &&
                            std::isfinite(member.expected_print_mm3) &&
                            std::abs(nominal - member.expected_print_mm3) <= std::max(1e-5, nominal * 1e-5) &&
                            std::isfinite(member.available_credit_mm3) && member.available_credit_mm3 >= 0. &&
                            member.available_credit_mm3 <= available + 1e-7 &&
                            std::isfinite(member.credit_mm3) && member.credit_mm3 >= 0. &&
                            member.credit_mm3 <= member.available_credit_mm3 + 1e-7;
                        nominal_sum += nominal;
                        credit_sum += member.credit_mm3;
                    }
                    valid = valid &&
                        std::abs(nominal_sum - receiver.expected_print_mm3) <= std::max(1e-5, nominal_sum * 1e-5) &&
                        std::abs(credit_sum - receiver.credit_mm3) <= 1e-6;
                } else {
                    const double volume = FlushReceiver::receiver_motion_volume(*receiver.output_entity()) * flow_ratio;
                    size_t quantization_steps = 0;
                    valid = std::isfinite(volume) && volume > 0. &&
                        std::abs(volume - receiver.expected_print_mm3) <= std::max(1e-5, volume * 1e-5) &&
                        flush_receiver_quantization_steps(*receiver.output_entity(), quantization_steps) &&
                        receiver.credit_mm3 <= FlushReceiver::receiver_available_credit_mm3(
                            volume - FlushReceiver::receiver_motion_rounding_loss(*receiver.output_entity()) * flow_ratio, quantization_steps, incoming_area) + 1e-7;
                }
            }

            std::vector<FlushReceiverPathKey> paths;
            std::vector<size_t> path_members;
            if (valid) {
                // All local paths share this object, instance and source layer.
                // Keep the full tuple for conflicts with other claims in the event.
                const auto path_key = [&](const ExtrusionEntity* entity) {
                    return FlushReceiverPathKey{receiver.object, receiver.instance_id, receiver.source_layer, entity};
                };
                const auto collect = [&](const auto& self, const ExtrusionEntity* entity, auto& output) -> void {
                    output.push_back(path_key(entity));
                    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(entity))
                        for (const ExtrusionEntity* child : collection->entities)
                            self(self, child, output);
                };
                // Bind every receipt, even when an earlier claim already bound
                // the same immutable subtree. Only its path index is shared.
                const auto bind_dependencies = [&](const auto& roots, auto& requirements,
                                                   const auto& bound, auto& output) {
                    requirements.reserve(roots.size());
                    for (const auto& root : roots) {
                        requirements.push_back({{receiver.object_id, receiver.instance_id, receiver.source_layer_id,
                            root.root_index, root.source_generation}, root.geometry_fingerprint, root.original_extruder});
                        if (bound.find(path_key(root.entity)) == bound.end())
                            collect(collect, root.entity, output);
                    }
                };
                bind_dependencies(receiver.tree_predecessors, predecessors,
                                  m_flush_receiver_predecessor_paths, predecessor_paths);
                bind_dependencies(receiver.tree_protection_window.roots, protections,
                                  m_flush_receiver_protection_paths, protection_paths);
                if (support_program) {
                    paths.reserve(receiver.support_members.size());
                    path_members.reserve(receiver.support_members.size());
                    for (size_t index = 0; index < receiver.support_members.size(); ++index) {
                        collect(collect, receiver.support_members[index].entity, paths);
                        path_members.resize(paths.size(), index);
                    }
                } else
                    collect(collect, receiver.output_entity(), paths);

                // Check each local dependency against the output set once,
                // including aliases hidden inside a flattened collection.
                std::unordered_set<const ExtrusionEntity*> unique_paths;
                if (paths.size() > 1)
                    unique_paths.reserve(paths.size());
                for (const auto& path : paths) {
                    if ((paths.size() > 1 && !unique_paths.insert(std::get<3>(path)).second) ||
                        m_flush_receiver_reserved.count(path) ||
                        m_flush_receiver_predecessor_paths.count(path) ||
                        m_flush_receiver_protection_paths.count(path)) {
                        valid = false;
                        break;
                    }
                }
                const auto conflicts = [&](const FlushReceiverPathKey& path) {
                    const auto* entity = std::get<3>(path);
                    return (paths.size() == 1 ? std::get<3>(paths.front()) == entity : unique_paths.count(entity) != 0) ||
                        m_flush_receiver_reserved.count(path) != 0;
                };
                valid = valid && std::none_of(protection_paths.begin(), protection_paths.end(), conflicts) &&
                    std::none_of(predecessor_paths.begin(), predecessor_paths.end(), conflicts);
            }
            if (valid) {
                const bool claimed = checked_flush_receiver_execution([&] {
                    if (support_program) {
                        return m_flush_receiver_execution.claim_program(receiver.key(),
                            FlushReceiver::ExecutionTransitionKey::from(transition), physical_members, predecessors, protections);
                    }
                    return m_flush_receiver_execution.claim(receiver.key(), FlushReceiver::ExecutionTransitionKey::from(transition), predecessors, protections);
                });
                if (!claimed)
                    throw Slic3r::SlicingError("A flush receiver group was reserved more than once in one canonical-Z event.");
                for (size_t index = 0; index < paths.size(); ++index) {
                    m_flush_receiver_reserved.emplace(paths[index], receiver.key());
                    if (support_program)
                        m_flush_receiver_program_members.emplace(paths[index], path_members[index]);
                }
                m_flush_receiver_predecessor_paths.insert(predecessor_paths.begin(), predecessor_paths.end());
                for (size_t index = 0; index < predecessors.size(); ++index) {
                    const auto& predecessor = receiver.tree_predecessors[index];
                    m_flush_receiver_predecessors.emplace(FlushReceiverPathKey{receiver.object, receiver.instance_id,
                        receiver.source_layer, predecessor.entity}, predecessors[index]);
                }
                m_flush_receiver_protection_paths.insert(protection_paths.begin(), protection_paths.end());
                for (size_t index = 0; index < protections.size(); ++index) {
                    const auto& protection = receiver.tree_protection_window.roots[index];
                    m_flush_receiver_protections.emplace(FlushReceiverPathKey{receiver.object, receiver.instance_id,
                        receiver.source_layer, protection.entity}, protections[index]);
                }
                credit += receiver.credit_mm3;
                // Compact the working copy in order without duplicating its
                // member and protection lists a second time.
                if (&*accepted != &receiver)
                    *accepted = std::move(receiver);
                ++accepted;
            } else {
                rejected_partition_source = rejected_partition_source || has_partitions;
                BOOST_LOG_TRIVIAL(warning) << "[FLUSH_RECEIVER] fallback external z=" << print_z
                    << " old=" << transition.old_filament_id << " new=" << transition.new_filament_id
                    << " instance=" << receiver.instance_id << " source=" << receiver.source_entity_index
                    << " returned_mm3=" << receiver.credit_mm3;
            }
        }
        transition.receivers.erase(accepted, transition.receivers.end());
        transition.internal_credit_mm3 = credit;
        transition.external_mm3 = std::max(transition.external_min_mm3,
                                          std::max(0., transition.required_mm3 - credit));
        if (!transition.receivers.empty() && !transition.full_internal_coverage()) {
            transition.receivers.clear();
            transition.internal_credit_mm3 = 0.;
            transition.external_mm3 = std::max(transition.required_mm3, transition.external_min_mm3);
            refunded_incomplete_transition = true;
        }
        // Refunds are finished. Freeze the complete-Q/internal versus external
        // complete-template choice before an earlier original-tool slot can be
        // withheld. A later proof failure must abort the temporary export.
        const auto route = checked_flush_receiver_execution([&] {
            return FlushReceiver::select_toolchange_route(transition.required_mm3,
                transition.external_mm3, transition.internal_credit_mm3, transition.receivers.size());
        });
        checked_flush_receiver_execution([&] {
            m_flush_receiver_execution.freeze_route(FlushReceiver::ExecutionTransitionKey::from(transition), route);
        });
        // Optional copies are prepared before any original slot or template
        // can execute. Unsupported shapes/short roots retain the old entrance.
        if (route == FlushReceiver::ToolchangeRoute::InternalFullCoverage && !transition.receivers.empty())
            prepare_model_motion(transition.receivers.front(), transition.new_filament_id);
        BOOST_LOG_TRIVIAL(info) << "[FLUSH_RECEIVER] plan z=" << print_z
            << " old=" << transition.old_filament_id << " new=" << transition.new_filament_id
            << " occurrence=" << transition.occurrence << " required_mm3=" << transition.required_mm3
            << " external_mm3=" << transition.external_mm3
            << " support_credit_mm3=" << transition.support_credit_mm3()
            << " skeleton_credit_mm3=" << transition.skeleton_credit_mm3();
    }
    if (rejected_partition_source) {
        // No motion or normal withholding has begun. A partially rejected
        // partition must return ALL original paths to normal printing; keeping
        // a later fragment and replacing only its suffix would lose the gap.
        for (auto& transition : executable.transitions) {
            transition.receivers.clear();
            transition.internal_credit_mm3 = 0.;
            transition.external_mm3 = std::max(transition.required_mm3, transition.external_min_mm3);
        }
        executable.remainders.clear();
        m_flush_receiver_execution.reset_export();
        return prepare_event(input, executable);
    }
    if (refunded_incomplete_transition) {
        // No source slot has passed. Rebuild every claim/protection map so a
        // valid subset of a failed event cannot withhold ordinary geometry.
        m_flush_receiver_execution.reset_export();
        return prepare_event(input, executable);
    }
    // A sortable model collection may be flattened by Region::append. Bind
    // native remainder replacements to both the original root and descendants.
    std::map<FlushReceiverPathKey, std::vector<const FlushReceiver::ReceiverReservation*>> fragments;
    for (const auto& transition : executable.transitions)
        for (const auto& receiver : transition.receivers)
            if (receiver.output)
                fragments[{receiver.object, receiver.instance_id, receiver.source_layer, receiver.entity}].push_back(&receiver);
    for (const auto& entry : fragments) {
        const auto& parts = entry.second;
        const auto& first = *parts.front();
        std::vector<std::pair<double, double>> intervals;
        bool allow_support_cut = false;
        std::vector<FlushReceiver::ReceiverKey> claims;
        for (const auto* part : parts) {
            intervals.emplace_back(part->source_begin_mm3, part->source_end_mm3);
            allow_support_cut = allow_support_cut || part->ordinary_partial;
            claims.push_back(part->key());
        }
        std::sort(intervals.begin(), intervals.end());
        const auto bind = [&](const auto& self, const ExtrusionEntity* source, double position) -> double {
            FlushReceiverNormalFragment normal;
            normal.claims = claims;
            const double volume = FlushReceiver::receiver_motion_volume(*source);
            std::vector<std::pair<double, double>> local;
            for (const auto& interval : intervals) {
                const double begin = std::max(position, interval.first), end = std::min(position + volume, interval.second);
                if (end > begin) local.emplace_back(interval.first <= position ? 0. : begin - position,
                    interval.second >= position + volume ? volume : end - position);
            }
            normal.output = FlushReceiver::receiver_source_complement(*source, local, allow_support_cut);
            m_flush_receiver_normal_fragments.emplace(
                FlushReceiverPathKey{first.object, first.instance_id, first.source_layer, source}, std::move(normal));
            if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(source)) {
                for (const auto* child : collection->entities)
                    position += self(self, child, position);
            }
            return volume;
        };
        bind(bind, first.entity, 0.);
    }
    return executable;
}

} // namespace Slic3r::FlushReceiver
