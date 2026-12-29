#ifndef slic3r_FDM_FlushReceiver_Plan_hpp_
#define slic3r_FDM_FlushReceiver_Plan_hpp_

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Slic3r {
class ExtrusionEntity;
class Layer;
class LayerRegion;
class LayerTools;
class PrintConfig;
struct LockedZagSkeletonMetrics;
enum InfillPattern : int;
class PrintObject;
class SupportLayer;

class Print;
class ToolOrdering;

// Internal admission policy, deliberately independent of user configuration.
// NativeResearch reassigns complete, unchanged native tree programs for physical
// research. It waives coarse cooling/reinforcement hints only; small sections,
// explicit insufficient bearing, missing evidence, source identity, native order,
// protected tool windows, executed volume and exactly-once output remain gated.
// StrictGeometry retains the independent deposited-foundation proof.
enum class TreeProgramAdmission : std::uint8_t { StrictGeometry, NativeResearch };

inline bool tree_program_uses_native_receipt(TreeProgramAdmission admission) noexcept
{
    return admission == TreeProgramAdmission::NativeResearch;
}

constexpr TreeProgramAdmission production_tree_program_admission() noexcept
{
    return TreeProgramAdmission::NativeResearch;
    //return TreeProgramAdmission::StrictGeometry;
}

namespace FlushReceiver {

// Receiver identities and planning ledger.

/// Usage is orthogonal to geometric extrusion roles and their speed/flow rules.
enum class ReceiverKind { SupportBody, Skeleton };

/// Support purpose remains a single preview/statistics category. Source class
/// selects the qualification contract without giving native programs a second budget
/// or changing stable reservation identity and ordinary extrusion roles.
enum class SupportReceiverSource { Ordinary, TreeInterior, TreeProgram, OrdinaryShellProgram, OrganicShellProgram };

// Source qualification remains type-specific. Only the execution protocol is
// shared: every native direct root is owned, skipped and emitted as one member,
// including mandatory tails that receive no credit from this particular event.
inline bool is_support_program_source(SupportReceiverSource source) noexcept
{
    return source == SupportReceiverSource::TreeProgram ||
           source == SupportReceiverSource::OrdinaryShellProgram ||
           source == SupportReceiverSource::OrganicShellProgram;
}

inline bool is_tree_receiver_source(SupportReceiverSource source) noexcept
{
    return source == SupportReceiverSource::TreeInterior ||
           source == SupportReceiverSource::TreeProgram ||
           source == SupportReceiverSource::OrganicShellProgram;
}

/// First rejected qualification stage, counted where the planner already does
/// the work. Counts are checks, not unique groups: a source may be considered
/// at several canonical events or for several incoming tools and instances.
/// Keeping only fixed counters avoids allocating diagnostic data per path.
enum class QualificationReason {
    EventWithoutModel,
    EventLegacyOverride,
    EventMixedTools,
    TransitionMixedLowerSublayer,
    SkeletonMixedSublayer,
    EventCustomCode,
    EventWithoutTransition,
    ObjectZaa,
    SupportFixedFilament,
    SupportRaft,
    SupportTypeStyle,
    SupportLayerMissing,
    SupportModelLayerMissing,
    SupportFirstLayer,
    SupportInvalidLayer,
    SupportEmpty,
    SupportOriginalToolMissing,
    SupportInterfaceWindow,
    SupportProtectedSource,
    SupportImpureGroup,
    FoundationUnavailable,
    FoundationZContact,
    FoundationCoverage,
    SupportVolume,
    SupportFlow,
    TreeStyle,
    TreeMetadataMissing,
    TreeDependency,
    TreeSmallCrossSection,
    TreeInsufficientBearing,
    TreeCoolingObligation,
    TreeStructuralObligation,
    TreeOrderedDependency,
    TreeUnknownDependency,
    TreeIdentityBinding,
    TreeMixedIroning,
    TreeProtectionIdentity,
    TreeRegionProtectionWindow,
    TreeGlobalProtectionWindow,
    TreePredecessorIdentity,
    TreePredecessorToolOrder,
    TreeFoundationMissing,
    TreeFoundationZContact,
    TreeFoundationCoverage,
    TreeNoInfill,
    SkeletonModelLayerMissing,
    SkeletonProtectedLayer,
    SkeletonUnusedSkin,
    SkeletonRegion,
    SkeletonOriginalToolMissing,
    SkeletonImpureGroup,
    SkeletonEmpty,
    SkeletonVolume,
    SkeletonFlow,
    TransitionMaterial,
    TransitionFlow,
    TransitionDemandFloor,
    CandidateToolWindow,
    CandidateMaterial,
    CandidateInterfaceMaterial,
    CandidateVolume,
    CandidateAlreadyReserved,
    OrdinaryProgramIdentity,
    OrdinaryProgramMembers,
    OrdinaryProgramMixedIroning,
    OrganicProgramIdentity,
    OrganicProgramMembers,
    OrganicProgramMixedIroning,
    Count
};

struct QualificationAudit {
    std::array<std::size_t, static_cast<std::size_t>(QualificationReason::Count)> counts{};
    void record(QualificationReason reason) { ++counts[static_cast<std::size_t>(reason)]; }
    std::size_t count(QualificationReason reason) const { return counts[static_cast<std::size_t>(reason)]; }
    void merge(const QualificationAudit& other);
};

/// Stable value identity within one immutable ToolOrdering generation. Region
/// identity is necessary because model entity indices restart in each region.
/// Numeric ordering avoids pointer-dependent allocation and shares prototype
/// geometry between instances without sharing their reservation state.
struct ReceiverKey {
    std::size_t object_id = 0;
    std::size_t instance_id = 0;
    std::size_t source_layer_id = 0;
    std::size_t region_id = 0;
    std::size_t source_entity_index = 0;
    ReceiverKind kind = ReceiverKind::SupportBody;
    std::size_t fragment_id = 0;
    bool operator<(const ReceiverKey& rhs) const
    {
        return std::tie(object_id, instance_id, source_layer_id, region_id, source_entity_index, kind, fragment_id) <
               std::tie(rhs.object_id, rhs.instance_id, rhs.source_layer_id, rhs.region_id, rhs.source_entity_index, rhs.kind, rhs.fragment_id);
    }
};

/// A protected same-island wall that must complete normally before incoming
/// flushing can use the dependent interior. Object, instance and source layer
/// come from the enclosing receiver. This proof never contributes capacity or
/// becomes a receiver: export must verify the exact generation, geometry and
/// actual original tool before emitting the dependent group.
struct TreePredecessorReservation {
    std::size_t root_index = std::numeric_limits<std::size_t>::max();
    const ExtrusionEntity* entity = nullptr;
    std::uint64_t source_generation = 0;
    std::uint64_t geometry_fingerprint = 0;
    unsigned int original_extruder = std::numeric_limits<unsigned int>::max();
};

/// One protected contact/interface/transition root whose normal output must
/// NOT start before this receiver. The tool is its earliest possible original
/// dispatch, not necessarily its only tool (a mixed root can have several native
/// passes). Object, instance and source layer come from the enclosing receiver.
struct TreeProtectionRootReservation {
    std::size_t root_index = std::numeric_limits<std::size_t>::max();
    const ExtrusionEntity* entity = nullptr;
    std::uint64_t source_generation = 0;
    std::uint64_t geometry_fingerprint = 0;
    unsigned int original_extruder = std::numeric_limits<unsigned int>::max();
};

/// Complete immutable protection recipe for one proven region component, or
/// the original whole-layer fallback when region relationships are uncertain.
/// Nonzero generation/fingerprint remain mandatory for an EMPTY root set:
/// absence of metadata is never evidence that no protected path is related.
/// Normal support and skeleton keep the default zero-valued, unused recipe.
struct TreeProtectionWindowReservation {
    std::uint64_t source_generation = 0;
    std::size_t region_index = std::numeric_limits<std::size_t>::max();
    std::size_t component_id = std::numeric_limits<std::size_t>::max();
    bool region_scoped = false;
    std::uint64_t geometry_fingerprint = 0;
    std::vector<TreeProtectionRootReservation> roots;
};

/// One WHOLE native direct-child root in an ordered support program.
/// Members are assigned once, in native order. Unused final members join the
/// last assigned part as zero-credit structural output.
/// available_credit_mm3 is the conservative incoming-flow-adjusted bound;
/// credit_mm3 is its event-local assignment, never capacity for another event.
struct SupportProgramMemberReservation {
    std::size_t root_index = std::numeric_limits<std::size_t>::max();
    const ExtrusionEntity* entity = nullptr;
    std::uint64_t geometry_fingerprint = 0;
    double expected_print_mm3 = 0.;
    double available_credit_mm3 = 0.;
    double credit_mm3 = 0.;
    bool is_wall = false;
};

/// Borrowed source plus an optional owned output fragment. Pointers are valid until the
/// owning ToolOrdering is rebuilt. Export validates container/index membership
/// before discounting external purge. No source extrusion is deleted or edited.
/// expected_print_mm3 is this part's effective positive extrusion;
/// credit_mm3 is only the part assigned to this particular cleaning demand.
struct ReceiverReservation {
    ReceiverKind kind = ReceiverKind::SupportBody;
    SupportReceiverSource support_source = SupportReceiverSource::Ordinary;
    // Finalized native programs and tree descriptors are bound to an immutable
    // generation. Legacy single-root ordinary support and skeleton leave zero.
    std::uint64_t source_generation = 0;
    // Local support windows bind the native guard snapshot, including BodyInfill.
    // Zero retains the legacy conservative whole-layer window.
    std::uint64_t support_dependency_generation = 0;
    // A program part owns a consecutive range of complete native roots.
    // Keep native roots and their order; the anchor only identifies the claim.
    std::size_t support_program_id = std::numeric_limits<std::size_t>::max();
    std::uint64_t support_program_fingerprint = 0;
    std::vector<SupportProgramMemberReservation> support_members;
    // Empty for independent V1-A interiors and all non-tree adapters. These
    // generation-local recipes survive per-instance expansion and ledger copies,
    // while completion receipts remain export-local and instance-specific.
    std::vector<TreePredecessorReservation> tree_predecessors;
    // The lower bound (completed walls) and upper bound (unstarted related
    // protected roots) are separate obligations. Neither list supplies credit.
    TreeProtectionWindowReservation tree_protection_window;
    const PrintObject* object = nullptr;
    std::size_t object_id = 0;
    std::size_t instance_id = 0;
    const Layer* source_layer = nullptr;
    const SupportLayer* support_layer = nullptr;
    const LayerRegion* region = nullptr;
    const ExtrusionEntity* entity = nullptr;
    std::size_t source_layer_id = 0;
    std::size_t region_id = 0;
    std::size_t source_entity_index = 0;
    unsigned int original_extruder = std::numeric_limits<unsigned int>::max();
    double expected_print_mm3 = 0.;
    double credit_mm3 = 0.;
    // Source identity stays native; only output owns a cut copy. Geometric
    // intervals are measured before incoming-tool flow, independently per copy.
    std::shared_ptr<ExtrusionEntity> output;
    bool ordinary_partial = false; // Qualified atomic interval; unsafe gaps stay native.
    double source_begin_mm3 = 0., source_end_mm3 = 0.;
    std::uint64_t source_fingerprint = 0, output_fingerprint = 0;
    std::size_t fragment_id = 0;
    std::size_t support_member_begin = 0;
    std::shared_ptr<const ReceiverKey> previous_part;
    const ExtrusionEntity* output_entity() const { return output ? output.get() : entity; }
    ReceiverKey key() const
    {
        // Support roots share one actual source container. Region aliases or
        // source classifications must not manufacture another physical claim.
        return {object_id, instance_id, source_layer_id,
                kind == ReceiverKind::SupportBody ? 0 : region_id, source_entity_index, kind, fragment_id};
    }
    std::vector<ReceiverKey> physical_keys() const;
};

/// One actual tool-change event, even when internal capacity is zero.
/// occurrence distinguishes repeated old/new pairs at the same canonical Z.
/// Fixed loading, retraction recovery and priming are outside this budget;
/// external_min_mm3 is the non-transferable portion of the cleaning demand.
struct TransitionPlan {
    double print_z = 0.;
    std::size_t occurrence = 0;
    unsigned int old_filament_id = std::numeric_limits<unsigned int>::max();
    unsigned int new_filament_id = std::numeric_limits<unsigned int>::max();
    double required_mm3 = 0.;
    double external_min_mm3 = 0.;
    double external_mm3 = 0.;
    double internal_credit_mm3 = 0.;
    std::vector<ReceiverReservation> receivers;
    double support_credit_mm3() const { return credit_for(ReceiverKind::SupportBody); }
    double skeleton_credit_mm3() const { return credit_for(ReceiverKind::Skeleton); }
    double native_tree_credit_mm3() const { return tree_credit(); }
    double ordinary_support_credit_mm3() const;
    double remaining_credit_mm3() const;
    bool full_internal_coverage() const;
private:
    double tree_credit() const;
    double credit_for(ReceiverKind kind) const;
};

/// Dependency-free ledger shared by every receiver adapter. Whole groups are
/// reserved once per instance, in deterministic order. Group volume exceeding
/// the remaining demand is consumed with the group, never carried to a later
/// transition. Export owns a separate emitted ledger; rebuilding ToolOrdering
/// discards these planning reservations atomically with the source generation.
class LayerPlan {
public:
    std::vector<TransitionPlan> transitions;
    std::vector<ReceiverReservation> remainders; // Native-tool output, never cleaning credit.
    QualificationAudit qualification_audit;
    const TransitionPlan* find(unsigned int old_filament, unsigned int new_filament,
                               std::size_t occurrence = 0) const;
    TransitionPlan& add_transition(double print_z, unsigned int old_filament, unsigned int new_filament,
                                   double required_mm3, double external_min_mm3);
    // Adapters can supply a conservative physical credit limit, including E
    // serialization uncertainty. Retain the whole nominal volume for output;
    // neither a group's tail nor its uncertainty becomes reusable capacity.
    // Optional member limits only reduce qualified credit; complete zero-credit
    // structural tails remain owned and printed in their original order.
    // The default preserves the pure ledger's nominal capacity contract.
    bool reserve(TransitionPlan& transition, ReceiverReservation candidate,
                 double available_credit_mm3 = std::numeric_limits<double>::infinity(),
                 const std::vector<double>& member_credit_limits = {});
    bool is_reserved(ReceiverKey key) const;
    // Roll back a provisional event before source partitions are finalized.
    void release(TransitionPlan& transition);
    bool append_program_tail(ReceiverKey owner, const std::vector<SupportProgramMemberReservation>& tail);
private:
    static double finite_nonnegative(double value);
    std::set<ReceiverKey> m_reserved;
};

// Conservative capacity and event evidence.

// Linear filament E is serialized to five decimal places. Count the complete
// native group before applying this allowance: each accepted planar leaf adds
// two units per point plus four terminal/state-recovery units. The allowance is
// deliberately a shared conservative bound, not a claim that every unit becomes
// a physical shortfall. Prediction, final allocation and export must use the same
// count; neither a missing count nor an overflowing prefix proves zero error.
bool accumulate_receiver_e_quantization_steps(std::size_t point_count, std::size_t& steps) noexcept;

// expected_print_mm3 is the WHOLE nominal group volume AFTER print-flow and
// incoming-filament-flow ratios. E rounding occurs after these multipliers, so
// its bound uses only the physical incoming filament area: do not multiply this
// allowance by flow a second time. The expected whole-group volume is retained
// in the execution recipe; only the spendable cleaning credit is reduced.
// Zero steps means unknown (not exact zero error), and every malformed input
// fails closed to zero credit. Callers must discard a group whose step-count
// accumulation failed rather than using an otherwise valid partial prefix.
double receiver_available_credit_mm3(double expected_print_mm3, std::size_t steps,
                                           double incoming_filament_area_mm2) noexcept;

// The geometry adapter supplies the maximum native Loop clipping loss AFTER
// the same print/incoming flow multipliers as expected_print_mm3. Quantization
// is applied once afterwards. Invalid or fully clipped roots supply no credit.
double receiver_available_credit_after_clipping_mm3(double expected_print_mm3,
    double maximum_clip_loss_mm3, std::size_t steps, double incoming_filament_area_mm2) noexcept;

// Geometry-only bounds shared by density prediction, final allocation and
// export preflight. Flow multipliers and filament area belong to the caller.
// A native Loop remains a Loop: measuring it never closes a clipped Path,
// selects a more favorable seam, changes ordering, or generates extra material.
struct ReceiverRootMetrics {
    double nominal_mm3 = 0.;
    double seam_clip_loss_mm3 = 0.;
    double xy_rounding_loss_mm3 = 0.;
    std::size_t e_quantization_steps = 0;
};

// maximum_loop_clip_mm is an upper bound on the native seam-gap clipping for
// EVERY loop in this root. Count potential seam splits before E serialization.
// Ordered collections are measured whole; qualification still has to prove
// their complete provenance, allowed roles, dependencies and cooling contract.
// On malformed/unsupported geometry, return false and leave result unchanged.
bool measure_receiver_root(const ExtrusionEntity& root, double maximum_loop_clip_mm,
                           ReceiverRootMetrics& result) noexcept;

/// Stable identity for a demand occurrence on one canonical tool-order event.
/// Z uses the same truncating conversion as scaled<coord_t>(), not rounding.
struct DensityEventKey {
    std::int64_t print_z = 0;
    unsigned int old_extruder = std::numeric_limits<unsigned int>::max();
    unsigned int new_extruder = std::numeric_limits<unsigned int>::max();
    std::size_t occurrence = 0;
    bool operator==(const DensityEventKey& rhs) const
    {
        return std::tie(print_z, old_extruder, new_extruder, occurrence) ==
               std::tie(rhs.print_z, rhs.old_extruder, rhs.new_extruder, rhs.occurrence);
    }
    bool operator<(const DensityEventKey& rhs) const
    {
        return std::tie(print_z, old_extruder, new_extruder, occurrence) <
               std::tie(rhs.print_z, rhs.old_extruder, rhs.new_extruder, rhs.occurrence);
    }
};

DensityEventKey make_density_event_key(double print_z, unsigned int old_extruder,
                                               unsigned int new_extruder, std::size_t occurrence);

/// Search evidence only. Prediction cannot authorize purge credit or optional
/// machine motion. Print fills actual_* AFTER binding final real paths; a missed
/// prediction remains visible and uses normal external flushing, never aborts
/// an otherwise safe print merely because a speculative target was not met.
struct EventDensityTarget {
    DensityEventKey key;
    float requested_density = 0.f;
    double expected_required_mm3 = 0.;
    double expected_floor_mm3 = 0.;
    double native_credit_mm3 = 0.;
    double predicted_support_credit_mm3 = 0.;
    double predicted_model_credit_mm3 = 0.;
    double predicted_credit_mm3 = 0.;
    bool native_covered = false;
    bool selected_target = false;
    bool targeted_for_growth = false;
    bool maximum_density_fallback = false;
    bool actual_matched = false;
    bool actual_covered = false;
    double actual_credit_mm3 = 0.;
    double actual_support_credit_mm3 = 0.;
    double actual_model_credit_mm3 = 0.;
    double actual_external_mm3 = 0.;
};

/// One actionable reason why the requested strategy cannot allocate receivers.
/// The option key identifies the contract, independently of human-readable text.
/// Diagnostics describe the current slice; they never authorize a weaker plan.
struct EligibilityIssue {
    std::string option_key;
    std::string message;
};
using EligibilityIssues = std::vector<EligibilityIssue>;

/// The predicate and its explanation share the same checks. Passing no output
/// keeps ordinary policy queries allocation-free; an output collects ALL failed
/// prerequisites so fixing one setting does not hide another global blocker.
bool global_eligibility(const Print& print, EligibilityIssues* issues = nullptr);
bool allocation_eligibility(const Print& print, EligibilityIssues* issues = nullptr);

/// Inspect the final, immutable ledger once per export. These explanations are
/// persisted as G-code comments and displayed in the purpose legend on reload,
/// without introducing an export-confirmation dialog or per-layer notifications.
EligibilityIssues diagnose(const Print& print, const ToolOrdering& ordering);

/// Persist all nonzero frozen qualification first-rejection counters for an
/// automatic no-tower job, including after partial success.
/// Each line includes a stable key, count and stage unit. Counts describe checks,
/// not unique paths; this read-only export neither repeats geometry work nor
/// changes eligibility, UI warning policy, reservations or cleaning budgets.
std::string qualification_audit_comments(const Print& print, const ToolOrdering& ordering);

// Model-density trials and whole-group selection.

struct LocalDensityChoice {
    float requested_density = 0.f;
    bool feasible = false;
    bool override_required = false;
    bool maximum_fallback = false;
};

/// Select a density for ONE canonical layer. The oracle must use the complete
/// original-order ledger, not an aggregate source-volume sum. The native flag
/// comes from actual existing paths; request zero instead means the simulated
/// joint UI floor. The selected point is always revalidated before publication.
/// Twelve bounded samples find lower feasible bands that monotone bisection can
/// miss; at most eighteen refinements follow the first sampled feasible band.
/// This is a conservative heuristic, not a global optimum or monotonicity proof.
/// Failed revalidation uses the checked maximum; if that also fails no override
/// is authorized. There is no cross-layer maximum density in this policy.
///
/// target_oracle(float request) returns whether ALL frozen targets are covered.
/// It must preserve user floors internally and provide a fresh temporary ledger.
template<class TargetOracle>
LocalDensityChoice choose_local_receiver_density(bool native_targets_satisfied,
                                                  TargetOracle&& target_oracle,
                                                  float maximum_request = 90.f,
                                                  float density_tolerance = 0.f)
{
    LocalDensityChoice result;
    if (native_targets_satisfied) {
        result.feasible = true;
        return result;
    }
    if (!std::isfinite(maximum_request) || maximum_request <= 0.f || !target_oracle(maximum_request))
        return result;
    result.override_required = true;
    float low = 0.f;
    float high = maximum_request;
    if (target_oracle(0.f)) {
        high = 0.f;
    } else {
        constexpr std::size_t samples = 12;
        for (std::size_t sample = 1; sample < samples; ++sample) {
            const float candidate = maximum_request * (float(sample) / float(samples));
            if (target_oracle(candidate)) {
                high = candidate;
                break;
            }
            low = candidate;
        }
        for (std::size_t iteration = 0; iteration < 18 && high - low > density_tolerance; ++iteration) {
            const float candidate = 0.5f * (low + high);
            if (candidate <= low || candidate >= high)
                break;
            if (target_oracle(candidate))
                high = candidate;
            else
                low = candidate;
        }
    }
    if (!target_oracle(high)) {
        result.maximum_fallback = true;
        high = maximum_request;
        if (!target_oracle(high)) {
            result.override_required = false;
            return result;
        }
    }
    result.requested_density = high;
    result.feasible = true;
    return result;
}

/// Qualified remaining model capacity, aggregated across a region's instances.
/// Stable indices follow object/layer/region/source-filament order.
struct ModelRegionCandidate {
    double capacity_mm3 = 0.;
    std::size_t stable_index = 0;
    unsigned int host_filament = 0;
    // Fixed full trajectory capacity for ordering; zero uses capacity_mm3.
    double ordering_capacity_mm3 = 0.;
};

struct ModelRegionAllocation {
    std::size_t stable_index = 0;
    double volume_mm3 = 0.;
};

/// Prefer the smallest sufficient host-material pool, then larger regions.
/// Quotas are divisible; the caller consumes original paths in source order.
std::vector<ModelRegionAllocation> allocate_model_receiver_regions(
    const std::vector<ModelRegionCandidate>& candidates, double remaining_mm3);

/// A caller-qualified, unreserved whole group in ONE source-priority bucket.
/// Windows are tie-break evidence, not permission: the caller must check the
/// current event, materials, flow, dependencies and identity before selection.
struct WholeGroupCandidate {
    double volume_mm3 = 0.;
    std::size_t stable_index = 0;
    std::size_t earliest_tool_position = 0;
    std::size_t latest_tool_position = std::numeric_limits<std::size_t>::max();
};

struct WholeGroupSelection {
    // Original caller identities, in deadline/width/stable-index order.
    std::vector<std::size_t> indices;
    double selected_volume_mm3 = 0.;
    bool fully_covers = false;
    bool exact = false;
};

/// Minimize whole-group volume used to cover this remaining demand, then group
/// count, then narrow-window/stable order. This preserves groups for later
/// events; it does not split a source or claim a globally optimal layer plan.
/// Pools of at most 16 groups use bounded exhaustive search (<=131071 nodes).
/// Larger pools compare singles, all pairs in O(n log n), and three deterministic
/// greedy seeds. Memory stays O(n); there is no capacity-sized DP allocation.
/// Insufficient pools return all valid groups for the caller's partial credit.
/// Non-finite/nonpositive demand returns no indices. Duplicate identities are
/// admitted only once, using their first valid record, and malformed windows
/// contribute no capacity. The unified ledger remains the ONLY budget owner.
WholeGroupSelection select_receiver_groups(const std::vector<WholeGroupCandidate>& candidates,
                                                   double remaining_mm3);

/// Deadline-aware event policy. Sources whose LAST legal event is this event
/// are a hard-priority pool, not just a numerical tie-break. Consume their best
/// cover first; if insufficient, reserve all of them and cover the CREDIT
/// remainder with flexible sources. This prevents a perfect flexible group from
/// stranding an urgent group and starving the next event. No source-priority
/// buckets are crossed: the caller invokes this separately for each bucket.
/// Returned order is urgent then flexible and must be preserved by reserve().
WholeGroupSelection select_receiver_groups_for_event(
    const std::vector<WholeGroupCandidate>& candidates, double remaining_mm3,
    std::size_t incoming_tool_position);

// Production planning and source revalidation (implemented in Planner.cpp).

// Internal value query shared with plate material accounting. The caller must
// supply a nonempty frozen layer tool sequence. This is the original normal
// body/interface assignment, never a receiver override or an event claim.
struct SupportTools {
    unsigned int body = 0;
    unsigned int interface_tool = 0;
};
SupportTools original_support_tools(const PrintConfig& config, const PrintObject& object,
                                   const LayerTools& tools);

/// Extra search headroom, never an executable credit or a change to demand.
/// OneAdditionalSerializationBound reserves one more complete per-leaf E5
/// allowance for SIMULATED model groups only. The ordinary final allocator still
/// subtracts its original allowance; native/support sources retain their exact
/// existing capacity. Geometry reconstruction can differ beyond this heuristic,
/// so final rebuilt paths must independently prove the complete demand.
enum class DensityModelCreditGuard {
    FormalOnly,
    OneAdditionalSerializationBound
};

/// Immutable, export-ineligible oracle for one frozen canonical-Z event.
/// Ordinary and finalized native tree programs,
/// model-region qualification and transition order are captured once. Each
/// evaluation uses a fresh ledger with the exact final
/// allocator's material, flow, whole-group consumption and external-floor rules.
/// The Print and its source layers must outlive the context and remain unchanged.
class DensityPlanningLayer {
public:
    DensityPlanningLayer() = default;
    double print_z() const;
    // Index in the complete ordering, stable across filtered density passes.
    std::size_t tool_layer_index() const;
    std::vector<const Layer*> model_layers() const;
    std::vector<const LayerRegion*> model_regions() const;
    // Secondary geometry-cost evidence, after region print flow but before
    // incoming filament flow. Includes every qualified instance, not just the
    // groups selected for a cleaning event; it never supplies purge credit.
    double current_model_volume_mm3() const;
    // One measured prototype per native skeleton root, before region and filament flow multipliers.
    std::map<const LayerRegion*, std::vector<LockedZagSkeletonMetrics>> current_model_groups() const;
    double simulated_model_volume_mm3(const std::map<const LayerRegion*, std::vector<LockedZagSkeletonMetrics>>& groups) const;

    /// Evaluate the cached, formally qualified current paths without a density
    /// override. Native skeleton density can be lower than sparse-infill density;
    /// simulate_groups(0) applies their joint floor and is not this baseline.
    LayerPlan evaluate_current_model() const;

    /// Capacity forecast: incomplete reservations remain visible to measure the
    /// density-search deficit, with their ownership returned for later events.
    /// Such incomplete evidence may overlap a later complete event.
    /// Only evaluate_current_model() and the final planner
    /// apply the full-internal-or-external policy; forecasts cannot authorize output.
    /// Metrics are geometric volumes before print/filament flow. A vector entry
    /// represents one complete simulated source group, in native source order.
    /// Unknown regions and invalid metrics provide no capacity. Synthetic model
    /// reservations have entity == nullptr and MUST NOT be installed in
    /// LayerTools or passed to GCode; only rebuilt real paths can authorize purge.
    /// Optional search guard lowers only spendable virtual model capacity by
    /// steps * 1e-5 mm of filament * actual incoming filament area. It neither
    /// edits the supplied metrics nor changes nominal geometry/cost, support
    /// capacity, native baseline, Q, or the final executable reservation ledger.
    LayerPlan evaluate(const std::map<const LayerRegion*, std::vector<LockedZagSkeletonMetrics>>& groups,
        DensityModelCreditGuard guard = DensityModelCreditGuard::FormalOnly) const;

private:
    struct Impl;
    std::shared_ptr<const Impl> m_impl;
    explicit DensityPlanningLayer(std::shared_ptr<const Impl> impl) : m_impl(std::move(impl)) {}
    friend std::vector<DensityPlanningLayer> density_planning_layers(
        const Print&, const ToolOrdering&, const std::set<double>*);
};

/// Build side-effect-free density oracles for eligible fixed-support/model events.
/// Before calling, finish native support generation,
/// all support path post-processing/simplification, and tree metadata finalization.
/// Do not refinalize or mutate those sources while any context remains alive.
/// Shared tree followers retain the foundation adapter's conservative rejection.
/// No source, tool order, stored reservation or qualification audit is changed.
// The optional set contains exact LayerTools::print_z values from this
// ordering. Skipped layers still advance the incoming tool.
std::vector<DensityPlanningLayer> density_planning_layers(
    const Print& print, const ToolOrdering& tool_ordering, const std::set<double>* heights = nullptr);

/// Adapt finalized support/skeleton sources to one ledger along the unchanged
/// tool sequence. Results are owned by LayerTools and rebuilt together with it.
// Restricting publication requires an unchanged tool sequence and intact
// source geometry and reservations on every unselected layer.
void plan_receivers(const Print& print, ToolOrdering& tool_ordering, const std::set<double>* heights = nullptr);

/// Ordinary receivers print at nominal layer Z. They may run only after every
/// lower mixed sublayer in this event, using the already resolved physical order.
/// Malformed/unresolved mixed schedules provide no credit; this never edits them.
bool full_height_receiver_window(const LayerTools& tools, unsigned int incoming_tool);

/// V1 excludes sparse infill dispatched as mixed sublayers. Layer-alternating
/// mixed slots resolved to one physical tool still print at full layer height.
bool model_receiver_is_full_height(const LayerTools& tools, const LayerRegion& region);

/// Validate a native BodyInfill receiver's source-bound local deadline.
/// Missing local proof retains the whole-layer guard. The batched variant is
/// called after partition ownership checks and before any native slot is withheld.
bool validate_ordinary_support_window(const Print& print, const LayerTools& tools,
    const ReceiverReservation& receiver, unsigned int incoming_tool);
bool validate_ordinary_support_windows(const Print& print, const LayerTools& tools, const LayerPlan& plan);

/// Validate a complete native ordinary shell cohort, its unchanged automatic
/// tool mapping and all member components' contact/interface deadlines.
/// This does not prove live output completion: export separately binds the
/// instance and withholds/prints every member as one atomic native program.
/// BodyShell provenance includes sheath-associated fill; members are not
/// relabelled as pure walls or as legacy single-root BodyInfill receivers.
bool validate_ordinary_support_reservation(const Print& print, const LayerTools& tools,
                                           const ReceiverReservation& receiver,
                                           unsigned int incoming_tool);

/// Validate the independently captured native Organic Base program, retaining
/// OrganicContour provenance and the original stInnerNormal source layer.
/// Uses the same conservative WHOLE-layer tool/interface window as ordinary
/// support; it cannot borrow tree-region proofs or bypass producer exclusions.
/// Actual member completion and per-instance withholding stay export-local.
bool validate_organic_support_reservation(const Print& print, const LayerTools& tools,
                                         const ReceiverReservation& receiver,
                                         unsigned int incoming_tool);

/// Revalidate a tree reservation's complete protection recipe against current
/// finalized producer metadata and the unchanged event's automatic tool mapping.
/// This is read-only: it neither rebuilds a plan nor records qualification or
/// execution receipts. Export separately proves the instance and live output
/// state before withholding paths or generating a discounted template.
/// The strict default also validates the whole-layer metadata seal. Export may
/// pass true only after caching a successful seal for this exact source layer
/// and generation in its current event, while all source geometry is immutable.
bool validate_tree_protection_reservation(const Print& print, const LayerTools& tools,
                                           const ReceiverReservation& receiver,
                                           unsigned int incoming_tool,
                                           bool metadata_already_validated = false);

} // namespace FlushReceiver
} // namespace Slic3r

#endif // slic3r_FDM_FlushReceiver_Plan_hpp_
