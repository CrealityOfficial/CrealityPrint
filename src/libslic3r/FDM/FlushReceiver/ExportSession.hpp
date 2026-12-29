#ifndef slic3r_FDM_FlushReceiver_ExportSession_hpp_
#define slic3r_FDM_FlushReceiver_ExportSession_hpp_

#include "Execution.hpp"
#include "GCodeState.hpp"
#include "../NoWipeTowerPrintStart.hpp"
#include "../NoWipeTowerMaterialChange.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace Slic3r {
class FullPrintConfig;

namespace FlushReceiver {

struct EventLayer {
    const Layer* object_layer = nullptr;
    const Layer* support_layer = nullptr;
    const PrintObject* original_object = nullptr;

    const PrintObject* object() const;
};

struct PrepareInput {
    const Print& print;
    const std::vector<EventLayer>& layers;
    const LayerTools& layer_tools;
    const FullPrintConfig& config;
    bool exclude_objects;
    const NoWipeTowerPrintStartHistory& print_start_history;
    double print_z;
};

struct SourceContext {
    const PrintObject* object = nullptr;
    size_t instance = size_t(-1);
};

struct PreparedModelMotion {
    NoWipeTowerPrintStartOverride print_start;
    NoWipeTowerMaterialChangeEntrance entrance;
    bool rotated = false;
};

// One export owns the borrowed source identities and output-only prepared copies.
// Physical motion and writer state remain with the native G-code dispatcher.
class ExportSession {
public:
    class AuditScope {
    public:
        AuditScope(const AuditScope&) = delete;
        AuditScope& operator=(const AuditScope&) = delete;
        AuditScope(AuditScope&& other) noexcept;
        AuditScope& operator=(AuditScope&&) = delete;
        ~AuditScope();

    private:
        friend class ExportSession;
        AuditScope(bool& flag, bool value) noexcept;
        bool* m_flag;
        bool m_previous;
    };

    void reset_export();
    LayerPlan prepare_event(const PrepareInput& input, const LayerPlan& planned);
    void finish_event() const;

    SourceContext source_context() const noexcept;
    void set_source_context(SourceContext context) noexcept;
    ExtrusionEntity* normal_entity(const Layer* layer, ExtrusionEntity* entity);
    void chain_idle_infill(ExtrusionEntitiesPtr& paths, const Point& start);
    bool support_order_is_frozen() const;
    bool withhold_normal(const Layer* layer, const ExtrusionEntity* entity);
    const PreparedModelMotion* prepared_model_motion(const ReceiverKey& key) const;
    const PredecessorExecutionRequirement* predecessor_for(const Layer* layer, const ExtrusionEntity* entity) const;
    std::string observe_protection(const Layer* layer, const ExtrusionEntity* entity,
        std::optional<unsigned int> actual_tool, bool complete);
    std::string complete_predecessor(const Layer* layer, const ExtrusionEntity* entity,
        const PredecessorExecutionRequirement& requirement, unsigned int tool, double motion_mm3);

    bool emitting() const noexcept;
    void begin_receiver_output() noexcept;
    void end_receiver_output() noexcept;
    bool native_motion_audit_required() const noexcept;
    bool program_member_audit_required() const noexcept;
    AuditScope audit_predecessor(bool tracked) noexcept;
    AuditScope audit_program_member() noexcept;
    NativeSupportMotionAudit& native_motion_audit() noexcept { return m_native_motion_audit; }

    bool recipe_matches(const std::string& raw_template) const;
    void verify_recipe() const;
    ToolchangeRoute route_for(const TransitionPlan& transition) const;
    void begin_toolchange(const TransitionPlan& transition);
    void complete_toolchange(const TransitionPlan& transition);
    bool receiver_completed(const ReceiverKey& key) const;
    void require_previous_part(const ReceiverReservation& receiver) const;
    void begin_receiver(const ReceiverKey& key);
    void begin_member(const ReceiverKey& key, size_t member_index);
    void complete_member(const ReceiverKey& key, size_t member_index, double actual_mm3);
    void complete_receiver(const ReceiverKey& key);
    void fail_receiver(const ReceiverKey& key);
    void record_external_flush(double actual_mm3) noexcept;
    double actual_external_mm3() const noexcept;

private:
    // Prototype pointers are shared by copies. Descendants retain their owning
    // group while source object, instance and layer keep runtime identity exact.
    using FlushReceiverPathKey = std::tuple<const PrintObject*, size_t, const Layer*, const ExtrusionEntity*>;
    std::map<FlushReceiverPathKey, ReceiverKey> m_flush_receiver_reserved;
    struct FlushReceiverNormalFragment {
        std::shared_ptr<ExtrusionEntity> output;
        std::vector<ReceiverKey> claims;
        bool visited = false;
    };
    std::map<FlushReceiverPathKey, FlushReceiverNormalFragment> m_flush_receiver_normal_fragments;
    std::map<ReceiverKey, PreparedModelMotion> m_flush_receiver_model_motion;
    std::map<const ExtrusionEntity*, std::unique_ptr<ExtrusionEntity>> m_oriented_infill;
    std::map<FlushReceiverPathKey, size_t> m_flush_receiver_program_members;
    std::map<FlushReceiverPathKey, PredecessorExecutionRequirement> m_flush_receiver_predecessors;
    std::set<FlushReceiverPathKey> m_flush_receiver_predecessor_paths;
    std::map<FlushReceiverPathKey, ProtectionExecutionRequirement> m_flush_receiver_protections;
    std::set<FlushReceiverPathKey> m_flush_receiver_protection_paths;
    std::vector<unsigned int> m_flush_receiver_frozen_tools;
    bool m_flush_receiver_predecessor_active{ false };
    bool m_flush_receiver_program_member_active{ false };
    NativeSupportMotionAudit m_native_motion_audit;
    ExecutionLedger m_flush_receiver_execution;
    FrozenToolchangeRecipe m_flush_receiver_toolchange_recipe;
    const PrintObject* m_flush_receiver_object{ nullptr };
    size_t m_flush_receiver_instance{ size_t(-1) };
    bool m_flush_receiver_emitting{ false };
    double m_flush_receiver_actual_external_mm3{ 0. };
};

} // namespace FlushReceiver
} // namespace Slic3r

#endif // slic3r_FDM_FlushReceiver_ExportSession_hpp_
