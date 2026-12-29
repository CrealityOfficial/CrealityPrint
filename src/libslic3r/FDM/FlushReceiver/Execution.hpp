#ifndef slic3r_FDM_FlushReceiver_Execution_hpp_
#define slic3r_FDM_FlushReceiver_Execution_hpp_

#include "Plan.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace Slic3r {
namespace FlushReceiver {

// Raw-template handoff admission.

enum class TemplateAdmissionFailure {
    None,
    EmptyTemplate,
    MissingTargetTool,
    InvalidFlushMarkers
};

// Static admission is intentionally weaker than execution proof. Conditions
// are not evaluated, loading/retraction is not simulated, and neither a minimum
// purge length nor an external budget can be inferred from raw template text.
// Fixed and parameterized templates both permit a full internal handoff.
// Export must still validate the expanded target T and actual internal output.
struct TemplateAdmission {
    bool target_tool = false;
    bool markers = false;
    TemplateAdmissionFailure failure = TemplateAdmissionFailure::EmptyTemplate;
    explicit operator bool() const noexcept { return failure == TemplateAdmissionFailure::None; }
};

TemplateAdmission inspect_flush_receiver_template(std::string_view text) noexcept;

/// Automatic no-tower execution follows the original slicer handoff contract.
/// A COMPLETE conservative internal budget permits the legacy T-to-FLUSH prefix;
/// every other transition keeps the complete template and has no receivers.
/// These are internal execution states, never a printer capability or UI option.
enum class ToolchangeRoute { FullTemplateExternal, InternalFullCoverage };

const char* toolchange_route_name(ToolchangeRoute route);

/// Select only after source identity, flow, instance and dependency validation.
/// Credit already includes the shared E-serialization lower bound. In particular,
/// a positive remainder, even below one formatter quantum, cannot select the
/// internal route. The emitted receivers are checked again using actual G-code E.
ToolchangeRoute select_toolchange_route(double required_mm3, double external_mm3,
                                               double internal_credit_mm3, std::size_t receivers);

/// Raw-template identity is frozen before ANY original source slot can be
/// withheld. Routes are frozen separately per transition after preflight refunds.
/// A stamp is a compact ledger identity only; callers also compare exact bytes.
/// No optional-motion markers or machine protocol setting participate here.
class FrozenToolchangeRecipe {
public:
    static FrozenToolchangeRecipe prepare(const std::string& raw_template);
    bool matches(const std::string& raw_template) const { return m_template == raw_template; }
    std::uint64_t stamp() const { return m_stamp; }

private:
    std::string m_template;
    std::uint64_t m_stamp = 0;
};

// Export-local identities and exactly-once execution.

/// One transition within the current canonical-Z event. The event boundary is
/// owned by GCode, so this key must never be persisted across layers or exports.
struct ExecutionTransitionKey {
    unsigned int old_filament = 0;
    unsigned int new_filament = 0;
    std::size_t occurrence = 0;
    bool operator<(const ExecutionTransitionKey& rhs) const
    {
        return std::tie(old_filament, new_filament, occurrence) <
               std::tie(rhs.old_filament, rhs.new_filament, rhs.occurrence);
    }
    static ExecutionTransitionKey from(const TransitionPlan& plan)
    {
        return {plan.old_filament_id, plan.new_filament_id, plan.occurrence};
    }
};

/// A normal shell root is not a receiver and never owns cleaning credit.
/// Copies and generations must not share completion: equal prototype pointers
/// alone say nothing about whether this instance's ordinary wall actually ran.
struct PredecessorExecutionKey {
    std::size_t object_id = 0;
    std::size_t instance_id = 0;
    std::size_t source_layer_id = 0;
    std::size_t root_index = 0;
    std::uint64_t source_generation = 0;
    bool operator<(const PredecessorExecutionKey& rhs) const
    {
        return std::tie(object_id, instance_id, source_layer_id, root_index, source_generation) <
               std::tie(rhs.object_id, rhs.instance_id, rhs.source_layer_id, rhs.root_index, rhs.source_generation);
    }
};

struct PredecessorExecutionRequirement {
    PredecessorExecutionKey key;
    std::uint64_t geometry_fingerprint = 0;
    unsigned int original_extruder = std::numeric_limits<unsigned int>::max();
};

// The same immutable normal-root identity is useful for two DIFFERENT facts.
// A wall predecessor must be Completed before a receiver. A protected boundary
// must NOT have Started yet. Separate maps prevent a completion receipt from
// being mistaken for permission to cross an interface/contact protection window.
using ProtectionExecutionKey = PredecessorExecutionKey;
using ProtectionExecutionRequirement = PredecessorExecutionRequirement;
enum class ProtectionOutputState { NotStarted, Started, Completed };

enum class ReceiverOutputState { Prepared, Emitting, Completed, Failed };

// A program retains a separate completion state for every native direct root.
// Normal-slot withholding and successful receiver output are independent: a
// later visit to the original slot must not erase an earlier output receipt.
struct ReceiverMemberExecutionState {
    ReceiverKey key;
    ReceiverOutputState output = ReceiverOutputState::Prepared;
    bool withheld = false;
    double actual_mm3 = 0.;
};

struct ReceiverExecutionState {
    ExecutionTransitionKey transition;
    ReceiverOutputState output = ReceiverOutputState::Prepared;
    // Orthogonal to output: either the normal slot or the receiver may run
    // first. Withholding after Completed must never erase the output receipt.
    bool withheld = false;
    std::vector<PredecessorExecutionRequirement> predecessors;
    std::vector<ProtectionExecutionRequirement> protections;
    std::vector<ReceiverMemberExecutionState> support_members;
    std::size_t next_member = 0;
};

/// Export-local accounting for three independent irreversible boundaries:
/// normal-slot withholding, discounted template generation and receiver output.
/// Local refunds are only safe before ALL three. In particular, a future-tool
/// source may already have been emitted before its ordinary slot is visited;
/// conversely, an earlier-tool source may have been withheld before the target
/// template starts. Neither case admits a release-and-continue fallback.
///
/// This component changes no geometry or budget. GCode translates protocol
/// violations into a slicing error, causing its existing temporary-file export
/// to abort. There is deliberately no implicit retry, tool change or repair.
class ExecutionLedger {
public:
    void reset_export();

    void begin_event();

    /// Freeze raw-template identity before any source can be withheld. The
    /// complete/partial route is frozen per transition after source preflight.
    /// Template mutation cannot repair an earlier skipped normal slot.
    void freeze_recipe(std::uint64_t stamp);

    void verify_recipe(std::uint64_t stamp) const;

    /// Final preflight boundary. A route cannot change once the event starts,
    /// even when this particular transition has not reached its incoming tool.
    /// This prevents a late refund from abandoning an earlier withheld source.
    void freeze_route(const ExecutionTransitionKey& transition, ToolchangeRoute route);

    ToolchangeRoute route(const ExecutionTransitionKey& transition) const;

    bool claim(const ReceiverKey& group, const ExecutionTransitionKey& transition,
               const std::vector<PredecessorExecutionRequirement>& predecessors = {},
               const std::vector<ProtectionExecutionRequirement>& protections = {});

    // Reserve an entire ordered program without partial claims. All member
    // identities name native direct children in the SAME support container;
    // producer-region aliases never create new physical keys. Unsupported
    // ancestor sharing is rejected by geometry finalization before this call.
    bool claim_program(const ReceiverKey& owner, const ExecutionTransitionKey& transition,
                       const std::vector<ReceiverKey>& members,
                       const std::vector<PredecessorExecutionRequirement>& predecessors = {},
                       const std::vector<ProtectionExecutionRequirement>& protections = {});

    ProtectionOutputState protection_state(const ProtectionExecutionKey& key) const;

    void begin_protection(const ProtectionExecutionKey& key, std::uint64_t actual_fingerprint);

    void complete_protection(const ProtectionExecutionKey& key, std::uint64_t actual_fingerprint);

    bool protection_window_open(const ReceiverKey& group) const;

    bool predecessor_completed(const PredecessorExecutionKey& key) const;

    void complete_predecessor(const PredecessorExecutionKey& key, unsigned int actual_tool,
                              std::uint64_t actual_fingerprint, double actual_motion_mm3);

    bool predecessors_completed(const ReceiverKey& group) const;

    const ReceiverExecutionState* state(const ReceiverKey& group) const;

    bool completed(const ReceiverKey& group) const;

    bool can_refund(const ReceiverKey& group) const;

    void release(const ReceiverKey& group);

    void note_withheld(const ReceiverKey& group);

    void note_withheld_member(const ReceiverKey& owner, std::size_t member_index);

    void begin_member(const ReceiverKey& owner, std::size_t member_index);

    void complete_member(const ReceiverKey& owner, std::size_t member_index, double actual_mm3);

    void begin_template(const ExecutionTransitionKey& transition);

    void complete_template(const ExecutionTransitionKey& transition);

    void begin_receiver(const ReceiverKey& group);

    void complete_receiver(const ReceiverKey& group);

    void fail_receiver(const ReceiverKey& group);

    void require_event_complete() const;

private:
    struct TransitionState {
        ToolchangeRoute route = ToolchangeRoute::FullTemplateExternal;
        bool route_frozen = false;
        bool started = false;
        bool verified = false;
    };
    struct PredecessorState {
        PredecessorExecutionRequirement requirement;
        bool completed = false;
    };
    struct ProtectionState {
        ProtectionExecutionRequirement requirement;
        ProtectionOutputState output = ProtectionOutputState::NotStarted;
    };
    ReceiverExecutionState& require_group(const ReceiverKey& group);
    std::map<ReceiverKey, ReceiverExecutionState> m_groups;
    std::map<ReceiverKey, ReceiverKey> m_member_owners;
    std::map<ExecutionTransitionKey, TransitionState> m_transitions;
    std::map<PredecessorExecutionKey, PredecessorState> m_predecessors;
    std::map<ProtectionExecutionKey, ProtectionState> m_protections;
    std::uint64_t m_recipe_stamp = 0;
};

} // namespace FlushReceiver
} // namespace Slic3r

#endif // slic3r_FDM_FlushReceiver_Execution_hpp_
