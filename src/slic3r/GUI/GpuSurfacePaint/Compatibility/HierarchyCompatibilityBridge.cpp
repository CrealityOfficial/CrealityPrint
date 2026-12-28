#include "HierarchyCompatibilityBridge.hpp"
#include "BackgroundPreparation.hpp"
#include "../Authority/AuthorityProjectRegistry.hpp"
#include "../Authority/SparseHierarchyStoreBridge.hpp"
#include "../Archive/CanonicalPageSource.hpp"
#include "../Archive/PageCompatibilityArtifacts.hpp"
#include "../Policy/MemoryBudget.hpp"
#include "../Integration/PageHistoryAnnotationPolicy.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"

#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintDomainPreflight.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/Utils.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cassert>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>
#include <new>
#include <mutex>
#include <optional>
#include <utility>
#include <type_traits>
#include <vector>

namespace Slic3r::GUI {

// One process-wide execution lane covers every model-sized compatibility
// producer for a stable volume/mesh identity. producer_claims counts both
// queued and executing workers, closing the small unlock/relock window in which
// a GUI synchronous consumer could otherwise mistake a queued worker for idle.
struct GpuPaintHierarchyCompatibilityProducerLane
{
    std::mutex execution_mutex;
    std::atomic<uint32_t> producer_claims{0u};
    // Exact terminal usage is learned per stable volume/mesh lane. Atomics let
    // the GUI choose the next generation's budget without waiting for the
    // worker mutex or scanning any hierarchy payload. Values are monotonic
    // high-water marks because later strokes can simplify parts of a Store;
    // forgetting an earlier larger requirement would reintroduce fail/rebuild
    // oscillation on the following complex stroke.
    std::atomic<uint64_t> learned_materialized_facets{0u};
    std::atomic<uint64_t> learned_nodes{0u};
    std::atomic<uint64_t> learned_leaves{0u};
    std::atomic<uint64_t> learned_leaf_edges{0u};
    std::atomic<uint64_t> learned_stitch_pairs{0u};
    std::atomic<uint64_t> learned_selector_nibbles{0u};
    std::atomic<uint64_t> learned_accounted_bytes{0u};
};

namespace {

void log_elapsed_us(const char* phase,
                    std::chrono::steady_clock::time_point start)
{
    const auto end = std::chrono::steady_clock::now();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=" << phase << " elapsed_us="
            << std::chrono::duration_cast<std::chrono::microseconds>(
                   end - start).count();
    });
}

template<class Values>
uint64_t compatibility_capacity_bytes(const Values& values) noexcept
{
    return uint64_t(values.capacity()) * sizeof(typename Values::value_type);
}

uint64_t compatibility_plan_capacity_bytes(
    const SurfacePaintCompatibilityMaterializationPlan& plan) noexcept
{
    return compatibility_capacity_bytes(plan.facets) + compatibility_capacity_bytes(plan.nodes) +
        compatibility_capacity_bytes(plan.leaf_node_indices) + compatibility_capacity_bytes(plan.leaf_edges) +
        compatibility_capacity_bytes(plan.internal_stitches) + compatibility_capacity_bytes(plan.facet_seams) +
        compatibility_capacity_bytes(plan.selector_nibbles);
}

uint64_t compatibility_selector_capacity_bytes(
    const TriangleSelector::TriangleSplittingData& data) noexcept
{
    return compatibility_capacity_bytes(data.triangles_to_split) +
        uint64_t(data.bitstream.capacity()) / CHAR_BIT + (data.bitstream.capacity() % CHAR_BIT != 0u) +
        uint64_t(data.used_states.capacity()) / CHAR_BIT + (data.used_states.capacity() % CHAR_BIT != 0u);
}

// Emit the complete admission equation at the producer, before any GUI/save
// consumer can move or discard the terminal task. Keeping this diagnostic at
// the worker boundary guarantees one record per failed generation even when a
// save request wins the race to take() or the paint gizmo closes immediately.
// The helper observes only scalars already computed by materialization; it does
// not retain, copy, or rescan the hierarchy, plan, topology, or selector data.
void log_compatibility_budget_exceeded(
    uint64_t volume_id, const SurfacePaintRevision& revision,
    uint64_t mesh_hash, const GpuPaintHierarchyCompatibilityReport& report,
    const SurfacePaintCompatibilityBudget& budget,
    uint64_t background_total_us) noexcept
{
    if (report.status !=
        GpuPaintHierarchyCompatibilityStatus::BudgetExceeded)
        return;

    try {
        const SurfacePaintCompatibilityMemoryUsage& required =
            report.materialization_report.required;
        const bool materialized_facets_exceeded =
            required.materialized_facets > budget.max_materialized_facets;
        const bool nodes_exceeded = required.nodes > budget.max_nodes;
        const bool leaves_exceeded = required.leaves > budget.max_leaves;
        const bool leaf_edges_exceeded =
            required.leaf_edges > budget.max_leaf_edges;
        const bool stitch_pairs_exceeded =
            required.stitch_pairs > budget.max_stitch_pairs;
        const bool selector_nibbles_exceeded =
            required.selector_nibbles > budget.max_selector_nibbles;
        const bool accounted_bytes_exceeded =
            required.total_accounted_bytes > budget.max_accounted_bytes;
        const bool logical_count_limit_exceeded =
            materialized_facets_exceeded || nodes_exceeded ||
            leaves_exceeded || leaf_edges_exceeded ||
            stitch_pairs_exceeded || selector_nibbles_exceeded;
        const bool declared_limit_exceeded =
            logical_count_limit_exceeded || accounted_bytes_exceeded;

        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_budget_exceeded"
                << " source=detached_worker_terminal"
                << " volume_id=" << volume_id
                << " commit_revision=" << revision.commit_revision
                << " mesh_hash=" << mesh_hash
                << " materialization_result="
                << surface_paint_compatibility_result_name(
                       report.materialization_result)
                << " budget_failure_origin="
                << (report.materialization_report.streamed_workspace_exceeded ?
                        "streamed_workspace_limit" : accounted_bytes_exceeded ?
                        "accounted_limit" :
                        logical_count_limit_exceeded ? "logical_count_limit" :
                        "allocation_or_unclassified")
                << " accounting_version=" << required.accounting_version
                << " source_node_count="
                << report.materialization_report.source_node_count
                << " implicit_default_root_count="
                << report.materialization_report.implicit_default_root_count
                << " first_failed_facet="
                << report.materialization_report.first_failed_key.facet_id
                << " first_failed_level="
                << report.materialization_report.first_failed_key.level
                << " first_failed_path="
                << report.materialization_report.first_failed_key.child_path
                << " first_failed_edge="
                << report.materialization_report.first_failed_edge_index
                << " required_materialized_facets="
                << required.materialized_facets
                << " budget_materialized_facets="
                << budget.max_materialized_facets
                << " exceeded_materialized_facets="
                << PaintProfiling::bool_flag(materialized_facets_exceeded)
                << " required_nodes=" << required.nodes
                << " budget_nodes=" << budget.max_nodes
                << " exceeded_nodes="
                << PaintProfiling::bool_flag(nodes_exceeded)
                << " required_leaves=" << required.leaves
                << " budget_leaves=" << budget.max_leaves
                << " exceeded_leaves="
                << PaintProfiling::bool_flag(leaves_exceeded)
                << " required_leaf_edges=" << required.leaf_edges
                << " budget_leaf_edges=" << budget.max_leaf_edges
                << " exceeded_leaf_edges="
                << PaintProfiling::bool_flag(leaf_edges_exceeded)
                << " required_stitch_pairs=" << required.stitch_pairs
                << " budget_stitch_pairs=" << budget.max_stitch_pairs
                << " exceeded_stitch_pairs="
                << PaintProfiling::bool_flag(stitch_pairs_exceeded)
                << " required_selector_nibbles="
                << required.selector_nibbles
                << " budget_selector_nibbles="
                << budget.max_selector_nibbles
                << " exceeded_selector_nibbles="
                << PaintProfiling::bool_flag(selector_nibbles_exceeded)
                << " required_accounted_bytes="
                << required.total_accounted_bytes
                << " budget_accounted_bytes="
                << budget.max_accounted_bytes
                << " exceeded_accounted_bytes="
                << PaintProfiling::bool_flag(accounted_bytes_exceeded)
                << " logical_count_limit_exceeded="
                << PaintProfiling::bool_flag(logical_count_limit_exceeded)
                << " declared_limit_exceeded="
                << PaintProfiling::bool_flag(declared_limit_exceeded)
                << " background_total_us=" << background_total_us
                << " authority_mutated=0 payload_rescan=0";
        });
    } catch (...) {
        // Profiling must never prevent terminal task publication. In
        // particular, a logging allocation failure must not leave the GUI
        // polling a forever-Running compatibility generation.
    }
}

constexpr uint64_t kCompatibilityMiB = 1024ull * 1024ull;
constexpr uint64_t kCompatibilityBudgetQuantum = 64ull * kCompatibilityMiB;
constexpr uint64_t kCompatibilityEstimateFixedHeadroom =
    64ull * kCompatibilityMiB;
constexpr uint64_t kCompatibilityEstimateBytesPerExplicitNode = 224ull;
// Detached workers use the stable RAM-derived process quota, with an
// additional live-availability check for every promoted job.

uint64_t saturating_add_u64(uint64_t lhs, uint64_t rhs) noexcept
{
    return rhs > std::numeric_limits<uint64_t>::max() - lhs ?
        std::numeric_limits<uint64_t>::max() : lhs + rhs;
}

uint64_t saturating_multiply_u64(uint64_t lhs, uint64_t rhs) noexcept
{
    if (lhs == 0u || rhs == 0u)
        return 0u;
    return lhs > std::numeric_limits<uint64_t>::max() / rhs ?
        std::numeric_limits<uint64_t>::max() : lhs * rhs;
}

uint64_t round_up_budget_bytes(uint64_t value, uint64_t ceiling) noexcept
{
    if (value >= ceiling)
        return ceiling;
    const uint64_t remainder = value % kCompatibilityBudgetQuantum;
    if (remainder == 0u)
        return value;
    return std::min(
        ceiling,
        saturating_add_u64(
            value, kCompatibilityBudgetQuantum - remainder));
}

uint64_t requirement_with_headroom(uint64_t required) noexcept
{
    if (required == 0u)
        return 0u;
    // Twelve-and-a-half percent avoids rebuilding for ordinary allocator and
    // seam-count variation without immediately jumping every learned request
    // to the maximum consumer budget.
    return saturating_add_u64(required, std::max<uint64_t>(1u, required / 8u));
}

void atomic_update_max(std::atomic<uint64_t>& target,
                       uint64_t observed) noexcept
{
    uint64_t current = target.load(std::memory_order_relaxed);
    while (current < observed &&
           !target.compare_exchange_weak(
               current, observed, std::memory_order_release,
               std::memory_order_relaxed)) {
    }
}

SurfacePaintCompatibilityMemoryUsage load_learned_compatibility_usage(
    const GpuPaintHierarchyCompatibilityProducerLane& lane) noexcept
{
    SurfacePaintCompatibilityMemoryUsage usage;
    // accounted_bytes is published last by record(). Acquiring it first makes
    // all preceding per-dimension high-water updates visible as one coherent
    // learned lower bound without introducing a GUI-side mutex.
    usage.total_accounted_bytes = lane.learned_accounted_bytes.load(
        std::memory_order_acquire);
    usage.materialized_facets = lane.learned_materialized_facets.load(
        std::memory_order_acquire);
    usage.nodes = lane.learned_nodes.load(std::memory_order_acquire);
    usage.leaves = lane.learned_leaves.load(std::memory_order_acquire);
    usage.leaf_edges = lane.learned_leaf_edges.load(
        std::memory_order_acquire);
    usage.stitch_pairs = lane.learned_stitch_pairs.load(
        std::memory_order_acquire);
    usage.selector_nibbles = lane.learned_selector_nibbles.load(
        std::memory_order_acquire);
    return usage;
}

void record_learned_compatibility_usage(
    GpuPaintHierarchyCompatibilityProducerLane& lane,
    const SurfacePaintCompatibilityMemoryUsage& usage) noexcept
{
    atomic_update_max(lane.learned_materialized_facets,
                      usage.materialized_facets);
    atomic_update_max(lane.learned_nodes, usage.nodes);
    atomic_update_max(lane.learned_leaves, usage.leaves);
    atomic_update_max(lane.learned_leaf_edges, usage.leaf_edges);
    atomic_update_max(lane.learned_stitch_pairs, usage.stitch_pairs);
    atomic_update_max(lane.learned_selector_nibbles,
                      usage.selector_nibbles);
    atomic_update_max(lane.learned_accounted_bytes,
                      usage.total_accounted_bytes);
}

struct CompatibilityBudgetSelection
{
    // quota_budget is the O(1) predicted working-set claim used by the global
    // coordinator. single_pass_budget is the hard logical ceiling presented to
    // materialization. Keeping them separate lets one worker absorb estimation
    // error without discarding a completed candidate and starting over.
    // retry_ceiling is the complete policy/availability bound against which a
    // terminal exact requirement may be classified as deterministic.
    SurfacePaintCompatibilityBudget quota_budget;
    SurfacePaintCompatibilityBudget single_pass_budget;
    SurfacePaintCompatibilityBudget retry_ceiling;
    uint64_t requested_accounted_bytes = 0u;
    uint64_t heuristic_accounted_bytes = 0u;
    uint64_t learned_accounted_bytes = 0u;
    uint64_t available_physical_bytes = 0u;
    uint64_t total_physical_bytes = 0u;
    uint64_t promotion_ceiling_bytes = 0u;
    uint64_t system_reserve_bytes = 0u;
    bool budget_limited_by_availability = false;
};

uint64_t compatibility_global_quota_capacity() noexcept
{
    // One shared budget for all volumes, rather than a per-volume allowance.
    // Its size cannot drift while workers hold reservations.
    return gpu_paint_host_resource_budget().compatibility_bytes;
}

CompatibilityBudgetSelection select_compatibility_budget(
    const SurfacePaintCompatibilityBudget& requested,
    const GpuPaintHierarchyCompatibilityProducerLane& lane,
    uint32_t facet_count, uint64_t explicit_node_count,
    SurfacePaintState default_state) noexcept
{
    CompatibilityBudgetSelection selection;
    selection.quota_budget = requested;
    selection.single_pass_budget = requested;
    selection.retry_ceiling = requested;
    selection.requested_accounted_bytes = requested.max_accounted_bytes;
    const auto host_memory = surface_paint_query_host_memory();
    selection.total_physical_bytes = host_memory.total_bytes;
    selection.available_physical_bytes = host_memory.available_bytes;

    const SurfacePaintCompatibilityBudget base =
        gpu_paint_hierarchy_compatibility_default_budget();
    SurfacePaintCompatibilityBudget ceiling =
        gpu_paint_hierarchy_compatibility_consumer_budget();
    // Only detached producers may grow beyond the synchronous byte budget.
    // Counts share the stable RAM-derived Store policy; each job additionally
    // checks live availability and acquires its full accounting-byte quota.
    ceiling.max_accounted_bytes = compatibility_global_quota_capacity();
    selection.promotion_ceiling_bytes = ceiling.max_accounted_bytes;

    // Unlimited/custom diagnostic requests preserve their explicit semantics
    // in every dimension. Production detached producers always use either the
    // base policy or this exact bounded ceiling.
    const bool bounded_policy =
        requested.max_materialized_facets <=
            ceiling.max_materialized_facets &&
        requested.max_nodes <= ceiling.max_nodes &&
        requested.max_leaves <= ceiling.max_leaves &&
        requested.max_leaf_edges <= ceiling.max_leaf_edges &&
        requested.max_stitch_pairs <= ceiling.max_stitch_pairs &&
        requested.max_selector_nibbles <= ceiling.max_selector_nibbles &&
        requested.max_accounted_bytes <= ceiling.max_accounted_bytes;
    if (!bounded_policy)
        return selection;

    const SurfacePaintCompatibilityMemoryUsage learned =
        load_learned_compatibility_usage(lane);
    selection.learned_accounted_bytes = learned.total_accounted_bytes;

    // The v2 stable accounting model charges 64 bytes per hierarchy node and,
    // for a typical leaf, another 4-byte index plus three 48-byte edges. A
    // 224-byte/node estimate therefore covers the dominant deterministic
    // structures while the fixed 64 MiB allowance absorbs facet records,
    // stitches and selector nibbles. It is intentionally only an admission
    // estimate: no memory is allocated and no Store node is visited here.
    uint64_t heuristic = saturating_add_u64(
        saturating_multiply_u64(
            explicit_node_count,
            kCompatibilityEstimateBytesPerExplicitNode),
        kCompatibilityEstimateFixedHeadroom);
    if (default_state != SurfacePaintState::Unpainted) {
        // A non-Unpainted default may materialize implicit source roots. Add a
        // conservative root/leaf/edge allowance using only the cached facet
        // count. The consumer ceiling remains the final hard boundary.
        heuristic = std::max(
            heuristic,
            saturating_add_u64(
                saturating_multiply_u64(
                    static_cast<uint64_t>(facet_count), 256u),
                kCompatibilityEstimateFixedHeadroom));
    }
    heuristic = std::max(heuristic, base.max_accounted_bytes);
    heuristic = round_up_budget_bytes(
        heuristic, ceiling.max_accounted_bytes);
    selection.heuristic_accounted_bytes = heuristic;

    // Availability already excludes Store, history and other process users.
    // Reserve part of the remaining headroom, instead of subtracting another
    // total-RAM / 8 quota (6 GiB on the recorded machine) from that remainder.
    const auto headroom = gpu_paint_compatibility_headroom(host_memory.total_bytes,
        host_memory.available_bytes, host_memory.available_valid,
        ceiling.max_accounted_bytes, requested.max_accounted_bytes);
    const uint64_t availability_ceiling = headroom.budget_bytes;
    selection.system_reserve_bytes = headroom.reserve_bytes;
    selection.promotion_ceiling_bytes = availability_ceiling;
    selection.budget_limited_by_availability =
        availability_ceiling < ceiling.max_accounted_bytes;
    selection.retry_ceiling = ceiling;
    selection.retry_ceiling.max_accounted_bytes = availability_ceiling;

    // The node heuristic predicts the final logical plan, while the exact seam
    // and stitch count is discovered late in materialization. Reserve modest
    // headroom in this same generation so a small estimation miss does not
    // discard five seconds of completed work and require a retry.
    uint64_t desired_bytes = std::max(
        requested.max_accounted_bytes,
        requirement_with_headroom(heuristic));
    desired_bytes = std::max(
        desired_bytes,
        requirement_with_headroom(learned.total_accounted_bytes));
    selection.quota_budget.max_accounted_bytes = round_up_budget_bytes(
        std::min(desired_bytes, availability_ceiling),
        availability_ceiling);

    // A previous terminal report can identify a non-byte admission dimension
    // too. Promote only to its measured high-water mark plus headroom, never
    // beyond the existing bounded consumer policy.
    const auto promote_count = [](uint64_t current, uint64_t required,
                                  uint64_t maximum) {
        return std::max(
            current,
            std::min(maximum, requirement_with_headroom(required)));
    };
    selection.quota_budget.max_materialized_facets = promote_count(
        requested.max_materialized_facets, learned.materialized_facets,
        ceiling.max_materialized_facets);
    selection.quota_budget.max_nodes = promote_count(
        requested.max_nodes, learned.nodes, ceiling.max_nodes);
    selection.quota_budget.max_leaves = promote_count(
        requested.max_leaves, learned.leaves, ceiling.max_leaves);
    selection.quota_budget.max_leaf_edges = promote_count(
        requested.max_leaf_edges, learned.leaf_edges,
        ceiling.max_leaf_edges);
    selection.quota_budget.max_stitch_pairs = promote_count(
        requested.max_stitch_pairs, learned.stitch_pairs,
        ceiling.max_stitch_pairs);
    selection.quota_budget.max_selector_nibbles = promote_count(
        requested.max_selector_nibbles, learned.selector_nibbles,
        ceiling.max_selector_nibbles);
    // Normal detached producers are already outside the mouse-up hot path.
    // Couple the exact logical ceiling to the bytes actually admitted by the
    // process quota. Non-byte limits keep the established consumer maxima.
    // Consequently a task cannot consume the whole adaptive policy range after
    // reserving only a smaller estimate, while a sufficiently sized estimate
    // completes in one pass.
    selection.single_pass_budget = ceiling;
    selection.single_pass_budget.max_accounted_bytes =
        selection.quota_budget.max_accounted_bytes;
    return selection;
}

void log_compatibility_budget_selection(
    uint64_t volume_id, const SurfacePaintRevision& revision,
    uint64_t mesh_hash, uint32_t facet_count, uint64_t explicit_node_count,
    const CompatibilityBudgetSelection& selection) noexcept
{
    try {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_budget_select"
                << " result=accepted"
                << " volume_id=" << volume_id
                << " commit_revision=" << revision.commit_revision
                << " mesh_hash=" << mesh_hash
                << " facet_count=" << facet_count
                << " explicit_node_count=" << explicit_node_count
                << " requested_accounted_bytes="
                << selection.requested_accounted_bytes
                << " heuristic_accounted_bytes="
                << selection.heuristic_accounted_bytes
                << " learned_accounted_bytes="
                << selection.learned_accounted_bytes
                << " selected_accounted_bytes="
                << selection.quota_budget.max_accounted_bytes
                << " selected_materialized_facets="
                << selection.quota_budget.max_materialized_facets
                << " selected_nodes=" << selection.quota_budget.max_nodes
                << " selected_leaves=" << selection.quota_budget.max_leaves
                << " selected_leaf_edges="
                << selection.quota_budget.max_leaf_edges
                << " selected_stitch_pairs="
                << selection.quota_budget.max_stitch_pairs
                << " selected_selector_nibbles="
                << selection.quota_budget.max_selector_nibbles
                << " single_pass_ceiling_accounted_bytes="
                << selection.single_pass_budget.max_accounted_bytes
                << " single_pass_ceiling_materialized_facets="
                << selection.single_pass_budget.max_materialized_facets
                << " promotion_ceiling_bytes="
                << selection.promotion_ceiling_bytes
                << " available_physical_bytes="
                << selection.available_physical_bytes
                << " total_physical_bytes="
                << selection.total_physical_bytes
                << " system_reserve_bytes=" << selection.system_reserve_bytes
                << " availability_policy=remaining_headroom_v2"
                << " budget_limited_by_availability="
                << PaintProfiling::bool_flag(
                       selection.budget_limited_by_availability)
                << " dynamically_promoted="
                << PaintProfiling::bool_flag(
                       selection.quota_budget.max_accounted_bytes >
                       selection.requested_accounted_bytes)
                << " retry_full_rebuild_allowed=0"
                << " payload_scan=0 allocation=0";
        });
    } catch (...) {
        // Budget selection is correctness-neutral profiling. A logger failure
        // must not prevent the already-bounded producer from starting.
    }
}

void log_compatibility_single_pass_terminal(
    uint64_t volume_id, const SurfacePaintRevision& revision,
    uint64_t mesh_hash,
    const SurfacePaintCompatibilityBudget& quota_budget,
    const SurfacePaintCompatibilityBudget& single_pass_budget,
    const GpuPaintHierarchyCompatibilityReport& report,
    bool candidate_ready, uint64_t background_total_us) noexcept
{
    try {
        const SurfacePaintCompatibilityMemoryUsage& required =
            report.materialization_report.required;
        const bool within_predicted_quota =
            required.materialized_facets <=
                quota_budget.max_materialized_facets &&
            required.nodes <= quota_budget.max_nodes &&
            required.leaves <= quota_budget.max_leaves &&
            required.leaf_edges <= quota_budget.max_leaf_edges &&
            required.stitch_pairs <= quota_budget.max_stitch_pairs &&
            required.selector_nibbles <=
                quota_budget.max_selector_nibbles &&
            required.total_accounted_bytes <=
                quota_budget.max_accounted_bytes;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_single_pass"
                << " result="
                << (candidate_ready ? "completed" : "failed")
                << " volume_id=" << volume_id
                << " commit_revision=" << revision.commit_revision
                << " mesh_hash=" << mesh_hash
                << " prepare_status="
                << gpu_paint_hierarchy_compatibility_status_name(
                       report.status)
                << " predicted_quota_bytes="
                << quota_budget.max_accounted_bytes
                << " hard_ceiling_bytes="
                << single_pass_budget.max_accounted_bytes
                << " required_accounted_bytes="
                << required.total_accounted_bytes
                << " within_predicted_quota="
                << PaintProfiling::bool_flag(within_predicted_quota)
                << " within_predicted_byte_quota="
                << PaintProfiling::bool_flag(required.total_accounted_bytes <=
                       quota_budget.max_accounted_bytes)
                << " estimation_growth_absorbed="
                << PaintProfiling::bool_flag(
                       candidate_ready && !within_predicted_quota)
                << " full_rebuild_count=0"
                << " background_total_us=" << background_total_us;
        });
    } catch (...) {
        // Terminal publication and quota release must not depend on profiling.
    }
}

enum class CompatibilityQuotaAcquireResult : uint8_t {
    Acquired = 0,
    Cancelled,
    Rejected
};

struct CompatibilityQuotaAcquireSnapshot
{
    uint64_t capacity_bytes = 0u;
    uint64_t reserved_before_bytes = 0u;
    uint64_t reserved_after_bytes = 0u;
    uint64_t waited_us = 0u;
};

class CompatibilityMemoryQuota;

class CompatibilityMemoryLease
{
public:
    CompatibilityMemoryLease() = default;
    ~CompatibilityMemoryLease() { reset(); }
    CompatibilityMemoryLease(const CompatibilityMemoryLease&) = delete;
    CompatibilityMemoryLease& operator=(
        const CompatibilityMemoryLease&) = delete;

    void reset() noexcept;

private:
    friend class CompatibilityMemoryQuota;
    CompatibilityMemoryQuota* m_owner = nullptr;
    uint64_t m_bytes = 0u;
};

class CompatibilityMemoryQuota
{
public:
    CompatibilityMemoryQuota() noexcept
        : m_capacity_bytes(compatibility_global_quota_capacity())
    {}

    uint64_t capacity_bytes() const noexcept { return m_capacity_bytes; }

    CompatibilityQuotaAcquireResult acquire(
        uint64_t requested_bytes, const std::atomic<bool>* cancelled,
        CompatibilityMemoryLease& out_lease,
        CompatibilityQuotaAcquireSnapshot& out_snapshot) noexcept
    {
        out_lease.reset();
        out_snapshot = {};
        out_snapshot.capacity_bytes = m_capacity_bytes;
        if (requested_bytes == std::numeric_limits<uint64_t>::max()) {
            // Unbounded synchronous diagnostic callers are serialized as one
            // exclusive pool user. Production detached requests are finite.
            requested_bytes = m_capacity_bytes;
        }
        if (requested_bytes == 0u || requested_bytes > m_capacity_bytes)
            return CompatibilityQuotaAcquireResult::Rejected;

        const auto wait_start = std::chrono::steady_clock::now();
        try {
            std::unique_lock<std::mutex> lock(m_mutex);
            out_snapshot.reserved_before_bytes = m_reserved_bytes;
            const auto cancellation_requested = [cancelled]() {
                return cancelled != nullptr &&
                    cancelled->load(std::memory_order_acquire);
            };
            if (cancellation_requested())
                return CompatibilityQuotaAcquireResult::Cancelled;
            while (m_reserved_bytes >
                   m_capacity_bytes - requested_bytes) {
                if (cancellation_requested()) {
                    out_snapshot.waited_us = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - wait_start)
                            .count());
                    return CompatibilityQuotaAcquireResult::Cancelled;
                }
                m_changed.wait_for(lock, std::chrono::milliseconds(2));
            }
            if (cancellation_requested()) {
                out_snapshot.waited_us = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - wait_start)
                        .count());
                return CompatibilityQuotaAcquireResult::Cancelled;
            }
            m_reserved_bytes += requested_bytes;
            out_snapshot.reserved_after_bytes = m_reserved_bytes;
            out_snapshot.waited_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - wait_start).count());
            out_lease.m_owner = this;
            out_lease.m_bytes = requested_bytes;
            return CompatibilityQuotaAcquireResult::Acquired;
        } catch (...) {
            return CompatibilityQuotaAcquireResult::Rejected;
        }
    }

    void release(uint64_t bytes) noexcept
    {
        try {
            uint64_t reserved_after = 0u;
            {
                const std::lock_guard<std::mutex> lock(m_mutex);
                m_reserved_bytes = bytes <= m_reserved_bytes ?
                    m_reserved_bytes - bytes : 0u;
                reserved_after = m_reserved_bytes;
            }
            m_changed.notify_all();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_memory_quota"
                    << " result=released"
                    << " released_bytes=" << bytes
                    << " capacity_bytes=" << m_capacity_bytes
                    << " reserved_after_bytes=" << reserved_after
                    << " accounting=compatibility_v2";
            });
        } catch (...) {
            // Quota release precedes profiling. Keep the destructor noexcept;
            // no hierarchy or authority state is owned by this scalar token.
        }
    }

private:
    const uint64_t m_capacity_bytes;
    std::mutex m_mutex;
    std::condition_variable m_changed;
    uint64_t m_reserved_bytes = 0u;
};

void CompatibilityMemoryLease::reset() noexcept
{
    if (m_owner != nullptr)
        m_owner->release(m_bytes);
    m_owner = nullptr;
    m_bytes = 0u;
}

CompatibilityMemoryQuota& compatibility_memory_quota()
{
    // Intentionally process-lifetime: detached workers may outlive GUI-owned
    // resource objects during shutdown. Leaking this tiny synchronization
    // object avoids static-destruction races without retaining any model data.
    static CompatibilityMemoryQuota* quota = new CompatibilityMemoryQuota();
    return *quota;
}

const char* compatibility_quota_result_name(
    CompatibilityQuotaAcquireResult result) noexcept
{
    switch (result) {
    case CompatibilityQuotaAcquireResult::Acquired: return "acquired";
    case CompatibilityQuotaAcquireResult::Cancelled: return "cancelled";
    case CompatibilityQuotaAcquireResult::Rejected: return "rejected";
    }
    return "unknown";
}

void log_compatibility_quota_acquire(
    uint64_t volume_id, const SurfacePaintRevision& revision,
    uint64_t mesh_hash, uint64_t requested_bytes,
    CompatibilityQuotaAcquireResult result,
    const CompatibilityQuotaAcquireSnapshot& snapshot) noexcept
{
    try {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_memory_quota"
                << " result=" << compatibility_quota_result_name(result)
                << " volume_id=" << volume_id
                << " commit_revision=" << revision.commit_revision
                << " mesh_hash=" << mesh_hash
                << " requested_bytes=" << requested_bytes
                << " capacity_bytes=" << snapshot.capacity_bytes
                << " reserved_before_bytes="
                << snapshot.reserved_before_bytes
                << " reserved_after_bytes="
                << snapshot.reserved_after_bytes
                << " waited_us=" << snapshot.waited_us
                << " worker_wait_allowed=1 gui_wait=0"
                << " accounting=compatibility_v2";
        });
    } catch (...) {
        // Quota ownership is represented solely by CompatibilityMemoryLease;
        // diagnostic failure cannot change admission or release semantics.
    }
}

constexpr uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr uint64_t kFnvPrime  = 1099511628211ULL;

void append_byte(uint64_t& hash, uint8_t value)
{
    hash ^= value;
    hash *= kFnvPrime;
}

template<class Integer> void append_integer(uint64_t& hash, Integer value)
{
    for (size_t byte = 0u; byte < sizeof(Integer); ++byte)
        append_byte(hash, static_cast<uint8_t>((value >> (8u * byte)) & static_cast<Integer>(0xffu)));
}

bool is_authority_stage(GpuPaintHierarchyRolloutStage stage)
{
    return gpu_paint_hierarchy_authority_enabled(stage);
}

bool full_compatibility_verify_enabled()
{
    if (const char* value =
            std::getenv("CREALITY_PAINT_FULL_COMPAT_VERIFY"))
        return std::strtol(value, nullptr, 10) != 0;
    return false;
}

GpuPaintHierarchyCompatibilityStatus map_materialization_failure(SurfacePaintCompatibilityResult result)
{
    return result == SurfacePaintCompatibilityResult::BudgetExceeded ? GpuPaintHierarchyCompatibilityStatus::BudgetExceeded :
                                                                       GpuPaintHierarchyCompatibilityStatus::MaterializationRejected;
}

bool store_matches(const SurfacePaintSparseStructuralStore&    store,
                   const SurfacePaintRevision&                 revision,
                   const SurfacePaintSparseStructuralIdentity& identity)
{
    return store.revision() == revision && store.identity() == identity;
}

// Detached compatibility work outlives Phase-1 GL resources. Keying the lane
// by the stable ModelVolume/mesh identity keeps that work serialized even when
// a gizmo teardown destroys one task handle and a re-entry creates another.
// Lanes are tiny process-lifetime scalar records: retaining them preserves the
// learned high-water usage across task reset/publication without retaining any
// mesh, Store, candidate, annotation, or GL resource.
std::shared_ptr<GpuPaintHierarchyCompatibilityProducerLane>
compatibility_materialization_lane(
    uint64_t volume_id, uint64_t mesh_hash)
{
    using LaneKey = std::pair<uint64_t, uint64_t>;
    static std::mutex registry_mutex;
    static std::map<
        LaneKey,
        std::shared_ptr<GpuPaintHierarchyCompatibilityProducerLane>> registry;
    const std::lock_guard<std::mutex> lock(registry_mutex);
    const LaneKey key{volume_id, mesh_hash};
    auto it = registry.find(key);
    if (it != registry.end())
        return it->second;
    auto lane = std::make_shared<
        GpuPaintHierarchyCompatibilityProducerLane>();
    registry.emplace(key, lane);
    return lane;
}

// Detached workers must never let an exceptional std::mutex/scheduler failure
// escape the thread entry point: that would terminate the process and strand
// the queued/running claim. Convert the rare system failure into an ordinary
// failed/cancelled producer; callers remain fail-closed and may retry later.
bool try_lock_compatibility_producer_lane(
    GpuPaintHierarchyCompatibilityProducerLane& lane,
    const std::atomic<bool>& cancelled) noexcept
{
    try {
        while (!lane.execution_mutex.try_lock()) {
            if (cancelled.load(std::memory_order_acquire))
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool compatibility_topologies_equal(const SurfacePaintCompatibilityTopology& lhs,
                                    const SurfacePaintCompatibilityTopology& rhs)
{
    return lhs.topology_version == rhs.topology_version &&
           lhs.facet_count == rhs.facet_count && lhs.facet_edges == rhs.facet_edges;
}

uint64_t compatibility_topology_hash(const SurfacePaintCompatibilityTopology& topology)
{
    uint64_t hash = kFnvOffset;
    append_integer(hash, topology.topology_version);
    append_integer(hash, topology.facet_count);
    append_integer(hash, static_cast<uint64_t>(topology.facet_edges.size()));
    for (const SurfacePaintCompatibilityFacetAdjacency& edge : topology.facet_edges) {
        append_integer(hash, edge.facet_id);
        append_integer(hash, edge.source_edge);
        append_integer(hash, edge.neighbor_facet_id);
        append_integer(hash, edge.neighbor_source_edge);
        append_integer(hash, static_cast<uint8_t>(edge.reverse_interval));
    }
    return hash;
}

SurfacePaintCompatibilityResult build_frozen_compatibility_topology(
    const TriangleMesh& mesh, SurfacePaintCompatibilityTopology& out_topology)
{
    SurfacePaintFacetTopology frozen_topology;
    PaintTopologyBuildReport  topology_report;
    if (surface_paint_build_facet_topology(mesh.its, frozen_topology, topology_report) !=
        PaintTopologyBuildResult::Success)
        return SurfacePaintCompatibilityResult::InvalidTopology;
    return gpu_paint_build_hierarchy_compatibility_topology(mesh, frozen_topology,
                                                             out_topology);
}

SurfacePaintCompatibilityResult make_barrier(uint64_t                                            volume_id,
                                             const SurfacePaintRevision&                         revision,
                                             const SurfacePaintSparseStructuralIdentity&         identity,
                                             bool                                                composed_projection,
                                             const SurfacePaintCompatibilityMaterializationPlan& plan,
                                             uint64_t                                            verified_plan_hash,
                                             SurfacePaintCompatibilityBarrierToken&              out_token)
{
    SurfacePaintCompatibilityBarrierRequest request;
    request.volume_id                    = volume_id;
    request.mesh_revision                = revision.mesh_revision;
    request.domain_revision              = revision.domain_revision;
    request.commit_revision              = revision.commit_revision;
    request.store_logical_hash           = identity.visible_hash;
    request.committed_snapshot_published = true;
    request.has_pending_work             = false;
    request.expected_hierarchy_hash = composed_projection ?
        identity.visible_hash : plan.source_hierarchy_hash;
    // The caller already recomputed and compared the plan hash; the verified
    // variant skips the second full plan-hash pass (O(plan) per commit).
    if (!composed_projection)
        return surface_paint_make_compatibility_barrier_token_verified(
            request, plan, verified_plan_hash, out_token);

    // Inherited authority is an overlay, while the plan describes its exact
    // composition with the immutable legacy baseline. Bind the obligation to
    // the overlay Store identity; the candidate receipt and annotation token
    // independently bind the composed selector payload.
    if (verified_plan_hash == 0u || verified_plan_hash != plan.plan_hash)
        return SurfacePaintCompatibilityResult::PlanMismatch;
    SurfacePaintCompatibilityBarrierToken token;
    token.volume_id = request.volume_id;
    token.mesh_revision = request.mesh_revision;
    token.domain_revision = request.domain_revision;
    token.commit_revision = request.commit_revision;
    token.store_logical_hash = identity.visible_hash;
    token.hierarchy_hash = identity.visible_hash;
    token.materialization_plan_hash = plan.plan_hash;
    token.facet_count = plan.facet_count;
    token.selector_bit_count = static_cast<uint64_t>(
        plan.selector_nibbles.size()) * 4u;
    uint64_t hash = kFnvOffset;
    append_integer(hash, kSurfacePaintCompatibilityBarrierVersion);
    append_integer(hash, token.volume_id);
    append_integer(hash, token.mesh_revision);
    append_integer(hash, token.domain_revision);
    append_integer(hash, token.commit_revision);
    append_integer(hash, token.store_logical_hash);
    append_integer(hash, token.hierarchy_hash);
    append_integer(hash, token.materialization_plan_hash);
    append_integer(hash, token.facet_count);
    append_integer(hash, token.selector_bit_count);
    token.input_hash = hash;
    out_token = token;
    return SurfacePaintCompatibilityResult::Success;
}
constexpr size_t kInvalidProjectionNodeIndex =
    std::numeric_limits<size_t>::max();

bool projection_cancelled(const std::atomic<bool>* cancellation_requested)
{
    return cancellation_requested != nullptr &&
        cancellation_requested->load(std::memory_order_acquire);
}

struct ProjectionInputCell
{
    SurfacePaintHierarchyNodeKind kind =
        SurfacePaintHierarchyNodeKind::Uniform;
    SurfacePaintState state = SurfacePaintState::Unpainted;
    SurfacePaintSubdivision subdivision = SurfacePaintSubdivision::Red;
};

// One canonical facet is stored breadth-first: (level, child_path). A cursor
// per level lets the zipper consume exact children in that same order while
// skipping branches hidden by an overlay Uniform ancestor. Every input node
// is therefore inspected at most once; there is no key map and no repeated
// lower_bound over a million-node snapshot.
class ProjectionFacetInput
{
public:
    bool initialize(const SurfacePaintHierarchySnapshot& snapshot,
                    size_t begin, size_t end, bool present,
                    SurfacePaintState implicit_state)
    {
        m_snapshot = &snapshot;
        m_present = present;
        m_implicit_state = implicit_state;
        m_level_begin.fill(begin);
        m_level_end.fill(begin);
        m_level_cursor.fill(begin);
        if (!present)
            return begin == end;
        if (begin >= end)
            return false;

        const uint32_t facet_id = snapshot.nodes[begin].key.facet_id;
        size_t cursor = begin;
        for (uint16_t level = 0u; level <= kSurfacePaintMaxLevel; ++level) {
            m_level_begin[level] = cursor;
            while (cursor < end &&
                   snapshot.nodes[cursor].key.facet_id == facet_id &&
                   snapshot.nodes[cursor].key.level == level)
                ++cursor;
            m_level_end[level] = cursor;
            m_level_cursor[level] = m_level_begin[level];
        }
        return cursor == end && m_level_end[0u] - m_level_begin[0u] == 1u &&
            snapshot.nodes[m_level_begin[0u]].key ==
                surface_paint_root_cell_key(facet_id);
    }

    bool root(ProjectionInputCell& out) const
    {
        if (!m_present) {
            out = {SurfacePaintHierarchyNodeKind::Uniform,
                   m_implicit_state};
            return true;
        }
        return make_cell(m_snapshot->nodes[m_level_begin[0u]], out);
    }

    bool child(const ProjectionInputCell& parent,
               const SurfacePaintCellKey& child_key,
               ProjectionInputCell& out)
    {
        if (parent.kind == SurfacePaintHierarchyNodeKind::Uniform) {
            out = parent;
            return true;
        }
        if (parent.kind != SurfacePaintHierarchyNodeKind::Mixed ||
            child_key.level == 0u ||
            child_key.level > kSurfacePaintMaxLevel)
            return false;

        size_t& cursor = m_level_cursor[child_key.level];
        const size_t end = m_level_end[child_key.level];
        while (cursor < end &&
               m_snapshot->nodes[cursor].key < child_key)
            ++cursor;
        if (cursor >= end ||
            m_snapshot->nodes[cursor].key != child_key)
            return false;
        return make_cell(m_snapshot->nodes[cursor++], out);
    }

private:
    static bool make_cell(const SurfacePaintHierarchyNodeSnapshot& node,
                          ProjectionInputCell& out)
    {
        if (node.kind == SurfacePaintHierarchyNodeKind::Uniform) {
            if (!surface_paint_hierarchy_state_is_valid(node.state))
                return false;
        } else if (node.kind == SurfacePaintHierarchyNodeKind::Mixed) {
            if (node.state != SurfacePaintState::Invalid)
                return false;
        } else {
            return false;
        }
        out = {node.kind, node.state, node.subdivision};
        return true;
    }

    const SurfacePaintHierarchySnapshot* m_snapshot = nullptr;
    bool m_present = false;
    SurfacePaintState m_implicit_state = SurfacePaintState::Unpainted;
    std::array<size_t, kSurfacePaintMaxLevel + 1u> m_level_begin{};
    std::array<size_t, kSurfacePaintMaxLevel + 1u> m_level_end{};
    std::array<size_t, kSurfacePaintMaxLevel + 1u> m_level_cursor{};
};

struct ProjectionPendingCell
{
    SurfacePaintCellKey key;
    ProjectionInputCell baseline;
    ProjectionInputCell overlay;
};

struct ProjectionRawNode
{
    SurfacePaintCellKey key;
    SurfacePaintHierarchyNodeKind kind =
        SurfacePaintHierarchyNodeKind::Uniform;
    SurfacePaintState state = SurfacePaintState::Unpainted;
    SurfacePaintSubdivision subdivision = SurfacePaintSubdivision::Red;
    std::array<size_t, kSurfacePaintChildCount> children{{
        kInvalidProjectionNodeIndex, kInvalidProjectionNodeIndex,
        kInvalidProjectionNodeIndex, kInvalidProjectionNodeIndex}};
};

struct ProjectionMixedParent
{
    size_t raw_node_index = kInvalidProjectionNodeIndex;
    ProjectionPendingCell input;
};

class CanonicalInheritedProjectionComposer
{
public:
    explicit CanonicalInheritedProjectionComposer(
        const std::atomic<bool>* cancellation_requested)
        : m_cancellation_requested(cancellation_requested)
    {}

    SurfacePaintCompatibilityResult compose(
        const SurfacePaintHierarchySnapshot& baseline,
        const SurfacePaintHierarchySnapshot& overlay,
        uint32_t facet_count,
        SurfacePaintHierarchySnapshot& out_composed)
    {
        if (baseline.snapshot_version != kSurfacePaintHierarchySnapshotVersion ||
            overlay.snapshot_version != kSurfacePaintHierarchySnapshotVersion ||
            baseline.default_state != SurfacePaintState::Unpainted ||
            overlay.default_state != SurfacePaintState::Inherited)
            return SurfacePaintCompatibilityResult::InvalidSnapshot;
        if (baseline.nodes.size() >
            std::numeric_limits<size_t>::max() - overlay.nodes.size())
            return SurfacePaintCompatibilityResult::BudgetExceeded;

        SurfacePaintHierarchySnapshot candidate;
        candidate.default_state = SurfacePaintState::Unpainted;
        candidate.nodes.reserve(
            baseline.nodes.size() + overlay.nodes.size());

        size_t baseline_begin = 0u;
        size_t overlay_begin = 0u;
        while (baseline_begin < baseline.nodes.size() ||
               overlay_begin < overlay.nodes.size()) {
            if (poll_cancel())
                return SurfacePaintCompatibilityResult::PendingWork;

            const bool have_baseline = baseline_begin < baseline.nodes.size();
            const bool have_overlay = overlay_begin < overlay.nodes.size();
            const uint32_t baseline_facet = have_baseline ?
                baseline.nodes[baseline_begin].key.facet_id :
                std::numeric_limits<uint32_t>::max();
            const uint32_t overlay_facet = have_overlay ?
                overlay.nodes[overlay_begin].key.facet_id :
                std::numeric_limits<uint32_t>::max();
            const uint32_t facet_id =
                std::min(baseline_facet, overlay_facet);
            if (facet_id >= facet_count)
                return SurfacePaintCompatibilityResult::FacetOutOfRange;

            const bool baseline_present = baseline_facet == facet_id;
            const bool overlay_present = overlay_facet == facet_id;
            const size_t baseline_end = baseline_present ?
                facet_end(baseline, baseline_begin) : baseline_begin;
            const size_t overlay_end = overlay_present ?
                facet_end(overlay, overlay_begin) : overlay_begin;

            if (!overlay_present) {
                // The overlay is transparent for this complete facet, so its
                // already-canonical baseline range is also the exact result.
                candidate.nodes.insert(candidate.nodes.end(),
                    baseline.nodes.begin() + baseline_begin,
                    baseline.nodes.begin() + baseline_end);
            } else {
                const SurfacePaintCompatibilityResult result = compose_facet(
                    facet_id, baseline, baseline_begin, baseline_end,
                    baseline_present, overlay, overlay_begin, overlay_end,
                    candidate.nodes);
                if (result != SurfacePaintCompatibilityResult::Success)
                    return result;
            }
            baseline_begin = baseline_end;
            overlay_begin = overlay_end;
        }

        out_composed = std::move(candidate);
        return SurfacePaintCompatibilityResult::Success;
    }

private:
    static size_t facet_end(const SurfacePaintHierarchySnapshot& snapshot,
                            size_t begin)
    {
        const uint32_t facet_id = snapshot.nodes[begin].key.facet_id;
        size_t end = begin + 1u;
        while (end < snapshot.nodes.size() &&
               snapshot.nodes[end].key.facet_id == facet_id)
            ++end;
        return end;
    }

    bool poll_cancel()
    {
        ++m_poll_counter;
        return (m_poll_counter & 0x0fffu) == 0u &&
            projection_cancelled(m_cancellation_requested);
    }

    static bool evaluate(const ProjectionInputCell& baseline,
                         const ProjectionInputCell& overlay,
                         ProjectionRawNode& out)
    {
        if (overlay.kind == SurfacePaintHierarchyNodeKind::Uniform) {
            if (overlay.state == SurfacePaintState::Inherited) {
                if (baseline.kind == SurfacePaintHierarchyNodeKind::Uniform) {
                    if (!surface_paint_state_is_valid(baseline.state))
                        return false;
                    out.kind = SurfacePaintHierarchyNodeKind::Uniform;
                    out.state = baseline.state;
                    return true;
                }
                if (baseline.kind != SurfacePaintHierarchyNodeKind::Mixed)
                    return false;
                out.subdivision = baseline.subdivision;
                out.kind = SurfacePaintHierarchyNodeKind::Mixed;
                out.state = SurfacePaintState::Invalid;
                return true;
            }
            if (!surface_paint_state_is_valid(overlay.state))
                return false;
            out.kind = SurfacePaintHierarchyNodeKind::Uniform;
            out.state = overlay.state;
            return true;
        }
        if (overlay.kind != SurfacePaintHierarchyNodeKind::Mixed ||
            overlay.state != SurfacePaintState::Invalid)
            return false;
        if (baseline.kind == SurfacePaintHierarchyNodeKind::Mixed && baseline.subdivision != overlay.subdivision)
            return false;
        out.subdivision = overlay.subdivision;
        out.kind = SurfacePaintHierarchyNodeKind::Mixed;
        out.state = SurfacePaintState::Invalid;
        return true;
    }

    SurfacePaintCompatibilityResult compose_facet(
        uint32_t facet_id,
        const SurfacePaintHierarchySnapshot& baseline,
        size_t baseline_begin, size_t baseline_end, bool baseline_present,
        const SurfacePaintHierarchySnapshot& overlay,
        size_t overlay_begin, size_t overlay_end,
        SurfacePaintHierarchyNodes& output)
    {
        ProjectionFacetInput baseline_input;
        ProjectionFacetInput overlay_input;
        if (!baseline_input.initialize(
                baseline, baseline_begin, baseline_end, baseline_present,
                baseline.default_state) ||
            !overlay_input.initialize(
                overlay, overlay_begin, overlay_end, true,
                overlay.default_state))
            return SurfacePaintCompatibilityResult::InvalidSnapshot;

        ProjectionPendingCell root;
        root.key = surface_paint_root_cell_key(facet_id);
        if (!baseline_input.root(root.baseline) ||
            !overlay_input.root(root.overlay))
            return SurfacePaintCompatibilityResult::InvalidSnapshot;

        std::array<std::vector<ProjectionRawNode>,
                   kSurfacePaintMaxLevel + 1u> levels;
        std::vector<ProjectionPendingCell> current;
        current.emplace_back(root);
        uint16_t deepest_level = 0u;
        for (uint16_t level = 0u; !current.empty(); ++level) {
            if (level > kSurfacePaintMaxLevel)
                return SurfacePaintCompatibilityResult::InvalidSnapshot;
            deepest_level = level;
            std::vector<ProjectionMixedParent> mixed_parents;
            levels[level].reserve(current.size());
            for (const ProjectionPendingCell& pending : current) {
                if (poll_cancel())
                    return SurfacePaintCompatibilityResult::PendingWork;
                ProjectionRawNode raw;
                raw.key = pending.key;
                if (!evaluate(pending.baseline, pending.overlay, raw))
                    return SurfacePaintCompatibilityResult::InvalidSnapshot;
                const size_t raw_index = levels[level].size();
                levels[level].emplace_back(raw);
                if (raw.kind == SurfacePaintHierarchyNodeKind::Mixed) {
                    if (level == kSurfacePaintMaxLevel)
                        return SurfacePaintCompatibilityResult::InvalidSnapshot;
                    mixed_parents.push_back({raw_index, pending});
                }
            }

            std::vector<ProjectionPendingCell> next;
            if (mixed_parents.size() >
                std::numeric_limits<size_t>::max() /
                    kSurfacePaintChildCount)
                return SurfacePaintCompatibilityResult::BudgetExceeded;
            next.reserve(mixed_parents.size() * kSurfacePaintChildCount);
            // child ordinal is the outer loop because child_path stores the
            // root-most ordinal in the least-significant bits. This is the
            // canonical (level,path) order required by snapshot validation.
            for (uint8_t child = 0u; child < kSurfacePaintChildCount;
                 ++child) {
                for (ProjectionMixedParent& parent : mixed_parents) {
                    if (child >= surface_paint_subdivision_child_count(levels[level][parent.raw_node_index].subdivision)) continue;
                    ProjectionPendingCell pending;
                    if (!surface_paint_child_cell_key(
                            parent.input.key,
                            static_cast<SurfacePaintChild>(child),
                            pending.key) ||
                        !baseline_input.child(
                            parent.input.baseline, pending.key,
                            pending.baseline) ||
                        !overlay_input.child(
                            parent.input.overlay, pending.key,
                            pending.overlay))
                        return SurfacePaintCompatibilityResult::InvalidSnapshot;
                    levels[level][parent.raw_node_index].children[child] =
                        next.size();
                    next.emplace_back(pending);
                }
            }
            current = std::move(next);
        }

        // Composition can make a formerly mixed overlay uniform (for example,
        // one explicit Material1 child over a Material1 legacy baseline).
        // Collapse bottom-up before emission so the output retains the exact
        // canonical grammar without rebuilding a mutable std::map hierarchy.
        for (int level = static_cast<int>(deepest_level) - 1;
             level >= 0; --level) {
            for (ProjectionRawNode& node : levels[static_cast<size_t>(level)]) {
                if (node.kind != SurfacePaintHierarchyNodeKind::Mixed)
                    continue;
                SurfacePaintState uniform_state = SurfacePaintState::Invalid;
                bool all_uniform = true;
                for (uint8_t child = 0u; child < surface_paint_subdivision_child_count(node.subdivision);
                     ++child) {
                    const size_t child_index = node.children[child];
                    if (child_index == kInvalidProjectionNodeIndex ||
                        child_index >= levels[static_cast<size_t>(level) + 1u]
                                           .size())
                        return SurfacePaintCompatibilityResult::InvalidSnapshot;
                    const ProjectionRawNode& child_node =
                        levels[static_cast<size_t>(level) + 1u][child_index];
                    if (child_node.kind !=
                        SurfacePaintHierarchyNodeKind::Uniform) {
                        all_uniform = false;
                        break;
                    }
                    if (child == 0u)
                        uniform_state = child_node.state;
                    else if (child_node.state != uniform_state) {
                        all_uniform = false;
                        break;
                    }
                }
                if (all_uniform) {
                    node.kind = SurfacePaintHierarchyNodeKind::Uniform;
                    node.state = uniform_state;
                    node.subdivision = SurfacePaintSubdivision::Red;
                }
            }
        }

        const ProjectionRawNode& root_result = levels[0u].front();
        if (root_result.kind == SurfacePaintHierarchyNodeKind::Uniform &&
            root_result.state == SurfacePaintState::Unpainted)
            return SurfacePaintCompatibilityResult::Success;

        std::vector<size_t> reachable{0u};
        for (uint16_t level = 0u; !reachable.empty(); ++level) {
            if (level > deepest_level)
                return SurfacePaintCompatibilityResult::InvalidSnapshot;
            for (const size_t index : reachable) {
                if (index >= levels[level].size())
                    return SurfacePaintCompatibilityResult::InvalidSnapshot;
                const ProjectionRawNode& node = levels[level][index];
                output.push_back({node.key, node.kind, node.state, node.subdivision});
            }
            std::vector<size_t> next;
            for (uint8_t child = 0u; child < kSurfacePaintChildCount;
                 ++child) {
                for (const size_t index : reachable) {
                    const ProjectionRawNode& node = levels[level][index];
                    if (node.kind == SurfacePaintHierarchyNodeKind::Mixed && child < surface_paint_subdivision_child_count(node.subdivision))
                        next.emplace_back(node.children[child]);
                }
            }
            reachable = std::move(next);
        }
        return SurfacePaintCompatibilityResult::Success;
    }

    const std::atomic<bool>* m_cancellation_requested = nullptr;
    uint64_t m_poll_counter = 0u;
};

SurfacePaintCompatibilityResult compose_inherited_legacy_projection(
    uint64_t volume_id,
    uint32_t facet_count,
    const SurfacePaintRevision& revision,
    const TriangleSelector::TriangleSplittingData& baseline,
    const SurfacePaintHierarchySnapshot& overlay,
    const std::atomic<bool>* cancellation_requested,
    SurfacePaintHierarchySnapshot& out_composed)
{
    if (volume_id == kSurfacePaintInvalidVolumeId || facet_count == 0u ||
        overlay.default_state != SurfacePaintState::Inherited)
        return SurfacePaintCompatibilityResult::InvalidInput;
    if (projection_cancelled(cancellation_requested))
        return SurfacePaintCompatibilityResult::PendingWork;

    // Normalize and compose bounded facet ranges. Retaining a mutable Store
    // for the entire imported annotation used several GB before compatibility
    // even reached its plan budget. Only final immutable nodes survive a batch.
    const auto started = std::chrono::steady_clock::now();
    const auto& mappings = baseline.triangles_to_split;
    const auto& bits = baseline.bitstream;
    if (mappings.empty() != bits.empty() ||
        !surface_paint_hierarchy_snapshot_is_valid(overlay))
        return SurfacePaintCompatibilityResult::InvalidSnapshot;
    size_t previous_end = 0u;
    int previous_facet = -1;
    for (size_t i = 0u; i < mappings.size(); ++i) {
        if ((i & 4095u) == 0u && projection_cancelled(cancellation_requested))
            return SurfacePaintCompatibilityResult::PendingWork;
        const auto& mapping = mappings[i];
        const size_t end = i + 1u < mappings.size() ?
            size_t(mappings[i + 1u].bitstream_start_idx) : bits.size();
        if (mapping.triangle_idx <= previous_facet || mapping.triangle_idx < 0 ||
            uint32_t(mapping.triangle_idx) >= facet_count || mapping.bitstream_start_idx < 0 ||
            size_t(mapping.bitstream_start_idx) != previous_end ||
            end <= previous_end || end > bits.size() || (end - previous_end) % 4u != 0u)
            return SurfacePaintCompatibilityResult::InvalidSnapshot;
        previous_end = end;
        previous_facet = mapping.triangle_idx;
    }
    SurfacePaintHierarchySnapshot composed;
    composed.default_state = SurfacePaintState::Unpainted;
    CanonicalInheritedProjectionComposer composer(cancellation_requested);
    size_t mapping_begin = 0u, overlay_begin = 0u, batches = 0u;
    uint64_t peak_batch_nodes = 0u;
    constexpr size_t target_bits = 262144u;
    constexpr size_t max_root_bits = 4u * 1024u * 1024u;
    auto budget = PaintDomainBudget::unlimited();
    budget.max_nodes = 1024u * 1024u;
    budget.max_cpu_bytes = 256ull << 20;
    SurfacePaintStoreRevision store_revision;
    store_revision.mesh_revision = revision.mesh_revision;
    store_revision.domain_revision = revision.domain_revision;
    store_revision.commit_revision = revision.commit_revision;
    while (mapping_begin < mappings.size() || overlay_begin < overlay.nodes.size()) {
        if (projection_cancelled(cancellation_requested))
            return SurfacePaintCompatibilityResult::PendingWork;
        size_t mapping_end = mapping_begin;
        const size_t first_bit = mapping_begin < mappings.size() ?
            size_t(mappings[mapping_begin].bitstream_start_idx) : bits.size();
        size_t end_bit = first_bit;
        do {
            if (mapping_end == mappings.size()) break;
            const size_t next_bit = mapping_end + 1u < mappings.size() ?
                size_t(mappings[mapping_end + 1u].bitstream_start_idx) : bits.size();
            if (next_bit - end_bit > max_root_bits)
                return SurfacePaintCompatibilityResult::BudgetExceeded;
            end_bit = next_bit;
            ++mapping_end;
        } while (end_bit - first_bit < target_bits);
        const uint32_t facet_end = mapping_end < mappings.size() ?
            uint32_t(mappings[mapping_end].triangle_idx) : facet_count;
        size_t overlay_end = overlay_begin;
        while (overlay_end < overlay.nodes.size() && overlay.nodes[overlay_end].key.facet_id < facet_end)
            ++overlay_end;
        if (mapping_end == mapping_begin && overlay_end == overlay_begin)
            return SurfacePaintCompatibilityResult::FacetOutOfRange;
        SurfacePaintHierarchySnapshot batch_baseline;
        if (mapping_end != mapping_begin) {
            TriangleSelector::TriangleSplittingData input_data;
            input_data.bitstream.insert(input_data.bitstream.end(),
                bits.begin() + first_bit, bits.begin() + end_bit);
            input_data.triangles_to_split.reserve(mapping_end - mapping_begin);
            for (size_t i = mapping_begin; i < mapping_end; ++i)
                input_data.triangles_to_split.emplace_back(mappings[i].triangle_idx,
                    int(size_t(mappings[i].bitstream_start_idx) - first_bit));
            SurfacePaintLegacyVolumeInput input;
            input.volume_id = volume_id;
            input.facet_count = facet_count;
            input.default_state = SurfacePaintState::Unpainted;
            input.legacy_data = &input_data;
            SurfacePaintStore batch_store;
            PaintDomainPreflightReport preflight;
            if (surface_paint_preflight_legacy_volume(store_revision, budget, input,
                    batch_store, preflight) != PaintDomainPreflightResult::ShadowStoreAccepted) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_hierarchy_compatibility_inherited_compose"
                        << " stage=batch_preflight result=rejected batch=" << batches
                        << " reason=" << paint_domain_preflight_failure_name(preflight.failure)
                        << " first_facet=" << mappings[mapping_begin].triangle_idx;
                });
                return preflight.failure == PaintDomainPreflightFailure::MaxNodesExceeded ||
                    preflight.failure == PaintDomainPreflightFailure::CpuBudgetExceeded ?
                    SurfacePaintCompatibilityResult::BudgetExceeded :
                    SurfacePaintCompatibilityResult::InvalidSnapshot;
            }
            auto batch_snapshot = batch_store.snapshot();
            if (batch_snapshot.volumes.size() != 1u)
                return SurfacePaintCompatibilityResult::InvalidSnapshot;
            batch_baseline = std::move(batch_snapshot.volumes.front().hierarchy);
        } // Release the mutable Store and normalized seeds before composition.
        SurfacePaintHierarchySnapshot batch_overlay;
        batch_overlay.default_state = SurfacePaintState::Inherited;
        batch_overlay.nodes.insert(batch_overlay.nodes.end(),
            overlay.nodes.begin() + overlay_begin, overlay.nodes.begin() + overlay_end);
        SurfacePaintHierarchySnapshot batch_composed;
        const auto result = composer.compose(batch_baseline, batch_overlay, facet_count, batch_composed);
        if (result != SurfacePaintCompatibilityResult::Success) return result;
        peak_batch_nodes = std::max(peak_batch_nodes, uint64_t(batch_baseline.nodes.size()));
        composed.nodes.insert(composed.nodes.end(), batch_composed.nodes.begin(), batch_composed.nodes.end());
        mapping_begin = mapping_end;
        overlay_begin = overlay_end;
        ++batches;
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_compatibility_inherited_compose"
            << " stage=canonical_zipper result=success algorithm=bounded_facet_batches"
            << " batches=" << batches << " peak_baseline_batch_nodes=" << peak_batch_nodes
            << " overlay_nodes=" << overlay.nodes.size()
            << " composed_nodes=" << composed.nodes.size()
            << " whole_volume_mutable_map=0"
            << " elapsed_us=" << std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started).count();
    });
    if (projection_cancelled(cancellation_requested))
        return SurfacePaintCompatibilityResult::PendingWork;
    out_composed = std::move(composed);
    return SurfacePaintCompatibilityResult::Success;
}

} // namespace

void GpuPaintHierarchyCompatibilityLaneTicket::reset() noexcept
{
    m_lane.reset();
    m_volume_id = std::numeric_limits<uint64_t>::max();
    m_mesh_hash = 0u;
}

bool gpu_paint_capture_hierarchy_compatibility_lane(
    uint64_t volume_id, uint64_t mesh_hash,
    GpuPaintHierarchyCompatibilityLaneTicket& out_ticket) noexcept
{
    // A caller may reuse its resource-owned ticket across retries. Clear it
    // before validation/allocation so failure can never leave an older mesh's
    // lane looking like the producer observed by this request.
    out_ticket.reset();
    if (volume_id == std::numeric_limits<uint64_t>::max() || mesh_hash == 0u)
        return false;
    try {
        GpuPaintHierarchyCompatibilityLaneTicket prepared;
        prepared.m_lane = compatibility_materialization_lane(
            volume_id, mesh_hash);
        prepared.m_volume_id = volume_id;
        prepared.m_mesh_hash = mesh_hash;
        out_ticket = std::move(prepared);
        return true;
    } catch (...) {
        return false;
    }
}

GpuPaintHierarchyCompatibilityLaneStatus
gpu_paint_poll_hierarchy_compatibility_lane(
    const GpuPaintHierarchyCompatibilityLaneTicket& ticket) noexcept
{
    if (ticket.m_lane == nullptr)
        return GpuPaintHierarchyCompatibilityLaneStatus::Invalid;

    // claims is incremented before worker launch, so it covers both queued and
    // executing producers. The mutex check protects against a synchronous
    // owner-thread producer that does not own a detached-worker claim.
    try {
        if (ticket.m_lane->producer_claims.load(
                std::memory_order_acquire) != 0u)
            return GpuPaintHierarchyCompatibilityLaneStatus::Busy;
        if (!ticket.m_lane->execution_mutex.try_lock())
            return GpuPaintHierarchyCompatibilityLaneStatus::Busy;
        const bool claimed_after_lock =
            ticket.m_lane->producer_claims.load(
                std::memory_order_acquire) != 0u;
        ticket.m_lane->execution_mutex.unlock();
        return claimed_after_lock ?
            GpuPaintHierarchyCompatibilityLaneStatus::Busy :
            GpuPaintHierarchyCompatibilityLaneStatus::Idle;
    } catch (...) {
        // An observation failure can never authorize GUI materialization. The
        // caller treats Invalid as a fail-closed scheduling fault and retires
        // the ticket instead of spinning forever inside a noexcept poll.
        return GpuPaintHierarchyCompatibilityLaneStatus::Invalid;
    }
}

struct GpuPaintHierarchyCompatibilityPrewarmTask::State
{
    std::mutex completion_mutex;
    std::function<void()> completion_callback;
    bool completion_notified = false;
    void notify_completion() noexcept {
        std::function<void()> notify;
        try {
            std::lock_guard<std::mutex> lock(completion_mutex);
            if (completion_notified || !completion_callback) return;
            completion_notified = true;
            notify = completion_callback;
        } catch (...) { return; }
        try { if (notify) notify(); } catch (...) {}
    }
    std::atomic<GpuPaintHierarchyCompatibilityPrewarmStatus> status{
        GpuPaintHierarchyCompatibilityPrewarmStatus::Running};
    std::atomic<bool> cancelled{false};
    std::shared_ptr<GpuPaintHierarchyCompatibilityProducerLane> worker_lane;
    SurfacePaintCompatibilityResult result =
        SurfacePaintCompatibilityResult::InvalidInput;
    uint64_t volume_id = std::numeric_limits<uint64_t>::max();
    uint64_t mesh_hash = 0u;
    uint64_t mesh_revision = 0u;
    uint32_t facet_count = 0u;
    uint64_t topology_us = 0u;
    uint64_t canonical_us = 0u;
    uint64_t total_us = 0u;
    std::shared_ptr<const SurfacePaintCompatibilityTopology> topology;
    std::shared_ptr<const SurfacePaintCanonicalCompatibilityTopology>
        canonical_topology;
};

struct GpuPaintHierarchyCompatibilityMaterializationTask::State
{
    std::mutex completion_mutex;
    std::function<void()> completion_callback;
    bool completion_notified = false;
    void notify_completion() noexcept {
        std::function<void()> notify;
        try {
            std::lock_guard<std::mutex> lock(completion_mutex);
            if (completion_notified || !completion_callback) return;
            completion_notified = true;
            notify = completion_callback;
        } catch (...) { return; }
        try { if (notify) notify(); } catch (...) {}
    }
    // Destroy after the candidate, including when cancellation drops the GUI
    // handle before the worker finishes releasing its private allocations.
    std::shared_ptr<const void> preparation_lifetime;
    std::atomic<GpuPaintHierarchyCompatibilityPrewarmStatus> status{
        GpuPaintHierarchyCompatibilityPrewarmStatus::Running};
    std::atomic<bool> cancelled{false};
    // All generations for one mesh share this lane. Only one large exact plan
    // build may execute at a time; superseded queued generations notice their
    // cancellation before acquiring it and release captured snapshots early.
    std::shared_ptr<GpuPaintHierarchyCompatibilityProducerLane> worker_lane;
    // Immutable target identity is published together with the State handle.
    // GUI consumers may read it while status is Running and prove that this
    // exact Store revision already owns the single allowed producer.
    uint64_t volume_id = std::numeric_limits<uint64_t>::max();
    SurfacePaintRevision revision;
    SurfacePaintSparseStructuralIdentity store_identity;
    uint64_t mesh_hash = 0u;
    uint64_t source_annotation_timestamp = 0u;
    // quota_budget is the predicted process-pool claim. budget is the hard
    // one-pass materialization ceiling. retry_ceiling is the largest later
    // promotion admitted by this generation's stable policy/availability
    // snapshot, so an estimation miss below it remains retryable after the
    // exact usage updates the lane's high-water mark.
    SurfacePaintCompatibilityBudget quota_budget;
    SurfacePaintCompatibilityBudget budget;
    SurfacePaintCompatibilityBudget retry_ceiling;
    bool budget_limited_by_availability = false;
    GpuPaintHierarchyCompatibilityReport report;
    uint64_t total_us = 0u;
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate> candidate;

    ~State() {
        if (!preparation_lifetime) return;
        candidate.reset();
        try {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_prepare_memory boundary=materialization_state_retired"
                    << " volume_id=" << volume_id << " commit_revision=" << revision.commit_revision
                    << " cancelled=" << cancelled.load(std::memory_order_relaxed)
                    << " host_ledger_used_bytes=" << surface_paint_host_memory().stats().used_bytes
                    << " slot_retained_until_state_members_retire=1";
            });
        } catch (...) {}
    }
};

GpuPaintHierarchyCompatibilityPrewarmTask::
    ~GpuPaintHierarchyCompatibilityPrewarmTask()
{
    reset();
}

GpuPaintHierarchyCompatibilityPrewarmTask::
    GpuPaintHierarchyCompatibilityPrewarmTask(
        GpuPaintHierarchyCompatibilityPrewarmTask&& other) noexcept
    : m_state(std::move(other.m_state))
    , m_worker_lane(std::move(other.m_worker_lane))
{}

GpuPaintHierarchyCompatibilityPrewarmTask&
GpuPaintHierarchyCompatibilityPrewarmTask::operator=(
    GpuPaintHierarchyCompatibilityPrewarmTask&& other) noexcept
{
    if (this != &other) {
        reset();
        m_state = std::move(other.m_state);
        m_worker_lane = std::move(other.m_worker_lane);
    }
    return *this;
}

void GpuPaintHierarchyCompatibilityPrewarmTask::reset() noexcept
{
    request_cancel();
    m_state.reset();
    m_worker_lane.reset();
}

void GpuPaintHierarchyCompatibilityPrewarmTask::request_cancel() noexcept
{
    if (m_state != nullptr)
        m_state->cancelled.store(true, std::memory_order_release);
}

GpuPaintHierarchyCompatibilityMaterializationTask::
    ~GpuPaintHierarchyCompatibilityMaterializationTask()
{
    reset();
}

GpuPaintHierarchyCompatibilityMaterializationTask::
    GpuPaintHierarchyCompatibilityMaterializationTask(
        GpuPaintHierarchyCompatibilityMaterializationTask&& other) noexcept
    : m_state(std::move(other.m_state))
    , m_worker_lane(std::move(other.m_worker_lane))
{}

GpuPaintHierarchyCompatibilityMaterializationTask&
GpuPaintHierarchyCompatibilityMaterializationTask::operator=(
    GpuPaintHierarchyCompatibilityMaterializationTask&& other) noexcept
{
    if (this != &other) {
        // Never orphan an in-flight generation when a mesh resource is move-
        // assigned during a rebuild. Cancellation is non-blocking; State keeps
        // its immutable inputs and lane alive until the worker observes it.
        reset();
        m_state = std::move(other.m_state);
        m_worker_lane = std::move(other.m_worker_lane);
    }
    return *this;
}

void GpuPaintHierarchyCompatibilityMaterializationTask::reset()
{
    request_cancel();
    m_state.reset();
}

void GpuPaintHierarchyCompatibilityMaterializationTask::request_cancel()
    noexcept
{
    if (m_state != nullptr)
        m_state->cancelled.store(true, std::memory_order_release);
}
void GpuPaintHierarchyCompatibilityPrewarmTask::set_completion_callback(
    std::function<void()> callback) noexcept
{
    const auto state = m_state;
    if (!state) return;
    bool terminal = false;
    try {
        {
            std::lock_guard<std::mutex> lock(state->completion_mutex);
            state->completion_callback = std::move(callback);
            terminal = state->status.load(std::memory_order_acquire) !=
                GpuPaintHierarchyCompatibilityPrewarmStatus::Running;
        }
        if (terminal) state->notify_completion();
    } catch (...) {
        // Status polling remains authoritative if notification is unavailable.
    }
}

void GpuPaintHierarchyCompatibilityMaterializationTask::set_completion_callback(
    std::function<void()> callback) noexcept
{
    const auto state = m_state;
    if (!state) return;
    bool terminal = false;
    try {
        {
            std::lock_guard<std::mutex> lock(state->completion_mutex);
            state->completion_callback = std::move(callback);
            terminal = state->status.load(std::memory_order_acquire) !=
                GpuPaintHierarchyCompatibilityPrewarmStatus::Running;
        }
        if (terminal) state->notify_completion();
    } catch (...) {
        // Status polling remains authoritative if notification is unavailable.
    }
}

struct GpuPaintHierarchyCompatibilityCandidate::Impl
{
    struct PreparedReceipt
    {
        bool valid = false;
        uint32_t bridge_version = 0u;
        SurfacePaintRevision revision;
        SurfacePaintSparseStructuralIdentity store_identity;
        uint64_t mesh_hash = 0u;
        // Exact legacy annotation epoch observed before detached preparation.
        // A non-zero value is rechecked immediately before publication so an
        // Undo/Redo or other Model mutation can never be overwritten by a
        // candidate prepared from the superseded baseline.
        uint64_t source_annotation_timestamp = 0u;
        uint64_t topology_hash = 0u;
        uint64_t plan_hash = 0u;
        uint64_t annotation_token = 0u;
        uint64_t previous_annotation_token = 0u;
        uint64_t previous_annotation_timestamp = 0u;
        uint64_t selector_bit_count = 0u;
        bool annotation_changed = true;
        SurfacePaintCompatibilityBarrierToken barrier_token;
    };

    bool                                         ready     = false;
    uint64_t                                     volume_id = std::numeric_limits<uint64_t>::max();
    SurfacePaintRevision                         revision;
    SurfacePaintSparseStructuralIdentity         store_identity;
    uint64_t                                     mesh_hash = 0u;
    bool                                         composed_projection = false;
    std::optional<GpuPaintCanonicalPageBaseline> page_baseline;
    std::shared_ptr<const SurfacePaintCompatibilityEncodedMemoryLease> encoded_lease;
    std::shared_ptr<SurfacePaintCompatibilityEncodedMemoryLease> annotation_lease;
    std::shared_ptr<const SurfacePaintCompatibilityTopology> topology;
    // Shared canonical topology is paired with topology at preparation. It is
    // retained by compact history receipts, never copied per candidate.
    std::shared_ptr<const SurfacePaintCanonicalCompatibilityTopology>
        canonical_topology;
    // A successful detached build keeps its global quota reservation through
    // the private plan and both packed values. Otherwise Ready candidates can
    // bypass the in-flight quota after their worker lambdas return.
    std::unique_ptr<CompatibilityMemoryLease>    memory_lease;
    SurfacePaintCompatibilityMaterializationPlan plan;
    bool                                        plan_arrays_retired = false;
    TriangleSelector::TriangleSplittingData      selector_data;
    // A second move-ready value is deliberately created during preparation.
    // It trades modest background CPU memory for an allocation-free annotation
    // swap while selector_data moves into the retained publication record.
    TriangleSelector::TriangleSplittingData      annotation_data;
    // Aliasing ownership keeps the exact preceding published annotation alive
    // without copying its potentially multi-million-facet payload. It is used
    // only by the rare publication-baseline repair path: if token/timestamp
    // scalars changed while the detached worker was running, publication may
    // proceed only after exact equality proves that both the replacement owner
    // and the live Model annotation still contain this captured value.
    std::shared_ptr<const TriangleSelector::TriangleSplittingData>
        previous_annotation_data;
    SurfacePaintCompatibilityBarrierToken        barrier_token;
    PreparedReceipt                              receipt;
    std::unique_ptr<TriangleSelector>            selector;
    // True when the commit's derived-view import already synchronized the
    // live selector, so a missing private selector needs no repair at publish.
    bool derived_selector_synced = false;

    void clear() noexcept
    {
        ready                  = false;
        volume_id              = std::numeric_limits<uint64_t>::max();
        revision               = SurfacePaintRevision{};
        store_identity         = SurfacePaintSparseStructuralIdentity{};
        mesh_hash              = 0u;
        composed_projection    = false;
        page_baseline.reset();
        topology.reset();
        canonical_topology.reset();
        plan                   = SurfacePaintCompatibilityMaterializationPlan{};
        plan_arrays_retired    = false;
        selector_data          = TriangleSelector::TriangleSplittingData{};
        annotation_data        = TriangleSelector::TriangleSplittingData{};
        previous_annotation_data.reset();
        barrier_token          = SurfacePaintCompatibilityBarrierToken{};
        receipt                = PreparedReceipt{};
        derived_selector_synced = false;
        selector.reset();
        // Keep the process-wide reservation until every model-sized backing
        // allocation above has actually been released. Otherwise a waiting
        // producer may enter while this candidate still owns its selector
        // payloads and transiently exceed the admitted peak.
        memory_lease.reset();
        encoded_lease.reset();
        annotation_lease.reset();
    }
};

struct GpuPaintHierarchyCompatibilityOwner::PublishedRecord
{
    // Charges outlive both packed values. Annotation replacement precedes old record retirement.
    std::shared_ptr<const SurfacePaintCompatibilityEncodedMemoryLease> encoded_lease;
    std::shared_ptr<SurfacePaintCompatibilityEncodedMemoryLease> annotation_lease;
    uint64_t                                     volume_id = std::numeric_limits<uint64_t>::max();
    SurfacePaintRevision                         revision;
    SurfacePaintSparseStructuralIdentity         store_identity;
    uint64_t                                     mesh_hash = 0u;
    bool                                         composed_projection = false;
    GpuPaintAuthorityCompatibilityProofKind       proof_kind = GpuPaintAuthorityCompatibilityProofKind::FullTopology;
    std::shared_ptr<const SurfacePaintCompatibilityTopology> topology;
    // The exact plan is a private publication input, not durable owner state.
    // Its topology identity and complete logical identity are retained by this
    // scalar plus barrier_token after the immutable selector value is published.
    uint64_t                                     source_topology_hash = 0u;
    TriangleSelector::TriangleSplittingData      selector_data;
    uint64_t                                     annotation_token = 0u;
    uint64_t                                     annotation_timestamp = 0u;
    uint64_t                                     selector_bit_count = 0u;
    SurfacePaintCompatibilityBarrierToken        barrier_token;
};

struct GpuPaintPageCompatibilityAccess
{
    static GpuPaintHierarchyCompatibilityStatus prepare_annotation_record(
        const GpuPaintAuthorityModelVolumeKey&, const GpuPaintAuthorityCompatibilityReceipt&,
        const ModelVolume&, const std::shared_ptr<const TriangleMesh>&, uint64_t, uint64_t,
        const GpuPaintHierarchyCompatibilityOwner&, GpuPaintHierarchyCompatibilityOwner&,
        GpuPaintHierarchyCompatibilityReport&);
    static GpuPaintHierarchyCompatibilityStatus prepare(
        GpuPaintHierarchyCompatibilityOwner&, const GpuPaintCanonicalPageBaseline&,
        const TriangleMesh&, const GpuPaintHierarchyCompatibilityPrepareRequest&,
        GpuPaintHierarchyCompatibilityCandidate&, GpuPaintHierarchyCompatibilityReport&);
    static bool start(GpuPaintHierarchyCompatibilityMaterializationTask&,
        const GpuPaintHierarchyCompatibilityOwner&, const GpuPaintCanonicalPageBaseline&,
        const GpuPaintHierarchyCompatibilityPrepareRequest&);
    static GpuPaintHierarchyCompatibilityStatus publish(
        GpuPaintHierarchyCompatibilityOwner&, GpuPaintHierarchyCompatibilityCandidate&,
        const SurfacePaintSparseStructuralStore*, const GpuPaintCanonicalPageBaseline*,
        const TriangleMesh&, FacetsAnnotation&, TriangleSelector*,
        GpuPaintHierarchyCompatibilityReport&);
};

namespace {
bool exact_page_baseline(const GpuPaintCanonicalPageBaseline& a,
    const GpuPaintCanonicalPageBaseline& b) noexcept
{
    return a.valid() && b.valid() && a.version == b.version &&
        a.revision == b.revision && a.semantic_identity == b.semantic_identity &&
        a.compatibility_identity_available == b.compatibility_identity_available &&
        (!a.compatibility_identity_available || a.compatibility_identity == b.compatibility_identity) &&
        a.receipt == b.receipt && a.archive == b.archive &&
        a.canonical_source == b.canonical_source && a.root_count == b.root_count &&
        a.default_state == b.default_state && a.page_authority == b.page_authority;
}
}

bool gpu_paint_start_hierarchy_compatibility_prewarm(
    GpuPaintHierarchyCompatibilityPrewarmTask& task,
    uint64_t volume_id,
    std::shared_ptr<const SurfacePaintFacetTopology> facet_topology,
    uint32_t facet_count, uint64_t mesh_hash, uint64_t mesh_revision)
{
    if (volume_id == std::numeric_limits<uint64_t>::max() ||
        facet_topology == nullptr || facet_count == 0u || mesh_hash == 0u ||
        facet_topology->facet_count() != facet_count)
        return false;
    task.reset();

    try {
        task.m_worker_lane = compatibility_materialization_lane(
            volume_id, mesh_hash);
        auto state =
            std::make_shared<GpuPaintHierarchyCompatibilityPrewarmTask::State>();
        state->worker_lane = task.m_worker_lane;
        state->volume_id = volume_id;
        state->mesh_hash = mesh_hash;
        state->mesh_revision = mesh_revision;
        state->facet_count = facet_count;
        task.m_state = state;
        // Register the claim before thread launch. A synchronous caller that
        // arrives between construction and worker lock acquisition must still
        // observe Busy and yield instead of becoming a duplicate producer.
        state->worker_lane->producer_claims.fetch_add(
            1u, std::memory_order_acq_rel);
        try {
            std::thread([state, facet_topology = std::move(facet_topology)]() {
                const auto total_start = std::chrono::steady_clock::now();
                const bool worker_lane_locked =
                    try_lock_compatibility_producer_lane(
                        *state->worker_lane, state->cancelled);
                if (worker_lane_locked) {
                    {
                        std::lock_guard<std::mutex> lane_guard(
                            state->worker_lane->execution_mutex,
                            std::adopt_lock);
                        try {
                            if (!state->cancelled.load(
                                    std::memory_order_acquire)) {
                                auto topology = std::make_shared<
                                    SurfacePaintCompatibilityTopology>();
                                const auto topology_start =
                                    std::chrono::steady_clock::now();
                                state->result =
                                    gpu_paint_build_hierarchy_compatibility_topology_from_frozen(
                                        state->facet_count, *facet_topology,
                                        *topology);
                                state->topology_us = static_cast<uint64_t>(
                                    std::chrono::duration_cast<
                                        std::chrono::microseconds>(
                                        std::chrono::steady_clock::now() -
                                        topology_start).count());
                                if (state->result ==
                                        SurfacePaintCompatibilityResult::Success &&
                                    !state->cancelled.load(
                                        std::memory_order_acquire)) {
                                    auto canonical = std::make_shared<
                                        SurfacePaintCanonicalCompatibilityTopology>();
                                    SurfacePaintCompatibilityBuildReport report;
                                    const auto canonical_start =
                                        std::chrono::steady_clock::now();
                                    state->result =
                                        surface_paint_build_canonical_compatibility_topology(
                                            *topology, *canonical, report);
                                    state->canonical_us = static_cast<uint64_t>(
                                        std::chrono::duration_cast<
                                            std::chrono::microseconds>(
                                            std::chrono::steady_clock::now() -
                                            canonical_start).count());
                                    if (state->result ==
                                            SurfacePaintCompatibilityResult::Success &&
                                        !state->cancelled.load(
                                            std::memory_order_acquire)) {
                                        state->topology = std::move(topology);
                                        state->canonical_topology =
                                            std::move(canonical);
                                    }
                                }
                            }
                        } catch (const std::bad_alloc&) {
                            state->result =
                                SurfacePaintCompatibilityResult::BudgetExceeded;
                        } catch (...) {
                            state->result =
                                SurfacePaintCompatibilityResult::InvalidInput;
                        }
                    }
                }
                state->total_us = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - total_start).count());
                const bool ready =
                    !state->cancelled.load(std::memory_order_acquire) &&
                    state->result == SurfacePaintCompatibilityResult::Success &&
                    state->topology != nullptr &&
                    state->canonical_topology != nullptr;
                // Publish the immutable result after the execution mutex is
                // free, then release the producer claim. Keeping the claim
                // through the terminal-status store closes the final scalar
                // window in which a direct owner-thread consumer could observe
                // claims==0 while this task still reported Running and start a
                // duplicate full materialization. A Ready task may be consumed
                // immediately; the worker retains State while dropping its
                // claim, and no model-sized work remains at that point.
                state->status.store(
                    ready ?
                        GpuPaintHierarchyCompatibilityPrewarmStatus::Ready :
                        GpuPaintHierarchyCompatibilityPrewarmStatus::Failed,
                    std::memory_order_release);
                state->notify_completion();
                state->worker_lane->producer_claims.fetch_sub(
                    1u, std::memory_order_acq_rel);
            }).detach();
        } catch (...) {
            state->worker_lane->producer_claims.fetch_sub(
                1u, std::memory_order_acq_rel);
            task.reset();
            return false;
        }
        return true;
    } catch (...) {
        task.reset();
        return false;
    }
}

GpuPaintHierarchyCompatibilityPrewarmStatus
gpu_paint_poll_hierarchy_compatibility_prewarm(
    const GpuPaintHierarchyCompatibilityPrewarmTask& task,
    GpuPaintHierarchyCompatibilityPrewarmSnapshot& out_snapshot)
{
    out_snapshot = {};
    if (task.m_state == nullptr)
        return out_snapshot.status;
    const auto status =
        task.m_state->status.load(std::memory_order_acquire);
    out_snapshot.status = status;
    out_snapshot.volume_id = task.m_state->volume_id;
    out_snapshot.mesh_hash = task.m_state->mesh_hash;
    out_snapshot.mesh_revision = task.m_state->mesh_revision;
    out_snapshot.facet_count = task.m_state->facet_count;
    if (status != GpuPaintHierarchyCompatibilityPrewarmStatus::Ready &&
        status != GpuPaintHierarchyCompatibilityPrewarmStatus::Failed)
        return status;

    out_snapshot.result = task.m_state->result;
    out_snapshot.topology_us = task.m_state->topology_us;
    out_snapshot.canonical_us = task.m_state->canonical_us;
    out_snapshot.total_us = task.m_state->total_us;
    out_snapshot.topology = task.m_state->topology;
    out_snapshot.canonical_topology = task.m_state->canonical_topology;
    return status;
}

bool gpu_paint_start_hierarchy_compatibility_materialization(
    GpuPaintHierarchyCompatibilityMaterializationTask& task,
    const GpuPaintHierarchyCompatibilityOwner& owner,
    const SurfacePaintSparseStructuralStore& published_store,
    std::optional<SurfacePaintHierarchySnapshot> canonical_snapshot,
    const GpuPaintHierarchyCompatibilityPrepareRequest& request)
{
    // Replacing the shared handle is intentionally non-blocking. An obsolete
    // detached worker owns all of its inputs and will self-retire; only the
    // newest task remains reachable by GUI polling. The per-mesh worker lane
    // lives on the task handle rather than the replaceable State, so reset(),
    // history rebases, and lifecycle cancellation cannot let a new generation
    // overlap a still-retiring predecessor. The GUI thread never waits on it.
    if (!owner.on_owner_thread() ||
        request.immutable_worker_inputs ||
        request.require_live_selector_repair ||
        request.source_annotation_timestamp == 0u ||
        !request.structural_store_published || request.has_pending_work ||
        published_store.revision() != request.revision ||
        published_store.identity() != request.store_identity ||
        owner.m_cached_topology == nullptr ||
        owner.m_cached_canonical_topology == nullptr ||
        owner.m_cached_topology_mesh_hash != request.mesh_hash ||
        (canonical_snapshot.has_value() &&
         (canonical_snapshot->nodes.size() !=
              request.store_identity.explicit_node_count ||
          canonical_snapshot->default_state !=
              published_store.hierarchy().default_state())))
        return false;
    task.reset();

    try {
        task.m_worker_lane = compatibility_materialization_lane(
            request.volume_id, request.mesh_hash);
        auto state = std::make_shared<
            GpuPaintHierarchyCompatibilityMaterializationTask::State>();
        state->worker_lane = task.m_worker_lane;
        state->preparation_lifetime = request.preparation_lifetime;
        state->volume_id = request.volume_id;
        state->revision = request.revision;
        state->store_identity = request.store_identity;
        state->mesh_hash = request.mesh_hash;
        state->source_annotation_timestamp =
            request.source_annotation_timestamp;
        const uint32_t compatibility_facet_count =
            owner.m_cached_topology->facet_count;
        CompatibilityBudgetSelection budget_selection =
            select_compatibility_budget(
                request.budget, *task.m_worker_lane,
                compatibility_facet_count,
                request.store_identity.explicit_node_count,
                published_store.hierarchy().default_state());
        if (request.preparation_byte_limit != 0u) {
            const uint64_t cap = std::min(request.preparation_byte_limit,
                budget_selection.single_pass_budget.max_accounted_bytes);
            budget_selection.quota_budget.max_accounted_bytes = cap;
            budget_selection.single_pass_budget.max_accounted_bytes = cap;
            budget_selection.retry_ceiling.max_accounted_bytes = cap;
            budget_selection.promotion_ceiling_bytes = cap;
        }
        state->quota_budget = budget_selection.quota_budget;
        state->budget = budget_selection.single_pass_budget;
        state->retry_ceiling = budget_selection.retry_ceiling;
        state->budget_limited_by_availability =
            budget_selection.budget_limited_by_availability;
        log_compatibility_budget_selection(
            state->volume_id, state->revision, state->mesh_hash,
            compatibility_facet_count,
            request.store_identity.explicit_node_count, budget_selection);
        SurfacePaintSparseStructuralStore store_view =
            published_store.current_value_without_history();
        auto topology = owner.m_cached_topology;
        auto canonical_topology = owner.m_cached_canonical_topology;
        auto previous_published = owner.m_published;
        const uint64_t previous_publication_count = owner.m_publication_count;
        GpuPaintHierarchyCompatibilityPrepareRequest worker_request = request;
        worker_request.immutable_worker_inputs = true;
        worker_request.cancellation_requested = &state->cancelled;
        // The immutable worker receives the bounded one-pass ceiling rather
        // than the caller's 512 MiB estimate. Polling exposes this same hard
        // value, so save/slice cannot mistake an estimation miss for permission
        // to launch a second full materialization.
        worker_request.budget = state->budget;
        task.m_state = state;
        state->worker_lane->producer_claims.fetch_add(
            1u, std::memory_order_acq_rel);
        try {
            std::thread([
                state, store_view = std::move(store_view),
                canonical_snapshot = std::move(canonical_snapshot),
                topology = std::move(topology),
                canonical_topology = std::move(canonical_topology),
                previous_published = std::move(previous_published),
                previous_publication_count,
                worker_request]() mutable {
            if (worker_request.preparation_lifetime)
                gpu_paint_lower_optional_thread_priority();
            if (worker_request.background_work)
                worker_request.background_work->wait(&state->cancelled);
            const auto total_start = std::chrono::steady_clock::now();
            // try_lock plus cancellation polling prevents queued superseded
            // revisions from retaining their large moved snapshots until an
            // older build completes. No GUI thread ever waits on this lane.
            const bool worker_lane_locked =
                try_lock_compatibility_producer_lane(
                    *state->worker_lane, state->cancelled);
            if (worker_lane_locked) {
                std::lock_guard<std::mutex> lane_guard(
                    state->worker_lane->execution_mutex, std::adopt_lock);
                std::unique_ptr<CompatibilityMemoryLease> memory_lease;
                CompatibilityQuotaAcquireSnapshot quota_snapshot;
                CompatibilityQuotaAcquireResult quota_result =
                    CompatibilityQuotaAcquireResult::Rejected;
                try {
                    // Allocate the transferable lease under the detached
                    // entry-point catch. Even this tiny allocation may fail and
                    // must never escape a detached thread and terminate.
                    memory_lease =
                        std::make_unique<CompatibilityMemoryLease>();
                    // Admission happens after the per-mesh lane is owned and
                    // entirely on this detached worker. Different meshes may
                    // wait here, but neither mouse-up nor any later GUI frame
                    // blocks. The lease reserves the dynamically predicted
                    // model-sized working set; the bounded one-pass ceiling
                    // absorbs estimation error without a rebuild. Failures
                    // release here; success transfers the lease with the Ready
                    // candidate until its private plan is published/cancelled.
                    quota_result = compatibility_memory_quota().acquire(
                        state->quota_budget.max_accounted_bytes,
                        &state->cancelled, *memory_lease,
                        quota_snapshot);
                    log_compatibility_quota_acquire(
                        state->volume_id, state->revision, state->mesh_hash,
                        state->quota_budget.max_accounted_bytes, quota_result,
                        quota_snapshot);
                    if (quota_result !=
                            CompatibilityQuotaAcquireResult::Acquired) {
                        state->report.status =
                            quota_result ==
                                    CompatibilityQuotaAcquireResult::Cancelled ?
                                GpuPaintHierarchyCompatibilityStatus::Cancelled :
                                GpuPaintHierarchyCompatibilityStatus::BudgetExceeded;
                    } else {
                        // Save/slice may start a missing consumer-budget
                        // producer with nullopt. Export the already-canonical
                        // shared Store value here, after acquiring both lanes,
                        // so the GUI performs neither a map walk nor a
                        // million-node copy.
                        if (!state->cancelled.load(std::memory_order_acquire) &&
                            !canonical_snapshot.has_value())
                            canonical_snapshot.emplace(
                                store_view.hierarchy()
                                    .snapshot_assuming_canonical());
                        if (state->cancelled.load(std::memory_order_acquire)) {
                            state->report.status =
                                GpuPaintHierarchyCompatibilityStatus::Cancelled;
                        } else if (!canonical_snapshot.has_value() ||
                                   canonical_snapshot->nodes.size() !=
                                       worker_request.store_identity
                                           .explicit_node_count ||
                                   canonical_snapshot->default_state !=
                                       store_view.hierarchy().default_state()) {
                            state->report.status =
                                GpuPaintHierarchyCompatibilityStatus::
                                    StoreIdentityMismatch;
                        } else {
                            // Constructing the owner inside the worker binds
                            // all regular prepare() thread assertions to this
                            // worker. Its caches are immutable shared values;
                            // the empty mesh is never read in worker mode.
                            GpuPaintHierarchyCompatibilityOwner worker_owner;
                            worker_owner.m_cached_topology = std::move(topology);
                            worker_owner.m_cached_canonical_topology =
                                std::move(canonical_topology);
                            worker_owner.m_cached_topology_mesh_hash =
                                worker_request.mesh_hash;
                            worker_owner.m_published =
                                std::move(previous_published);
                            worker_owner.m_has_published =
                                worker_owner.m_published != nullptr;
                            worker_owner.m_publication_count =
                                previous_publication_count;
                            TriangleMesh unused_mesh;
                            auto candidate = std::make_unique<
                                GpuPaintHierarchyCompatibilityCandidate>();
                            state->report.status =
                                gpu_paint_prepare_hierarchy_compatibility_candidate(
                                    worker_owner, store_view, unused_mesh,
                                    worker_request, *candidate, state->report,
                                    &*canonical_snapshot);
                            if (!state->cancelled.load(
                                    std::memory_order_acquire) &&
                                state->report.status ==
                                    GpuPaintHierarchyCompatibilityStatus::Prepared &&
                                candidate->ready()) {
                                // Transfer admission together with the large
                                // private plan. It is released only after
                                // publication/cancellation destroys that plan.
                                candidate->m_impl->memory_lease =
                                    std::move(memory_lease);
                                state->candidate = std::move(candidate);
                            }
                        }
                    }
                } catch (const std::bad_alloc&) {
                    state->report.status =
                        GpuPaintHierarchyCompatibilityStatus::BudgetExceeded;
                } catch (...) {
                    state->report.status =
                        GpuPaintHierarchyCompatibilityStatus::MaterializationRejected;
                }
            } else {
                state->report.status =
                    GpuPaintHierarchyCompatibilityStatus::Cancelled;
            }
            state->total_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - total_start)
                    .count());
            // Teach the next generation from both successful and failed exact
            // accounting. This is scalar-only and runs before terminal
            // publication; a following GUI start observes either the previous
            // high-water mark or a conservative O(1) heuristic, never a partial
            // mutable report.
            record_learned_compatibility_usage(
                *state->worker_lane,
                state->report.materialization_report.required);
            log_compatibility_single_pass_terminal(
                state->volume_id, state->revision, state->mesh_hash,
                state->quota_budget, state->budget, state->report,
                state->candidate != nullptr, state->total_us);
            log_compatibility_budget_exceeded(
                state->volume_id, state->revision, state->mesh_hash,
                state->report, state->budget, state->total_us);
            if (worker_request.preparation_lifetime) {
                // Retire large captured inputs before the speculative slot can
                // be released with the worker/State at terminal publication.
                canonical_snapshot.reset();
                // Move into a local whose destruction releases the capture;
                // constructing an empty Store here could allocate and throw.
                [[maybe_unused]] auto retired_store = std::move(store_view);
                topology.reset(); canonical_topology.reset(); previous_published.reset();
            }
            if (worker_request.preparation_lifetime) {
                const auto memory = state->candidate ? state->candidate->retained_memory() :
                    GpuPaintHierarchyCompatibilityCandidateMemory{};
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_prepare_memory boundary=materialization_terminal"
                        << " volume_id=" << state->volume_id
                        << " commit_revision=" << state->revision.commit_revision
                        << " candidate_ready=" << bool(state->candidate)
                        << " cancelled=" << state->cancelled.load(std::memory_order_relaxed)
                        << " plan_capacity_bytes=" << memory.plan_capacity_bytes
                        << " selector_capacity_bytes=" << memory.selector_capacity_bytes
                        << " annotation_capacity_bytes=" << memory.annotation_capacity_bytes
                        << " shared_previous_annotation_capacity_bytes=" << memory.shared_previous_annotation_capacity_bytes
                        << " host_ledger_used_bytes=" << surface_paint_host_memory().stats().used_bytes
                        << " capacity_not_additive_to_process=1";
                });
            }
            state->status.store(
                state->candidate != nullptr ?
                    GpuPaintHierarchyCompatibilityPrewarmStatus::Ready :
                    GpuPaintHierarchyCompatibilityPrewarmStatus::Failed,
                std::memory_order_release);
            state->notify_completion();
            // Keep the queued/running claim through terminal publication. This
            // mirrors topology prewarm and prevents a synchronous history or
            // restore consumer from slipping into the status-publication gap.
            state->worker_lane->producer_claims.fetch_sub(
                1u, std::memory_order_acq_rel);
            }).detach();
        } catch (...) {
            state->worker_lane->producer_claims.fetch_sub(
                1u, std::memory_order_acq_rel);
            task.reset();
            return false;
        }
        return true;
    } catch (...) {
        task.reset();
        return false;
    }
}

bool GpuPaintPageCompatibilityAccess::start(
    GpuPaintHierarchyCompatibilityMaterializationTask& task,
    const GpuPaintHierarchyCompatibilityOwner& owner,
    const GpuPaintCanonicalPageBaseline& baseline,
    const GpuPaintHierarchyCompatibilityPrepareRequest& request)
{
    if (!owner.on_owner_thread() || request.immutable_worker_inputs ||
        !baseline.valid() || !baseline.receipt || !baseline.page_authority ||
        baseline.default_state == SurfacePaintState::Inherited ||
        baseline.revision != request.revision || request.has_pending_work ||
        request.require_live_selector_repair || !request.source_annotation_timestamp ||
        !owner.m_cached_topology || !owner.m_cached_canonical_topology ||
        owner.m_cached_topology_mesh_hash != request.mesh_hash)
        return false;
    task.reset();
    try {
        task.m_worker_lane = compatibility_materialization_lane(request.volume_id, request.mesh_hash);
        auto state = std::make_shared<GpuPaintHierarchyCompatibilityMaterializationTask::State>();
        state->worker_lane = task.m_worker_lane;
        state->preparation_lifetime = request.preparation_lifetime;
        state->volume_id = request.volume_id;
        state->revision = request.revision;
        state->mesh_hash = request.mesh_hash;
        state->source_annotation_timestamp = request.source_annotation_timestamp;
        state->budget = state->retry_ceiling = state->quota_budget = request.budget;
        auto frozen_owner = owner;
        auto worker_request = request;
        worker_request.immutable_worker_inputs = true;
        worker_request.cancellation_requested = &state->cancelled;
        worker_request.page_worker_lane_owned = true;
        task.m_state = state;
        state->worker_lane->producer_claims.fetch_add(1u, std::memory_order_acq_rel);
        try {
            std::thread([state, baseline, frozen_owner = std::move(frozen_owner), worker_request]() mutable {
                const auto started = PaintProfiling::timestamp_us();
                if (worker_request.preparation_lifetime) gpu_paint_lower_optional_thread_priority();
                const bool acquired = try_lock_compatibility_producer_lane(*state->worker_lane, state->cancelled);
                if (acquired) {
                    std::lock_guard<std::mutex> guard(state->worker_lane->execution_mutex, std::adopt_lock);
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_page_final_materialization result=started"
                            << " volume_id=" << state->volume_id
                            << " commit_revision=" << state->revision.commit_revision
                            << " lane_wait_us=" << (PaintProfiling::timestamp_us() - started);
                    });
                    try {
                        TriangleMesh unused_mesh;
                        auto candidate = std::make_unique<GpuPaintHierarchyCompatibilityCandidate>();
                        const auto result = prepare(frozen_owner, baseline, unused_mesh, worker_request,
                            *candidate, state->report);
                        if (result == GpuPaintHierarchyCompatibilityStatus::Prepared &&
                            !state->cancelled.load(std::memory_order_acquire))
                            state->candidate = std::move(candidate);
                    } catch (const std::bad_alloc&) {
                        state->report.status = GpuPaintHierarchyCompatibilityStatus::BudgetExceeded;
                    } catch (...) {
                        state->report.status = GpuPaintHierarchyCompatibilityStatus::MaterializationRejected;
                    }
                } else state->report.status = GpuPaintHierarchyCompatibilityStatus::Cancelled;
                state->total_us = PaintProfiling::timestamp_us() - started;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_final_materialization result="
                        << (state->candidate ? "ready" : "failed")
                        << " volume_id=" << state->volume_id
                        << " commit_revision=" << state->revision.commit_revision
                        << " elapsed_us=" << state->total_us
                        << " full_store_materialized_nodes=0 legacy_plan_materialized_nodes=0";
                });
                state->status.store(state->candidate ? GpuPaintHierarchyCompatibilityPrewarmStatus::Ready :
                    GpuPaintHierarchyCompatibilityPrewarmStatus::Failed, std::memory_order_release);
                state->notify_completion();
                state->worker_lane->producer_claims.fetch_sub(1u, std::memory_order_acq_rel);
            }).detach();
        } catch (...) {
            state->worker_lane->producer_claims.fetch_sub(1u, std::memory_order_acq_rel);
            task.reset();
            return false;
        }
        return true;
    } catch (...) { task.reset(); return false; }
}

bool gpu_paint_start_page_final_compatibility_materialization(
    GpuPaintHierarchyCompatibilityMaterializationTask& task,
    const GpuPaintHierarchyCompatibilityOwner& owner,
    const GpuPaintCanonicalPageBaseline& baseline,
    const GpuPaintHierarchyCompatibilityPrepareRequest& request)
{
    return GpuPaintPageCompatibilityAccess::start(task, owner, baseline, request);
}

GpuPaintHierarchyCompatibilityPrewarmStatus
gpu_paint_poll_hierarchy_compatibility_materialization(
    const GpuPaintHierarchyCompatibilityMaterializationTask& task,
    GpuPaintHierarchyCompatibilityMaterializationSnapshot& out_snapshot)
{
    out_snapshot = {};
    if (task.m_state == nullptr)
        return out_snapshot.status;

    const GpuPaintHierarchyCompatibilityPrewarmStatus status =
        task.m_state->status.load(std::memory_order_acquire);
    out_snapshot.status = status;
    out_snapshot.volume_id = task.m_state->volume_id;
    out_snapshot.revision = task.m_state->revision;
    out_snapshot.store_identity = task.m_state->store_identity;
    out_snapshot.mesh_hash = task.m_state->mesh_hash;
    out_snapshot.source_annotation_timestamp =
        task.m_state->source_annotation_timestamp;
    out_snapshot.budget = task.m_state->budget;
    out_snapshot.retry_ceiling = task.m_state->retry_ceiling;
    out_snapshot.budget_limited_by_availability =
        task.m_state->budget_limited_by_availability;
    return status;
}

GpuPaintHierarchyCompatibilityPrewarmStatus
gpu_paint_take_hierarchy_compatibility_materialization(
    GpuPaintHierarchyCompatibilityMaterializationTask& task,
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate>& out_candidate,
    GpuPaintHierarchyCompatibilityReport& out_report,
    uint64_t& out_total_us)
{
    out_candidate.reset();
    out_report = {};
    out_total_us = 0u;
    if (task.m_state == nullptr)
        return GpuPaintHierarchyCompatibilityPrewarmStatus::Idle;
    const GpuPaintHierarchyCompatibilityPrewarmStatus status =
        task.m_state->status.load(std::memory_order_acquire);
    if (status != GpuPaintHierarchyCompatibilityPrewarmStatus::Ready &&
        status != GpuPaintHierarchyCompatibilityPrewarmStatus::Failed)
        return status;

    out_report = task.m_state->report;
    out_total_us = task.m_state->total_us;
    if (status == GpuPaintHierarchyCompatibilityPrewarmStatus::Ready)
        out_candidate = std::move(task.m_state->candidate);
    return status;
}

const char* gpu_paint_hierarchy_compatibility_status_name(GpuPaintHierarchyCompatibilityStatus status)
{
    switch (status) {
    case GpuPaintHierarchyCompatibilityStatus::Prepared: return "prepared";
    case GpuPaintHierarchyCompatibilityStatus::Published: return "published";
    case GpuPaintHierarchyCompatibilityStatus::Cancelled: return "cancelled";
    case GpuPaintHierarchyCompatibilityStatus::InvalidInput: return "invalid_input";
    case GpuPaintHierarchyCompatibilityStatus::WrongThread: return "wrong_thread";
    case GpuPaintHierarchyCompatibilityStatus::RolloutStageRejected: return "rollout_stage_rejected";
    case GpuPaintHierarchyCompatibilityStatus::PendingWork: return "pending_work";
    case GpuPaintHierarchyCompatibilityStatus::StoreUnpublished: return "store_unpublished";
    case GpuPaintHierarchyCompatibilityStatus::RevisionMismatch: return "revision_mismatch";
    case GpuPaintHierarchyCompatibilityStatus::StoreIdentityMismatch: return "store_identity_mismatch";
    case GpuPaintHierarchyCompatibilityStatus::MeshInvalid: return "mesh_invalid";
    case GpuPaintHierarchyCompatibilityStatus::MeshMismatch: return "mesh_mismatch";
    case GpuPaintHierarchyCompatibilityStatus::BudgetExceeded: return "budget_exceeded";
    case GpuPaintHierarchyCompatibilityStatus::MaterializationRejected: return "materialization_rejected";
    case GpuPaintHierarchyCompatibilityStatus::SelectorRoundTripMismatch: return "selector_round_trip_mismatch";
    case GpuPaintHierarchyCompatibilityStatus::CandidateNotReady: return "candidate_not_ready";
    case GpuPaintHierarchyCompatibilityStatus::CandidateStale: return "candidate_stale";
    case GpuPaintHierarchyCompatibilityStatus::AnnotationMismatch: return "annotation_mismatch";
    case GpuPaintHierarchyCompatibilityStatus::BarrierUnavailable: return "barrier_unavailable";
    }
    return "unknown";
}

const char* gpu_paint_hierarchy_compatibility_stale_reason_name(
    GpuPaintHierarchyCompatibilityStaleReason reason)
{
    switch (reason) {
    case GpuPaintHierarchyCompatibilityStaleReason::None:
        return "none";
    case GpuPaintHierarchyCompatibilityStaleReason::LiveSelectorShapeMismatch:
        return "live_selector_shape_mismatch";
    case GpuPaintHierarchyCompatibilityStaleReason::TopologyMismatch:
        return "topology_mismatch";
    case GpuPaintHierarchyCompatibilityStaleReason::PreparedReceiptMismatch:
        return "prepared_receipt_mismatch";
    case GpuPaintHierarchyCompatibilityStaleReason::PreviousPublicationMismatch:
        return "previous_publication_mismatch";
    case GpuPaintHierarchyCompatibilityStaleReason::LiveAnnotationMismatch:
        return "live_annotation_mismatch";
    case GpuPaintHierarchyCompatibilityStaleReason::DiagnosticRevalidationMismatch:
        return "diagnostic_revalidation_mismatch";
    case GpuPaintHierarchyCompatibilityStaleReason::UnexpectedException:
        return "unexpected_exception";
    }
    return "unknown";
}

SurfacePaintCompatibilityBudget gpu_paint_hierarchy_compatibility_default_budget()
{
    SurfacePaintCompatibilityBudget budget;
    budget.max_materialized_facets = 2000000u;
    // Count limits are admission guards, not independent memory budgets. The
    // old 1M node/leaf caps rejected a 256MB exact cylinder plan even though
    // the same policy explicitly allowed 512MB. Keep generous, internally
    // consistent count ceilings and let max_accounted_bytes remain the real
    // aggregate memory bound. Legacy index-overflow validation in the pure
    // materializer still runs before any allocation.
    budget.max_nodes               = 8388608u;
    budget.max_leaves              = 8388608u;
    budget.max_leaf_edges          = 25165824u;
    budget.max_stitch_pairs        = 33554432u;
    budget.max_selector_nibbles    = 16777216u;
    budget.max_accounted_bytes     = 512ull * 1024ull * 1024ull;
    return budget;
}

SurfacePaintCompatibilityBudget
gpu_paint_hierarchy_compatibility_consumer_budget()
{
    SurfacePaintCompatibilityBudget budget =
        gpu_paint_hierarchy_compatibility_default_budget();
    // This is the explicit save/slice and synchronous-recovery policy. Detached
    // workers retain these count guards but may receive a larger byte ceiling
    // only through model-sized prediction, physical-headroom admission and the
    // process quota. That promotion never stalls LeftUp; construction and quota
    // waiting remain entirely on the worker. All limits remain below legacy
    // uint32 indexes.
    const uint64_t nodes = gpu_paint_host_resource_budget().hierarchy_nodes;
    // Every materialized facet has at least one logical node, including an
    // implicit non-Unpainted root. Match Store admission instead of rejecting
    // sparse v5 output at an unrelated fixed facet count. Byte/workspace and
    // legacy index checks still apply independently before allocation.
    budget.max_materialized_facets = std::min(nodes, uint64_t(INT_MAX));
    budget.max_nodes               = nodes;
    budget.max_leaves              = nodes;
    budget.max_leaf_edges          = nodes * 3u;
    budget.max_stitch_pairs        = nodes * 4u;
    budget.max_selector_nibbles    = nodes * 2u;
    budget.max_accounted_bytes     = 1024ull * 1024ull * 1024ull;
    return budget;
}

bool gpu_paint_hierarchy_compatibility_mesh_hash(const TriangleMesh& mesh, uint64_t& out_hash)
{
    if (mesh.its.indices.empty() ||
        mesh.its.indices.size() > static_cast<size_t>(INT_MAX) ||
        mesh.its.vertices.size() > static_cast<size_t>(INT_MAX))
        return false;

    uint64_t hash = kFnvOffset;
    append_integer(hash, kGpuPaintHierarchyCompatibilityMeshHashVersion);
    append_integer(hash,
        static_cast<uint32_t>(mesh.its.vertices.size()));
    append_integer(hash,
        static_cast<uint32_t>(mesh.its.indices.size()));
    for (const Vec3f& vertex : mesh.its.vertices) {
        for (int axis = 0; axis < 3; ++axis) {
            if (!std::isfinite(vertex[axis]))
                return false;
            const float value = vertex[axis];
            uint32_t bits = 0u;
            static_assert(sizeof(bits) == sizeof(value),
                          "Mesh hash requires IEEE-754 float width");
            std::memcpy(&bits, &value, sizeof(bits));
            append_integer(hash, bits);
        }
    }
    for (const Vec3i32& triangle : mesh.its.indices) {
        for (int corner = 0; corner < 3; ++corner) {
            if (triangle[corner] < 0 ||
                static_cast<size_t>(triangle[corner]) >=
                    mesh.its.vertices.size())
                return false;
            append_integer(
                hash, static_cast<uint32_t>(triangle[corner]));
        }
    }
    out_hash = hash;
    return true;
}

GpuPaintHierarchyCompatibilityCandidate::GpuPaintHierarchyCompatibilityCandidate() : m_impl(std::make_unique<Impl>()) {}

GpuPaintHierarchyCompatibilityCandidate::~GpuPaintHierarchyCompatibilityCandidate()
{
    if (m_impl && m_impl->ready) {
        try {
            const auto memory = retained_memory();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_compatibility_candidate_memory result=candidate_retiring"
                    << " volume_id=" << m_impl->volume_id
                    << " commit_revision=" << m_impl->revision.commit_revision
                    << " plan_capacity_bytes=" << memory.plan_capacity_bytes
                    << " selector_capacity_bytes=" << memory.selector_capacity_bytes
                    << " annotation_capacity_bytes=" << memory.annotation_capacity_bytes
                    << " shared_previous_annotation_capacity_bytes=" << memory.shared_previous_annotation_capacity_bytes
                    << " release_before_quota=1 capacity_not_additive_to_process=1";
            });
        } catch (...) {}
    }
    m_impl.reset();
}

GpuPaintHierarchyCompatibilityCandidate::GpuPaintHierarchyCompatibilityCandidate(GpuPaintHierarchyCompatibilityCandidate&&) noexcept =
    default;

GpuPaintHierarchyCompatibilityCandidate& GpuPaintHierarchyCompatibilityCandidate::operator=(
    GpuPaintHierarchyCompatibilityCandidate&&) noexcept = default;

bool GpuPaintHierarchyCompatibilityCandidate::ready() const { return m_impl != nullptr && m_impl->ready; }

bool GpuPaintHierarchyCompatibilityCandidate::requires_full_plan_rebuild() const
{
    return ready() && !page_native() && m_impl->plan_arrays_retired &&
        full_compatibility_verify_enabled();
}

bool GpuPaintHierarchyCompatibilityCandidate::page_native() const noexcept
{
    return m_impl != nullptr && m_impl->page_baseline.has_value();
}

bool GpuPaintHierarchyCompatibilityCandidate::page_baseline_matches(
    const GpuPaintCanonicalPageBaseline& baseline) const noexcept
{
    return ready() && page_native() && exact_page_baseline(*m_impl->page_baseline, baseline);
}

uint64_t GpuPaintHierarchyCompatibilityCandidate::volume_id() const
{
    return m_impl == nullptr ? std::numeric_limits<uint64_t>::max() : m_impl->volume_id;
}

const SurfacePaintRevision& GpuPaintHierarchyCompatibilityCandidate::revision() const
{
    static const SurfacePaintRevision empty;
    return m_impl == nullptr ? empty : m_impl->revision;
}

const SurfacePaintSparseStructuralIdentity& GpuPaintHierarchyCompatibilityCandidate::store_identity() const
{
    static const SurfacePaintSparseStructuralIdentity empty;
    return m_impl == nullptr ? empty : m_impl->store_identity;
}

uint64_t GpuPaintHierarchyCompatibilityCandidate::mesh_hash() const { return m_impl == nullptr ? 0u : m_impl->mesh_hash; }

uint64_t GpuPaintHierarchyCompatibilityCandidate::
source_annotation_timestamp() const
{
    return m_impl == nullptr || !m_impl->receipt.valid ?
        0u : m_impl->receipt.source_annotation_timestamp;
}

uint64_t GpuPaintHierarchyCompatibilityCandidate::topology_hash() const
{
    return m_impl == nullptr ? 0u : m_impl->plan.source_topology_hash;
}

uint64_t GpuPaintHierarchyCompatibilityCandidate::plan_hash() const { return m_impl == nullptr ? 0u : m_impl->plan.plan_hash; }

uint64_t GpuPaintHierarchyCompatibilityCandidate::annotation_token() const
{
    return m_impl == nullptr || !m_impl->receipt.valid ?
        0u : m_impl->receipt.annotation_token;
}

const SurfacePaintCompatibilityTopology& GpuPaintHierarchyCompatibilityCandidate::topology() const
{
    static const SurfacePaintCompatibilityTopology empty;
    return m_impl == nullptr || m_impl->topology == nullptr ?
        empty : *m_impl->topology;
}

const SurfacePaintCompatibilityMaterializationPlan& GpuPaintHierarchyCompatibilityCandidate::plan() const
{
    static const SurfacePaintCompatibilityMaterializationPlan empty;
    return m_impl == nullptr ? empty : m_impl->plan;
}

const TriangleSelector::TriangleSplittingData& GpuPaintHierarchyCompatibilityCandidate::selector_data() const
{
    static const TriangleSelector::TriangleSplittingData empty;
    return m_impl == nullptr ? empty : m_impl->selector_data;
}

const SurfacePaintCompatibilityBarrierToken& GpuPaintHierarchyCompatibilityCandidate::barrier_token() const
{
    static const SurfacePaintCompatibilityBarrierToken empty;
    return m_impl == nullptr ? empty : m_impl->barrier_token;
}

GpuPaintHierarchyCompatibilityCandidateMemory
GpuPaintHierarchyCompatibilityCandidate::retained_memory() const noexcept
{
    GpuPaintHierarchyCompatibilityCandidateMemory memory;
    if (!m_impl) return memory;
    memory.plan_capacity_bytes = compatibility_plan_capacity_bytes(m_impl->plan);
    memory.selector_capacity_bytes = compatibility_selector_capacity_bytes(m_impl->selector_data);
    memory.annotation_capacity_bytes = compatibility_selector_capacity_bytes(m_impl->annotation_data);
    if (m_impl->previous_annotation_data)
        memory.shared_previous_annotation_capacity_bytes =
            compatibility_selector_capacity_bytes(*m_impl->previous_annotation_data);
    return memory;
}

void GpuPaintHierarchyCompatibilityCandidate::set_derived_selector_synced(bool synced)
{
    if (m_impl != nullptr)
        m_impl->derived_selector_synced = synced;
}

bool gpu_paint_streamed_compatibility_enabled() noexcept
{
    static const bool enabled = [] {
        const char* flag = std::getenv("CREALITY_GPU_PAINT_STREAMED_COMPATIBILITY");
        return !flag || std::strcmp(flag, "0") != 0;
    }();
    return enabled;
}

GpuPaintHierarchyCompatibilityOwner::GpuPaintHierarchyCompatibilityOwner() : m_owner_thread(std::this_thread::get_id()) {}

bool gpu_paint_hierarchy_compatibility_has_prewarmed_topology(
    const GpuPaintHierarchyCompatibilityOwner& owner, uint64_t mesh_hash)
{
    return mesh_hash != 0u && owner.m_cached_topology != nullptr &&
        owner.m_cached_canonical_topology != nullptr &&
        owner.m_cached_topology_mesh_hash == mesh_hash;
}

GpuPaintHierarchyCompatibilityStatus
gpu_paint_install_hierarchy_compatibility_prewarm(
    GpuPaintHierarchyCompatibilityOwner& owner,
    const GpuPaintHierarchyCompatibilityPrewarmSnapshot& snapshot)
{
    if (!owner.on_owner_thread())
        return GpuPaintHierarchyCompatibilityStatus::WrongThread;
    if (snapshot.status !=
            GpuPaintHierarchyCompatibilityPrewarmStatus::Ready ||
        snapshot.result != SurfacePaintCompatibilityResult::Success ||
        snapshot.mesh_hash == 0u || snapshot.facet_count == 0u ||
        snapshot.topology == nullptr || snapshot.canonical_topology == nullptr ||
        snapshot.topology->facet_count != snapshot.facet_count ||
        snapshot.canonical_topology->facet_count != snapshot.facet_count)
        return GpuPaintHierarchyCompatibilityStatus::InvalidInput;

    owner.m_cached_topology = snapshot.topology;
    owner.m_cached_canonical_topology = snapshot.canonical_topology;
    owner.m_cached_topology_mesh_hash = snapshot.mesh_hash;
    return GpuPaintHierarchyCompatibilityStatus::Prepared;
}
bool GpuPaintHierarchyCompatibilityOwner::on_owner_thread() const { return m_owner_thread == std::this_thread::get_id(); }

bool GpuPaintHierarchyCompatibilityOwner::has_published_compatibility() const { return m_has_published && m_published != nullptr; }

bool GpuPaintHierarchyCompatibilityOwner::requires_compatibility_publication() const { return m_publication_required; }

uint64_t GpuPaintHierarchyCompatibilityOwner::publication_count() const { return m_publication_count; }

const SurfacePaintCompatibilityBarrierToken* GpuPaintHierarchyCompatibilityOwner::published_barrier_token() const
{
    return has_published_compatibility() ? &m_published->barrier_token : nullptr;
}

uint64_t GpuPaintHierarchyCompatibilityOwner::published_annotation_token() const
{
    return has_published_compatibility() ? m_published->annotation_token : 0u;
}

uint64_t GpuPaintHierarchyCompatibilityOwner::published_annotation_timestamp() const noexcept
{
    return m_published ? m_published->annotation_timestamp : 0u;
}

bool GpuPaintHierarchyCompatibilityOwner::published_annotation_matches(const FacetsAnnotation& annotation) const
{
    return has_published_compatibility() && annotation.get_data() == m_published->selector_data;
}

bool GpuPaintHierarchyCompatibilityOwner::published_value_matches(
    uint64_t volume_id, const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& store_identity,
    uint64_t mesh_hash, const FacetsAnnotation& annotation) const noexcept
{
    return has_published_compatibility() &&
        m_published->volume_id == volume_id &&
        m_published->revision == revision &&
        m_published->store_identity == store_identity &&
        m_published->mesh_hash == mesh_hash &&
        m_published->annotation_token != 0u &&
        m_published->annotation_timestamp != 0u &&
        annotation.timestamp() == m_published->annotation_timestamp;
}

GpuPaintHierarchyCompatibilityStatus gpu_paint_require_hierarchy_compatibility_publication(GpuPaintHierarchyCompatibilityOwner& owner,
                                                                                           GpuPaintHierarchyRolloutStage rollout_stage)
{
    if (!owner.on_owner_thread())
        return GpuPaintHierarchyCompatibilityStatus::WrongThread;
    if (!is_authority_stage(rollout_stage))
        return GpuPaintHierarchyCompatibilityStatus::RolloutStageRejected;
    owner.m_publication_required = true;
    return GpuPaintHierarchyCompatibilityStatus::StoreUnpublished;
}

GpuPaintHierarchyCompatibilityStatus gpu_paint_prepare_hierarchy_compatibility_candidate(
    GpuPaintHierarchyCompatibilityOwner&                owner,
    const SurfacePaintSparseStructuralStore&            published_store,
    const TriangleMesh&                                 mesh,
    const GpuPaintHierarchyCompatibilityPrepareRequest& request,
    GpuPaintHierarchyCompatibilityCandidate&            out_candidate,
    GpuPaintHierarchyCompatibilityReport&               out_report,
    const SurfacePaintHierarchySnapshot* trusted_canonical_snapshot)
{
    GpuPaintHierarchyCompatibilityReport report;
    report.expected_mesh_hash = request.mesh_hash;
    const auto cancelled = [&request]() {
        return request.cancellation_requested != nullptr &&
            request.cancellation_requested->load(std::memory_order_acquire);
    };
    if (!owner.on_owner_thread()) {
        report.status = GpuPaintHierarchyCompatibilityStatus::WrongThread;
        out_report    = report;
        return report.status;
    }
    if (cancelled()) {
        report.status = GpuPaintHierarchyCompatibilityStatus::Cancelled;
        out_report = report;
        return report.status;
    }
    if (request.bridge_version != kGpuPaintHierarchyCompatibilityBridgeVersion ||
        request.volume_id == std::numeric_limits<uint64_t>::max()) {
        out_report = report;
        return report.status;
    }
    if (request.immutable_worker_inputs &&
        (request.cancellation_requested == nullptr ||
         request.require_live_selector_repair ||
         owner.m_cached_topology == nullptr ||
         owner.m_cached_canonical_topology == nullptr ||
         owner.m_cached_topology_mesh_hash != request.mesh_hash)) {
        // A worker intentionally supplies no TriangleMesh. Fail closed if the
        // frozen cache contract is incomplete instead of ever touching the
        // placeholder mesh used by the detached adapter.
        out_report = report;
        return report.status;
    }
    if (!is_authority_stage(request.rollout_stage)) {
        report.status = GpuPaintHierarchyCompatibilityStatus::RolloutStageRejected;
        out_report    = report;
        return report.status;
    }
    if (request.has_pending_work) {
        report.status = GpuPaintHierarchyCompatibilityStatus::PendingWork;
        out_report    = report;
        return report.status;
    }
    if (!request.structural_store_published) {
        report.status = GpuPaintHierarchyCompatibilityStatus::StoreUnpublished;
        out_report    = report;
        return report.status;
    }
    // From this point the caller has declared a canonical Authority Store.
    // Keep that obligation even if a later budget, mesh, or round-trip check
    // fails: save/slice must then fail closed instead of accepting stale legacy
    // annotation as though this volume never entered Authority.
    owner.m_publication_required = true;
    if (published_store.revision() != request.revision) {
        report.status = GpuPaintHierarchyCompatibilityStatus::RevisionMismatch;
        out_report    = report;
        return report.status;
    }
    if (published_store.identity() != request.store_identity) {
        report.status = GpuPaintHierarchyCompatibilityStatus::StoreIdentityMismatch;
        out_report    = report;
        return report.status;
    }

    // Every synchronous caller shares the same process-level lane as detached
    // materialization for this volume/mesh. Never wait on the GUI/owner thread:
    // a busy lane means the exact large producer is already running, so the
    // caller must defer and retry after that producer reaches a terminal state.
    std::shared_ptr<GpuPaintHierarchyCompatibilityProducerLane>
        synchronous_lane;
    std::unique_lock<std::mutex> synchronous_lane_guard;
    if (!request.immutable_worker_inputs) {
        try {
            synchronous_lane = compatibility_materialization_lane(
                request.volume_id, request.mesh_hash);
            if (synchronous_lane->producer_claims.load(
                    std::memory_order_acquire) != 0u) {
                report.status =
                    GpuPaintHierarchyCompatibilityStatus::PendingWork;
                out_report = report;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                        << " result=deferred"
                        << " reason=producer_claim_busy"
                        << " volume_id=" << request.volume_id
                        << " commit_revision="
                        << request.revision.commit_revision
                        << " gui_materialization=0 single_producer=1";
                });
                return report.status;
            }
            synchronous_lane_guard = std::unique_lock<std::mutex>(
                synchronous_lane->execution_mutex, std::try_to_lock);
        } catch (const std::bad_alloc&) {
            report.status = GpuPaintHierarchyCompatibilityStatus::BudgetExceeded;
            out_report = report;
            return report.status;
        } catch (...) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::MaterializationRejected;
            out_report = report;
            return report.status;
        }
        if (!synchronous_lane_guard.owns_lock() ||
            synchronous_lane->producer_claims.load(
                std::memory_order_acquire) != 0u) {
            report.status = GpuPaintHierarchyCompatibilityStatus::PendingWork;
            out_report = report;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                    << " result=deferred"
                    << " reason=materialization_lane_busy"
                    << " volume_id=" << request.volume_id
                    << " commit_revision="
                    << request.revision.commit_revision
                    << " gui_materialization=0 single_producer=1";
            });
            return report.status;
        }

    }

    const auto mesh_hash_start = std::chrono::steady_clock::now();
    uint64_t mesh_hash = 0u;
    if (owner.m_cached_topology &&
        owner.m_cached_topology_mesh_hash == request.mesh_hash) {
        mesh_hash = request.mesh_hash;
    } else {
        if (!gpu_paint_hierarchy_compatibility_mesh_hash(mesh, mesh_hash)) {
            report.status = GpuPaintHierarchyCompatibilityStatus::MeshInvalid;
            out_report    = report;
            return report.status;
        }
    }
    report.actual_mesh_hash = mesh_hash;
    log_elapsed_us("gpu_paint_commit_stage_compatibility_mesh_hash",
                   mesh_hash_start);
    if (mesh_hash != request.mesh_hash) {
        report.status = GpuPaintHierarchyCompatibilityStatus::MeshMismatch;
        out_report    = report;
        return report.status;
    }

    try {
        GpuPaintHierarchyCompatibilityCandidate prepared;
        // Detached materialization has no borrowed TriangleMesh by design.
        // Production verification is completely snapshot/topology based; the
        // optional mesh-backed diagnostic round trip remains synchronous.
        const bool full_compat_verify =
            !request.immutable_worker_inputs &&
            full_compatibility_verify_enabled();
        prepared.m_impl->volume_id      = request.volume_id;
        prepared.m_impl->revision       = request.revision;
        prepared.m_impl->store_identity = request.store_identity;
        prepared.m_impl->mesh_hash      = mesh_hash;
        const auto topology_start = std::chrono::steady_clock::now();
        const bool topology_cache_hit = owner.m_cached_topology != nullptr &&
            owner.m_cached_topology_mesh_hash == mesh_hash;
        if (topology_cache_hit) {
            // The topology is immutable for this mesh revision. Share it with
            // the private candidate instead of copying three adjacency records
            // per facet on every stroke.
            prepared.m_impl->topology = owner.m_cached_topology;
            report.materialization_result =
                SurfacePaintCompatibilityResult::Success;
        } else {
            auto topology =
                std::make_shared<SurfacePaintCompatibilityTopology>();
            report.materialization_result =
                build_frozen_compatibility_topology(mesh, *topology);
            if (report.materialization_result ==
                SurfacePaintCompatibilityResult::Success) {
                prepared.m_impl->topology = std::move(topology);
            }
        }
        log_elapsed_us("gpu_paint_commit_stage_compatibility_topology",
                       topology_start);
        if (cancelled()) {
            report.status = GpuPaintHierarchyCompatibilityStatus::Cancelled;
            out_report = report;
            return report.status;
        }
        if (report.materialization_result != SurfacePaintCompatibilityResult::Success) {
            report.status = map_materialization_failure(report.materialization_result);
            out_report    = report;
            return report.status;
        }

        const auto canonical_start = std::chrono::steady_clock::now();
        std::shared_ptr<const SurfacePaintCanonicalCompatibilityTopology>
            canonical_topology;
        const bool canonical_cache_hit = topology_cache_hit &&
            owner.m_cached_canonical_topology != nullptr;
        if (canonical_cache_hit) {
            canonical_topology = owner.m_cached_canonical_topology;
            report.materialization_result = SurfacePaintCompatibilityResult::Success;
        } else {
            auto canonical =
                std::make_shared<SurfacePaintCanonicalCompatibilityTopology>();
            report.materialization_result =
                surface_paint_build_canonical_compatibility_topology(
                    *prepared.m_impl->topology, *canonical,
                    report.materialization_report);
            if (report.materialization_result ==
                SurfacePaintCompatibilityResult::Success) {
                canonical_topology = std::move(canonical);
            }
        }
        log_elapsed_us("gpu_paint_commit_stage_compatibility_canonical",
                       canonical_start);
        if (cancelled()) {
            report.status = GpuPaintHierarchyCompatibilityStatus::Cancelled;
            out_report = report;
            return report.status;
        }
        if (report.materialization_result != SurfacePaintCompatibilityResult::Success) {
            report.status = map_materialization_failure(report.materialization_result);
            out_report    = report;
            return report.status;
        }
        // A mesh-keyed raw/canonical cache is one logical value. Build both
        // representations privately, then install them behind an invalid key
        // so a future refactor cannot observe a new raw topology paired with
        // the previous mesh's canonical topology.
        if (!topology_cache_hit) {
            owner.m_cached_topology_mesh_hash = 0u;
            owner.m_cached_topology = prepared.m_impl->topology;
            owner.m_cached_canonical_topology = canonical_topology;
            owner.m_cached_topology_mesh_hash = mesh_hash;
        } else if (!canonical_cache_hit) {
            owner.m_cached_canonical_topology = canonical_topology;
        }
        report.actual_topology_hash = canonical_topology->hash;
        prepared.m_impl->canonical_topology = canonical_topology;
        const auto snapshot_start = std::chrono::steady_clock::now();
        SurfacePaintHierarchySnapshot owned_store_snapshot;
        bool trusted_snapshot_reused = false;
        bool snapshot_storage_proof_reused = false;
        if (trusted_canonical_snapshot != nullptr) {
            // The Store revision/identity were checked above. Its canonical
            // blocks are immutable and already validated; exact metadata and
            // block-range sharing proves this worker snapshot is that value.
            // Equal hashes, endpoints or node counts alone are insufficient.
            snapshot_storage_proof_reused = published_store.hierarchy().shares_canonical_snapshot(
                *trusted_canonical_snapshot);
            SurfacePaintSparseStructuralIdentity trusted_identity;
            trusted_snapshot_reused = snapshot_storage_proof_reused ||
                (surface_paint_sparse_structural_identity(
                    *trusted_canonical_snapshot, trusted_identity) &&
                 trusted_identity == request.store_identity &&
                 trusted_canonical_snapshot->default_state ==
                    published_store.hierarchy().default_state());
            if (!trusted_snapshot_reused) {
                report.status = GpuPaintHierarchyCompatibilityStatus::
                    StoreIdentityMismatch;
                out_report = report;
                return report.status;
            }
        }
        const SurfacePaintHierarchySnapshot* store_snapshot =
            trusted_snapshot_reused ? trusted_canonical_snapshot : nullptr;
        if (store_snapshot == nullptr) {
            owned_store_snapshot = published_store.hierarchy().snapshot();
            store_snapshot = &owned_store_snapshot;
        }
        SurfacePaintHierarchySnapshot composed_store_snapshot;
        const bool inherited_composition =
            store_snapshot->default_state == SurfacePaintState::Inherited;
        if (inherited_composition) {
            if (request.inherited_legacy_baseline == nullptr) {
                report.materialization_result =
                    SurfacePaintCompatibilityResult::InvalidInput;
                report.status = GpuPaintHierarchyCompatibilityStatus::
                    MaterializationRejected;
                out_report = report;
                return report.status;
            }
            report.materialization_result =
                compose_inherited_legacy_projection(
                    request.volume_id, canonical_topology->facet_count,
                    request.revision, *request.inherited_legacy_baseline,
                    *store_snapshot, request.cancellation_requested,
                    composed_store_snapshot);
            if (report.materialization_result !=
                SurfacePaintCompatibilityResult::Success) {
                report.status = cancelled() ?
                    GpuPaintHierarchyCompatibilityStatus::Cancelled :
                    map_materialization_failure(
                        report.materialization_result);
                out_report = report;
                return report.status;
            }
            store_snapshot = &composed_store_snapshot;
            prepared.m_impl->composed_projection = true;
        }
        log_elapsed_us("gpu_paint_commit_stage_compatibility_snapshot",
                       snapshot_start);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_commit_stage_compatibility_snapshot_source"
                << " trusted_snapshot_reused="
                << PaintProfiling::bool_flag(trusted_snapshot_reused)
                << " snapshot_storage_proof_reused=" << PaintProfiling::bool_flag(snapshot_storage_proof_reused)
                << " inherited_composition="
                << PaintProfiling::bool_flag(inherited_composition);
        });
        const auto materialize_start = std::chrono::steady_clock::now();
        const bool use_streamed = gpu_paint_streamed_compatibility_enabled() && request.prefer_streamed_plan && request.immutable_worker_inputs &&
            store_snapshot->default_state == SurfacePaintState::Unpainted;
        const auto fragment_cache = use_streamed ?
            surface_paint_shared_compatibility_fragment_cache() : nullptr;
        const uint32_t parallel_width = request.preparation_lifetime ? 1u : 4u;
        // Mixed streaming keeps cold reference work in bounded batches even
        // when only a few exact root fragments are resident.
        const bool use_root_fragments = use_streamed;
        if (use_streamed && snapshot_storage_proof_reused && !inherited_composition) {
            // Reuse the exact Store proof, never the overlay receipt for a
            // newly composed inherited value. Compact export shares blocks.
            const auto receipt = published_store.snapshot_receipt();
            report.materialization_result = surface_paint_build_streamed_compatibility_materialization(
                receipt, *canonical_topology, request.budget, prepared.m_impl->plan,
                report.materialization_report, request.cancellation_requested,
                parallel_width, use_root_fragments ? fragment_cache.get() : nullptr,
                request.background_work.get());
        } else if (use_streamed) {
            report.materialization_result = surface_paint_build_streamed_compatibility_materialization(
                *store_snapshot, *canonical_topology, request.budget, prepared.m_impl->plan,
                report.materialization_report, request.cancellation_requested,
                parallel_width, use_root_fragments ? fragment_cache.get() : nullptr,
                request.background_work.get());
        } else {
            report.materialization_result = surface_paint_build_compatibility_materialization(
                *store_snapshot, *canonical_topology, request.budget, prepared.m_impl->plan,
                report.materialization_report);
        }
        log_elapsed_us("gpu_paint_commit_stage_compatibility_build_plan",
                       materialize_start);
        const auto& cache_audit = report.materialization_report.cache_audit;
        if (cache_audit.valid_input || cache_audit.cancelled || cache_audit.examined.roots) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_compatibility_fragment_audit"
                    << " volume_id=" << request.volume_id
                    << " stroke_id=" << request.revision.stroke_id
                    << " commit_revision=" << request.revision.commit_revision
                    << " valid_input=" << cache_audit.valid_input
                    << " completed=" << cache_audit.completed
                    << " cancelled=" << cache_audit.cancelled
                    << " examined_roots=" << cache_audit.examined.roots
                    << " examined_nodes=" << cache_audit.examined.nodes
                    << " examined_bytes=" << cache_audit.examined.bytes
                    << " exact_roots=" << cache_audit.exact_match.roots
                    << " exact_nodes=" << cache_audit.exact_match.nodes
                    << " missing_roots=" << cache_audit.missing_root.roots
                    << " missing_nodes=" << cache_audit.missing_root.nodes
                    << " count_changed_roots=" << cache_audit.node_count_changed.roots
                    << " count_changed_nodes=" << cache_audit.node_count_changed.nodes
                    << " count_changed_current_nodes=" << cache_audit.count_changed_current_nodes
                    << " count_changed_now_uniform_roots=" << cache_audit.count_changed_now_uniform.roots
                    << " count_changed_now_uniform_cached_nodes=" << cache_audit.count_changed_now_uniform.nodes
                    << " count_changed_now_uniform_current_nodes=" << cache_audit.count_changed_uniform_current_nodes
                    << " count_changed_now_mixed_roots=" << cache_audit.count_changed_now_mixed.roots
                    << " count_changed_now_mixed_cached_nodes=" << cache_audit.count_changed_now_mixed.nodes
                    << " count_changed_now_mixed_current_nodes=" << cache_audit.count_changed_mixed_current_nodes
                    << " count_changed_sample_count=" << cache_audit.count_changed_sample_count
                    << " count_changed_kind_unknown_roots=" << cache_audit.count_changed_kind_unknown.roots
                    << " count_changed_kind_unknown_current_nodes=" << cache_audit.count_changed_unknown_current_nodes
                    << " key_changed_roots=" << cache_audit.key_changed.roots
                    << " key_changed_nodes=" << cache_audit.key_changed.nodes
                    << " kind_changed_roots=" << cache_audit.kind_changed.roots
                    << " kind_changed_nodes=" << cache_audit.kind_changed.nodes
                    << " state_changed_roots=" << cache_audit.state_changed.roots
                    << " state_changed_nodes=" << cache_audit.state_changed.nodes
                    << " scope_skipped_roots=" << cache_audit.scope_skipped.roots
                    << " non_root_skipped_roots=" << cache_audit.non_root_skipped.roots
                    << " compared_nodes=" << cache_audit.compared_nodes
                    << " retired_roots=" << cache_audit.retired.roots
                    << " retired_nodes=" << cache_audit.retired.nodes
                    << " retired_bytes=" << cache_audit.retired.bytes
                    << " retired_leased_bytes=" << cache_audit.retired_leased_bytes
                    << " retire_raced_roots=" << cache_audit.retire_raced_roots
                    << " elapsed_us=" << cache_audit.elapsed_us
                    << " cache_sized_observation=1 exact_input_proof_unchanged=1";
                for (uint32_t i = 0u; i < cache_audit.count_changed_sample_count; ++i) {
                    const auto& sample = cache_audit.count_changed_samples[i];
                    log << " sample" << i << "_facet=" << sample.facet
                        << " sample" << i << "_cached_nodes=" << sample.cached_nodes
                        << " sample" << i << "_current_nodes=" << sample.current_nodes
                        << " sample" << i << "_current_kind=" << (!sample.current_kind_known ? "unknown" :
                            sample.current_kind == SurfacePaintHierarchyNodeKind::Uniform ? "uniform" : "mixed")
                        << " sample" << i << "_current_kind_known=" << sample.current_kind_known;
                }
            });
        }
        PaintProfiling::log_info([&](auto& log) {
            const auto& build = report.materialization_report;
            log << "phase=gpu_paint_compatibility_memory_layout"
                << " volume_id=" << request.volume_id
                << " stroke_id=" << request.revision.stroke_id
                << " commit_revision=" << request.revision.commit_revision
                << " source_hierarchy_hash=" << prepared.m_impl->plan.source_hierarchy_hash
                << " result=" << surface_paint_compatibility_result_name(report.materialization_result)
                << " plan_mode=" << (prepared.m_impl->plan.plan_version == kSurfacePaintCompatibilityHybridPlanVersion ?
                    "streamed_mixed_fragments_v7" : prepared.m_impl->plan.plan_version == kSurfacePaintCompatibilityRootFragmentPlanVersion ?
                    "streamed_root_fragments_v6" : prepared.m_impl->plan.plan_version == kSurfacePaintCompatibilityStreamPlanVersion ?
                    "streamed_facets_v5" : "full_v4")
                << " fragment_cache_selected=" << use_root_fragments
                << " fragment_cache_reused_roots=" << build.streamed_cache_reused_batches
                << " fragment_cache_reused_nodes=" << build.streamed_cache_reused_nodes
                << " fragment_cache_retained_bytes=" << build.streamed_cache_retained_bytes
                << " streamed_batches=" << build.streamed_batches
                << " streamed_cold_batches=" << build.streamed_cold_batches
                << " streamed_cold_nodes=" << build.streamed_cold_nodes
                << " streamed_snapshot_receipt_reused=" << PaintProfiling::bool_flag(build.streamed_snapshot_receipt_reused)
                << " streamed_parallel_width=" << build.streamed_parallel_width
                << " streamed_parallel_batches=" << build.streamed_parallel_batches
                << " streamed_serial_retry_batches=" << build.streamed_serial_retry_batches
                << " streamed_snapshot_validation_reused_batches=" << build.streamed_snapshot_validation_reused_batches
                << " streamed_linear_link_batches=" << build.streamed_linear_link_batches
                << " streamed_preflight_us=" << build.streamed_preflight_us
                << " batch_link_resolve_cpu_us=" << build.node_link_resolve_us
                << " peak_concurrent_workspace_budget_bytes=" << build.peak_concurrent_workspace_budget_bytes
                << " retained_output_bytes=" << build.retained_output_bytes
                << " peak_batch_bytes=" << build.peak_batch_bytes
                << " largest_batch_nodes=" << build.largest_batch_nodes
                << " streamed_workspace_exceeded=" << PaintProfiling::bool_flag(build.streamed_workspace_exceeded)
                << " retained_node_records=" << prepared.m_impl->plan.nodes.size()
                << " retained_leaf_edge_records=" << prepared.m_impl->plan.leaf_edges.size()
                << " accounting_version=" << build.required.accounting_version
                << " node_seed_staging_bytes=" << build.node_seed_staging_bytes
                << " leaf_edge_payload_bytes=" << build.leaf_edge_payload_bytes
                << " peak_scratch_bytes=" << build.peak_scratch_bytes
                << " required_accounted_bytes=" << build.required.total_accounted_bytes;
        });
        if (cancelled()) {
            report.status = GpuPaintHierarchyCompatibilityStatus::Cancelled;
            out_report = report;
            return report.status;
        }
        if (report.materialization_result != SurfacePaintCompatibilityResult::Success) {
            report.status = map_materialization_failure(report.materialization_result);
            out_report    = report;
            return report.status;
        }
        const SurfacePaintCompatibilityBuildReport exact_plan_report =
            report.materialization_report;
        report.expected_topology_hash = prepared.m_impl->plan.source_topology_hash;
        report.expected_plan_hash = prepared.m_impl->plan.plan_hash;
        report.actual_plan_hash   = surface_paint_compatibility_plan_hash(prepared.m_impl->plan);
        if (report.actual_topology_hash != report.expected_topology_hash ||
            report.expected_plan_hash == 0u ||
            report.actual_plan_hash != report.expected_plan_hash) {
            report.status = GpuPaintHierarchyCompatibilityStatus::MaterializationRejected;
            out_report    = report;
            return report.status;
        }

        if (full_compat_verify) {
            const auto validate_start = std::chrono::steady_clock::now();
            report.materialization_result = surface_paint_validate_compatibility_materialization(*store_snapshot,
                                                                                                 *canonical_topology,
                                                                                                 prepared.m_impl->plan,
                                                                                                 report.materialization_report);
            log_elapsed_us("gpu_paint_commit_stage_compatibility_validate",
                           validate_start);
            if (report.materialization_result != SurfacePaintCompatibilityResult::Success) {
                report.status = map_materialization_failure(report.materialization_result);
                out_report    = report;
                return report.status;
            }
        }
        if (!full_compat_verify) {
            // Production has completed every snapshot-dependent proof. Drop
            // private snapshot storage before expanding selector data and
            // duplicating the annotation payload, reducing the worker peak
            // without changing the retained candidate or publication receipt.
            SurfacePaintHierarchyNodes().swap(
                owned_store_snapshot.nodes);
            SurfacePaintHierarchyNodes().swap(
                composed_store_snapshot.nodes);
            store_snapshot = nullptr;
        }
        const auto selector_start = std::chrono::steady_clock::now();
        if (full_compat_verify) {
            report.materialization_result = surface_paint_materialize_triangle_splitting_data(
                *store_snapshot, *prepared.m_impl->topology,
                prepared.m_impl->plan, prepared.m_impl->selector_data,
                report.materialization_report);
        } else {
            report.materialization_result =
                surface_paint_materialize_triangle_splitting_data_verified(
                    prepared.m_impl->plan, prepared.m_impl->selector_data,
                    report.materialization_report);
        }
        log_elapsed_us("gpu_paint_commit_stage_compatibility_selector_data",
                       selector_start);
        // Selector conversion has its own compact report and used to erase the
        // successful plan's exact accounting. Restore the completed build
        // report on success; on adapter failure retain its diagnostic while
        // preserving the exact requirement for admission/failure memory.
        if (report.materialization_result ==
            SurfacePaintCompatibilityResult::Success)
            report.materialization_report = exact_plan_report;
        else
            report.materialization_report.required =
                exact_plan_report.required;
        if (cancelled()) {
            report.status = GpuPaintHierarchyCompatibilityStatus::Cancelled;
            out_report = report;
            return report.status;
        }
        if (report.materialization_result != SurfacePaintCompatibilityResult::Success) {
            report.status = map_materialization_failure(report.materialization_result);
            out_report    = report;
            return report.status;
        }

        uint64_t annotation_token = 0u;
        if (!gpu_paint_authority_annotation_token(
                prepared.m_impl->selector_data, annotation_token) ||
            annotation_token == 0u) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::MaterializationRejected;
            out_report = report;
            return report.status;
        }
        // Publication needs the same immutable value in FacetsAnnotation and
        // in the compatibility owner's retained exact record. Build that one
        // duplicate here (normally on the detached worker), never on mouse-up's
        // GUI publication tail.
        if (cancelled()) {
            report.status = GpuPaintHierarchyCompatibilityStatus::Cancelled;
            out_report = report;
            return report.status;
        }
        prepared.m_impl->annotation_data = prepared.m_impl->selector_data;
        if (cancelled()) {
            report.status = GpuPaintHierarchyCompatibilityStatus::Cancelled;
            out_report = report;
            return report.status;
        }
        // Exact equality is intentionally evaluated during preparation. The
        // resulting scalar is sealed against the previous publication token,
        // so GUI publication neither scans old/new payloads nor relies on hash
        // equality to decide whether the Model timestamp must advance.
        const uint64_t previous_annotation_token =
            owner.m_published != nullptr ?
                owner.m_published->annotation_token : 0u;
        const uint64_t previous_annotation_timestamp =
            owner.m_published != nullptr ?
                owner.m_published->annotation_timestamp : 0u;
        if (owner.m_published != nullptr) {
            // Use the PublishedRecord control block to retain an alias of its
            // immutable selector payload. No vector allocation/copy occurs.
            prepared.m_impl->previous_annotation_data =
                std::shared_ptr<const
                    TriangleSelector::TriangleSplittingData>(
                        owner.m_published,
                        &owner.m_published->selector_data);
        }
        const bool annotation_changed = owner.m_published == nullptr ||
            owner.m_published->selector_data !=
                prepared.m_impl->selector_data;
        if (cancelled()) {
            report.status = GpuPaintHierarchyCompatibilityStatus::Cancelled;
            out_report = report;
            return report.status;
        }

        // Rebuilding TriangleSelector is O(facet_count) and is not part of the
        // Authority proof: the versioned materialization above already checked
        // every selector nibble and plan boundary. Keep the expensive grammar
        // roundtrip for explicit full verification only. Production callers
        // synchronize a stale Legacy selector lazily when they actually hand
        // authority back to a Legacy tool.
        const bool selector_roundtrip_required = full_compat_verify;
        const bool private_selector_required =
            selector_roundtrip_required ||
            request.require_live_selector_repair;
        if (private_selector_required) {
            try {
                prepared.m_impl->selector = std::make_unique<TriangleSelector>(mesh);
                prepared.m_impl->selector->deserialize(prepared.m_impl->selector_data, false);
                if (prepared.m_impl->selector->serialize() != prepared.m_impl->selector_data) {
                    report.status = GpuPaintHierarchyCompatibilityStatus::SelectorRoundTripMismatch;
                    out_report    = report;
                    return report.status;
                }
            } catch (const std::bad_alloc&) {
                report.status = GpuPaintHierarchyCompatibilityStatus::BudgetExceeded;
                out_report    = report;
                return report.status;
            }
        }

        report.materialization_result = make_barrier(prepared.m_impl->volume_id, prepared.m_impl->revision, prepared.m_impl->store_identity,
                                                     prepared.m_impl->composed_projection,
                                                     prepared.m_impl->plan, report.actual_plan_hash,
                                                     prepared.m_impl->barrier_token);
        if (report.materialization_result != SurfacePaintCompatibilityResult::Success) {
            report.status = GpuPaintHierarchyCompatibilityStatus::BarrierUnavailable;
            out_report    = report;
            return report.status;
        }

        // The candidate has no mutable public view of plan/selector contents.
        // Seal every scalar needed by publication after all expensive checks
        // and copies have succeeded. publish() can then prove freshness using
        // Store/mesh identities plus this receipt, without rebuilding the plan.
        auto& receipt = prepared.m_impl->receipt;
        receipt.bridge_version = request.bridge_version;
        receipt.revision = prepared.m_impl->revision;
        receipt.store_identity = prepared.m_impl->store_identity;
        receipt.mesh_hash = prepared.m_impl->mesh_hash;
        receipt.source_annotation_timestamp =
            request.source_annotation_timestamp;
        receipt.topology_hash = report.actual_topology_hash;
        receipt.plan_hash = report.actual_plan_hash;
        receipt.annotation_token = annotation_token;
        receipt.previous_annotation_token = previous_annotation_token;
        receipt.previous_annotation_timestamp =
            previous_annotation_timestamp;
        receipt.selector_bit_count =
            prepared.m_impl->selector_data.bitstream.size();
        receipt.annotation_changed = annotation_changed;
        receipt.barrier_token = prepared.m_impl->barrier_token;
        receipt.valid = true;
        if (request.publication_only_candidate &&
            !full_compatibility_verify_enabled()) {
            // Every snapshot/plan proof and both packed selector values are
            // complete. Publication and history capture consume sealed scalars;
            // only explicit diagnostic revalidation still needs these arrays.
            auto& plan = prepared.m_impl->plan;
            const uint64_t plan_bytes_before = compatibility_plan_capacity_bytes(plan);
            const auto retire = [](auto& values) {
                std::decay_t<decltype(values)>().swap(values);
            };
            retire(plan.facets); retire(plan.nodes); retire(plan.leaf_node_indices);
            retire(plan.leaf_edges); retire(plan.internal_stitches);
            retire(plan.facet_seams); retire(plan.selector_nibbles);
            const uint64_t plan_bytes_after = compatibility_plan_capacity_bytes(plan);
            prepared.m_impl->plan_arrays_retired = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_compatibility_candidate_memory"
                    << " result=sealed_plan_arrays_retired"
                    << " volume_id=" << request.volume_id
                    << " commit_revision=" << request.revision.commit_revision
                    << " plan_capacity_before_bytes=" << plan_bytes_before
                    << " plan_capacity_after_bytes=" << plan_bytes_after
                    << " released_capacity_bytes=" << plan_bytes_before - plan_bytes_after
                    << " store_retained=1 packed_selector_copies_retained=2"
                    << " sealed_receipt_retained=1 quota_policy=unchanged";
            });
        }
        prepared.m_impl->ready    = true;
        report.selector_bit_count = prepared.m_impl->selector_data.bitstream.size();
        report.status             = GpuPaintHierarchyCompatibilityStatus::Prepared;
        out_candidate             = std::move(prepared);
        out_report                = report;
        return report.status;
    } catch (const std::bad_alloc&) {
        report.status = GpuPaintHierarchyCompatibilityStatus::BudgetExceeded;
        out_report    = report;
        return report.status;
    } catch (...) {
        // All work in this block is private CPU materialization. Converting an
        // unexpected adapter exception into rejection preserves the live
        // annotation and the caller's previous candidate.
        report.status = GpuPaintHierarchyCompatibilityStatus::MaterializationRejected;
        out_report    = report;
        return report.status;
    }
}

GpuPaintHierarchyCompatibilityStatus GpuPaintPageCompatibilityAccess::prepare(
    GpuPaintHierarchyCompatibilityOwner& owner,
    const GpuPaintCanonicalPageBaseline& baseline, const TriangleMesh& mesh,
    const GpuPaintHierarchyCompatibilityPrepareRequest& request,
    GpuPaintHierarchyCompatibilityCandidate& out_candidate,
    GpuPaintHierarchyCompatibilityReport& out_report)
{
    GpuPaintHierarchyCompatibilityReport report;
    const auto fail = [&](GpuPaintHierarchyCompatibilityStatus status) {
        report.status = status; out_report = report; return status;
    };
    const auto cancelled = [&] { return request.cancellation_requested &&
        request.cancellation_requested->load(std::memory_order_acquire); };
    if (!request.immutable_worker_inputs && !owner.on_owner_thread())
        return fail(GpuPaintHierarchyCompatibilityStatus::WrongThread);
    if (cancelled()) return fail(GpuPaintHierarchyCompatibilityStatus::Cancelled);
    if (request.bridge_version != kGpuPaintHierarchyCompatibilityBridgeVersion ||
        !is_authority_stage(request.rollout_stage) || !request.immutable_worker_inputs ||
        !request.cancellation_requested || request.require_live_selector_repair ||
        request.has_pending_work || !request.source_annotation_timestamp ||
        request.volume_id == std::numeric_limits<uint64_t>::max() || !request.mesh_hash ||
        !baseline.valid() || !baseline.page_authority || !baseline.receipt ||
        baseline.default_state == SurfacePaintState::Inherited ||
        baseline.revision != request.revision ||
        baseline.receipt->root_count() != baseline.root_count ||
        baseline.receipt->default_state() != baseline.default_state ||
        baseline.receipt->page_semantic_identity() != baseline.semantic_identity ||
        !owner.m_cached_topology || !owner.m_cached_canonical_topology ||
        owner.m_cached_topology_mesh_hash != request.mesh_hash ||
        owner.m_cached_topology->facet_count != baseline.root_count ||
        owner.m_cached_canonical_topology->facet_count != baseline.root_count)
        return fail(GpuPaintHierarchyCompatibilityStatus::InvalidInput);
    std::shared_ptr<GpuPaintHierarchyCompatibilityProducerLane> lane;
    struct ReleaseClaim {
        std::shared_ptr<GpuPaintHierarchyCompatibilityProducerLane>& lane;
        ~ReleaseClaim() { if (lane) lane->producer_claims.fetch_sub(1u, std::memory_order_acq_rel); }
    } release_claim{lane};
    std::unique_lock<std::mutex> lane_guard;
    try {
        if (!request.page_worker_lane_owned) {
            lane = compatibility_materialization_lane(request.volume_id, request.mesh_hash);
            lane->producer_claims.fetch_add(1u, std::memory_order_acq_rel);
            if (!try_lock_compatibility_producer_lane(*lane, *request.cancellation_requested))
                return fail(GpuPaintHierarchyCompatibilityStatus::Cancelled);
            lane_guard = std::unique_lock<std::mutex>(lane->execution_mutex, std::adopt_lock);
        }
        GpuPaintHierarchyCompatibilityCandidate prepared;
        auto& value = *prepared.m_impl;
        value.volume_id = request.volume_id; value.revision = baseline.revision;
        value.mesh_hash = request.mesh_hash; value.page_baseline = baseline;
        value.topology = owner.m_cached_topology;
        value.canonical_topology = owner.m_cached_canonical_topology;
        GpuPaintPageCompatibilityArtifactOptions options;
        options.prioritize_unconverted_roots = bool(request.preparation_lifetime);
        options.max_output_capacity_bytes = std::min(request.budget.max_accounted_bytes,
            SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes());
        if (request.preparation_byte_limit)
            options.scratch_limit_bytes = std::min(options.scratch_limit_bytes, request.preparation_byte_limit);
        options.progress = [&](const GpuPaintPageCompatibilityArtifactReport& progress) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_final_provider result=progress"
                    << " volume_id=" << request.volume_id << " commit_revision=" << baseline.revision.commit_revision
                    << " stage=" << progress.stage << " elapsed_us=" << progress.elapsed_us
                    << " visited_facets=" << progress.visited_facets << " total_facets=" << baseline.root_count
                    << " projected_roots=" << progress.projected_roots
                    << " compact_projected_roots=" << progress.compact_projected_roots
                    << " largest_projected_root_nodes=" << progress.largest_projected_root_nodes
                    << " root_scratch_node_limit=" << progress.root_scratch_node_limit
                    << " artifact_reused_roots=" << progress.artifact_reused_roots
                    << " artifact_cache_entry_count=" << progress.artifact_cache_entry_count
                    << " artifact_cache_retained_nodes=" << progress.artifact_cache_retained_nodes
                    << " artifact_cache_retained_bytes=" << progress.artifact_cache_retained_bytes
                    << " artifact_cache_value_rejected_total=" << progress.artifact_cache_value_rejected_total
                    << " artifact_cache_capacity_rejected_total=" << progress.artifact_cache_capacity_rejected_total
                    << " identity_nodes=" << progress.identity_nodes
                    << " identity_prefix_reused_nodes=" << progress.identity_prefix_reused_nodes
                    << " identity_prefix_reused_facets=" << progress.identity_prefix_reused_facets
                    << " identity_checkpoint_nodes=" << progress.identity_checkpoint_nodes
                    << " identity_checkpoint_facets=" << progress.identity_checkpoint_facets
                    << " page_projection_us=" << progress.page_projection_us
                    << " root_encoding_us=" << progress.root_encoding_us
                    << " identity_hash_us=" << progress.identity_hash_us
                    << " artifact_decode_us=" << progress.artifact_decode_us
                    << " artifact_identity_us=" << progress.artifact_identity_us
                    << " artifact_identity_roots=" << progress.artifact_identity_roots
                    << " artifact_identity_nodes=" << progress.artifact_identity_nodes
                    << " artifact_identity_scratch_peak_bytes=" << progress.artifact_identity_scratch_peak_bytes
                    << " priority_scanned_roots=" << progress.priority_scanned_roots
                    << " priority_cache_hits=" << progress.priority_cache_hits
                    << " priority_cache_misses=" << progress.priority_cache_misses
                    << " priority_projected_roots=" << progress.priority_projected_roots
                    << " priority_projected_nodes=" << progress.priority_projected_nodes
                    << " priority_cache_admitted=" << progress.priority_cache_admitted
                    << " priority_cache_rejected=" << progress.priority_cache_rejected
                    << " priority_decode_skipped_nodes=" << progress.priority_decode_skipped_nodes
                    << " priority_elapsed_us=" << progress.priority_elapsed_us
                    << " priority_complete=" << progress.priority_complete
                    << " priority_rejection_yield=" << progress.priority_rejection_yield
                    << " output_append_us=" << progress.output_append_us
                    << " output_finish_us=" << progress.output_finish_us
                    << " cold_read_bytes=" << progress.reader_cold_read_bytes
                    << " cold_unique_blocks=" << progress.reader_cold_unique_blocks
                    << " cold_reload_blocks=" << progress.reader_cold_reload_blocks
                    << " reader_cache_selected_blocks=" << progress.reader_cache_selected_blocks
                    << " reader_cache_allocated_blocks=" << progress.reader_cache_allocated_blocks
                    << " reader_root_reserve_bytes=" << progress.reader_root_reserve_bytes
                    << " scratch_peak_bytes=" << progress.scratch_peak_bytes;
            });
        };
        GpuPaintPageCompatibilityArtifactReport page_report;
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
        uint32_t pressure_retries = 0u;
        uint64_t pressure_released_bytes = 0u;
        // The provider report describes one attempt. Keep outer wall time and
        // every failed attempt visible when optional-cache pressure retries it.
        const auto provider_started = std::chrono::steady_clock::now();
        auto attempt_started = provider_started;
        uint32_t provider_attempt_count = 1u;
        uint64_t provider_attempts_us = 0u;
        const auto record_attempt = [&](bool complete) {
            const auto now = std::chrono::steady_clock::now();
            const auto attempt_us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                now - attempt_started).count());
            provider_attempts_us += attempt_us;
            if (complete) return;
            // This is an after-return sample: the failed assembler is already
            // retired. Its report retains the last charged output capacity;
            // current pool/Host counters are not a failure-instant peak.
            try {
                const auto memory = surface_paint_host_memory().stats();
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_final_provider_attempt result=failed"
                        << " volume_id=" << request.volume_id
                        << " commit_revision=" << baseline.revision.commit_revision
                        << " attempt=" << provider_attempt_count
                        << " stage=" << page_report.stage
                        << " encoding_result=" << surface_paint_compatibility_result_name(page_report.encoding_result)
                        << " page_failure=" << page_report.page_failure
                        << " facet=" << page_report.facet
                        << " elapsed_us=" << attempt_us
                        << " elapsed_total_us=" << uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                            now - provider_started).count())
                        << " provider_report_elapsed_us=" << page_report.elapsed_us
                        << " visited_facets=" << page_report.visited_facets
                        << " projected_roots=" << page_report.projected_roots
                        << " compact_projected_roots=" << page_report.compact_projected_roots
                        << " largest_projected_root_nodes=" << page_report.largest_projected_root_nodes
                        << " root_scratch_node_limit=" << page_report.root_scratch_node_limit
                        << " identity_checkpoint_nodes=" << page_report.identity_checkpoint_nodes
                        << " identity_checkpoint_facets=" << page_report.identity_checkpoint_facets
                        << " budget_accounted_limit_bytes=" << request.budget.max_accounted_bytes
                        << " output_capacity_limit_bytes=" << options.max_output_capacity_bytes
                        << " scratch_limit_bytes=" << options.scratch_limit_bytes
                        << " preparation_byte_limit=" << request.preparation_byte_limit
                        << " retained_output_bytes=" << page_report.encoding.retained_output_bytes
                        << " output_capacity_bytes=" << page_report.output_capacity_bytes
                        << " scratch_peak_bytes=" << page_report.scratch_peak_bytes
                        << " scope_rejected_bytes=" << page_report.scope_rejected_bytes
                        << " host_used_bytes=" << memory.used_bytes
                        << " host_limit_bytes=" << memory.limit_bytes
                        << " host_rejected_bytes=" << memory.rejected_bytes
                        << " encoded_process_charged_bytes=" << SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes()
                        << " encoded_process_limit_bytes=" << SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes()
                        << " artifact_cache_retained_bytes=" << page_report.artifact_cache_retained_bytes
                        << " artifact_process_bytes=" << GpuPaintCanonicalPageReceipt::compatibility_artifact_process_bytes()
                        << " pressure_retries_so_far=" << pressure_retries
                        << " pressure_released_bytes_so_far=" << pressure_released_bytes
                        << " memory_sample_boundary=after_attempt";
                });
            } catch (...) { /* Diagnostics cannot change producer failure/retry policy. */ }
        };
        const auto release_optional_artifacts = [&]() -> uint64_t {
            const auto cache = baseline.canonical_source ?
                baseline.canonical_source->compatibility_artifacts() : nullptr;
            const auto released = cache ? cache->release_for_pressure() : 0u;
            pressure_released_bytes += released;
            return released;
        };
        bool complete = baseline.receipt->materialize_compatibility_data(request.budget,
            encoded, value.store_identity, page_report, request.cancellation_requested,
            request.background_work.get(), options);
        record_attempt(complete);
        if (!complete && page_report.encoding_result == SurfacePaintCompatibilityResult::BudgetExceeded &&
            !cancelled() && release_optional_artifacts() != 0u) {
            // A disposable root cache must not permanently block its final
            // consumer. Retry only once, without repopulating the freed cache.
            ++pressure_retries;
            options.retain_artifacts = false;
            encoded.reset(); value.store_identity = {};
            ++provider_attempt_count;
            attempt_started = std::chrono::steady_clock::now();
            complete = baseline.receipt->materialize_compatibility_data(request.budget,
                encoded, value.store_identity, page_report, request.cancellation_requested,
                request.background_work.get(), options);
            record_attempt(complete);
        }
        report.materialization_report = page_report.encoding;
        report.materialization_result = page_report.encoding_result;
        report.page_final_producer = true;
        report.page_materialization_failure = page_report.page_failure;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_final_provider result=" << (complete ? "ready" : "failed")
                << " volume_id=" << request.volume_id << " commit_revision=" << baseline.revision.commit_revision
                << " stage=" << page_report.stage << " elapsed_us=" << page_report.elapsed_us
                << " elapsed_scope=last_provider_attempt"
                << " attempt_count=" << provider_attempt_count
                << " elapsed_attempts_us=" << provider_attempts_us
                << " elapsed_total_us=" << uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - provider_started).count())
                << " projected_roots=" << page_report.projected_roots
                << " compact_projected_roots=" << page_report.compact_projected_roots
                << " largest_projected_root_nodes=" << page_report.largest_projected_root_nodes
                << " root_scratch_node_limit=" << page_report.root_scratch_node_limit
                << " projected_nodes=" << page_report.projected_nodes
                << " artifact_reused_roots=" << page_report.artifact_reused_roots
                << " artifact_reused_nodes=" << page_report.artifact_reused_nodes
                << " identity_nodes=" << page_report.identity_nodes
                << " identity_reused=" << page_report.identity_reused
                << " identity_prefix_reused_nodes=" << page_report.identity_prefix_reused_nodes
                << " identity_prefix_reused_facets=" << page_report.identity_prefix_reused_facets
                << " identity_checkpoint_nodes=" << page_report.identity_checkpoint_nodes
                << " identity_checkpoint_facets=" << page_report.identity_checkpoint_facets
                << " artifact_stored_roots=" << page_report.artifact_stored_roots
                << " artifact_rejected_roots=" << page_report.artifact_rejected_roots
                << " artifact_process_bytes=" << page_report.artifact_process_bytes
                << " artifact_cache_entry_count=" << page_report.artifact_cache_entry_count
                << " artifact_cache_retained_nodes=" << page_report.artifact_cache_retained_nodes
                << " artifact_cache_retained_bytes=" << page_report.artifact_cache_retained_bytes
                << " artifact_cache_payload_bytes=" << page_report.artifact_cache_payload_bytes
                << " artifact_cache_metadata_bytes=" << page_report.artifact_cache_metadata_bytes
                << " artifact_cache_hits_total=" << page_report.artifact_cache_hits_total
                << " artifact_cache_missing_roots_total=" << page_report.artifact_cache_missing_roots_total
                << " artifact_cache_proof_mismatch_roots_total=" << page_report.artifact_cache_proof_mismatch_roots_total
                << " artifact_cache_capacity_rejected_total=" << page_report.artifact_cache_capacity_rejected_total
                << " artifact_cache_entry_limit_rejected_total=" << page_report.artifact_cache_entry_limit_rejected_total
                << " artifact_cache_oversized_rejected_total=" << page_report.artifact_cache_oversized_rejected_total
                << " artifact_cache_dependency_rejected_total=" << page_report.artifact_cache_dependency_rejected_total
                << " artifact_cache_pool_rejected_total=" << page_report.artifact_cache_pool_rejected_total
                << " artifact_cache_allocation_rejected_total=" << page_report.artifact_cache_allocation_rejected_total
                << " artifact_cache_value_rejected_total=" << page_report.artifact_cache_value_rejected_total
                << " artifact_cache_evicted_roots_total=" << page_report.artifact_cache_evicted_roots_total
                << " artifact_cache_evicted_nodes_total=" << page_report.artifact_cache_evicted_nodes_total
                << " artifact_cache_pruned_roots_total=" << page_report.artifact_cache_pruned_roots_total
                << " artifact_cache_pruned_nodes_total=" << page_report.artifact_cache_pruned_nodes_total
                << " artifact_cache_candidate_examined_total=" << page_report.artifact_cache_candidate_examined_total
                << " artifact_cache_leased_candidate_skipped_total=" << page_report.artifact_cache_leased_candidate_skipped_total
                << " root_count_us=" << page_report.root_count_us
                << " page_projection_us=" << page_report.page_projection_us
                << " root_encoding_us=" << page_report.root_encoding_us
                << " identity_hash_us=" << page_report.identity_hash_us
                << " artifact_decode_us=" << page_report.artifact_decode_us
                << " artifact_identity_us=" << page_report.artifact_identity_us
                << " artifact_identity_roots=" << page_report.artifact_identity_roots
                << " artifact_identity_nodes=" << page_report.artifact_identity_nodes
                << " artifact_identity_scratch_peak_bytes=" << page_report.artifact_identity_scratch_peak_bytes
                << " priority_scanned_roots=" << page_report.priority_scanned_roots
                << " priority_cache_hits=" << page_report.priority_cache_hits
                << " priority_cache_misses=" << page_report.priority_cache_misses
                << " priority_projected_roots=" << page_report.priority_projected_roots
                << " priority_projected_nodes=" << page_report.priority_projected_nodes
                << " priority_cache_admitted=" << page_report.priority_cache_admitted
                << " priority_cache_rejected=" << page_report.priority_cache_rejected
                << " priority_decode_skipped_nodes=" << page_report.priority_decode_skipped_nodes
                << " priority_elapsed_us=" << page_report.priority_elapsed_us
                << " priority_complete=" << page_report.priority_complete
                << " priority_rejection_yield=" << page_report.priority_rejection_yield
                << " artifact_lookup_us=" << page_report.artifact_lookup_us
                << " artifact_admission_us=" << page_report.artifact_admission_us
                << " artifact_prune_us=" << page_report.artifact_prune_us
                << " output_append_us=" << page_report.output_append_us
                << " output_finish_us=" << page_report.output_finish_us
                << " cold_read_bytes=" << page_report.reader_cold_read_bytes
                << " cold_read_us=" << page_report.reader_cold_read_us
                << " cold_unique_blocks=" << page_report.reader_cold_unique_blocks
                << " cold_reload_blocks=" << page_report.reader_cold_reload_blocks
                << " cold_unique_read_bytes=" << page_report.reader_cold_unique_read_bytes
                << " cold_reload_read_bytes=" << page_report.reader_cold_reload_read_bytes
                << " cold_diagnostics_complete=" << page_report.reader_cold_diagnostics_complete
                << " reader_cache_selected_blocks=" << page_report.reader_cache_selected_blocks
                << " reader_cache_allocated_blocks=" << page_report.reader_cache_allocated_blocks
                << " reader_cache_misses=" << page_report.reader_cache_misses
                << " reader_cache_evictions=" << page_report.reader_cache_evictions
                << " reader_cache_peak_bytes=" << page_report.reader_cache_peak_bytes
                << " reader_root_reserve_bytes=" << page_report.reader_root_reserve_bytes
                << " scratch_peak_bytes=" << page_report.scratch_peak_bytes
                << " output_capacity_bytes=" << page_report.output_capacity_bytes
                << " encoded_process_charged_bytes=" << SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes()
                << " pressure_retries=" << pressure_retries
                << " pressure_released_bytes=" << pressure_released_bytes
                << " full_store_materialized_nodes=0 legacy_plan_materialized_nodes=0";
        });
        if (!complete || !encoded || !encoded->valid())
            return fail(cancelled() ? GpuPaintHierarchyCompatibilityStatus::Cancelled :
                (page_report.encoding_result == SurfacePaintCompatibilityResult::BudgetExceeded ?
                    GpuPaintHierarchyCompatibilityStatus::BudgetExceeded :
                    GpuPaintHierarchyCompatibilityStatus::MaterializationRejected));
        if (encoded->facet_count() != baseline.root_count ||
            (baseline.compatibility_identity_available &&
             value.store_identity != baseline.compatibility_identity))
            return fail(GpuPaintHierarchyCompatibilityStatus::StoreIdentityMismatch);
        SurfacePaintCompatibilityBarrierRequest barrier_request;
        barrier_request.volume_id = value.volume_id;
        barrier_request.mesh_revision = value.revision.mesh_revision;
        barrier_request.domain_revision = value.revision.domain_revision;
        barrier_request.commit_revision = value.revision.commit_revision;
        barrier_request.store_logical_hash = value.store_identity.visible_hash;
        barrier_request.expected_hierarchy_hash = value.store_identity.visible_hash;
        barrier_request.committed_snapshot_published = true;
        barrier_request.has_pending_work = false;
        report.materialization_result = surface_paint_make_encoded_compatibility_barrier_token(
            barrier_request, *encoded, value.canonical_topology->hash, value.barrier_token);
        if (report.materialization_result != SurfacePaintCompatibilityResult::Success)
            return fail(GpuPaintHierarchyCompatibilityStatus::BarrierUnavailable);
        // Scalar carrier only: v8's private typed producer replaces the expanded
        // legacy plan. This is never passed to the v7 materializer/validator.
        value.plan.plan_version = kSurfacePaintCompatibilityEncodedProofVersion;
        value.plan.facet_count = baseline.root_count;
        value.plan.source_hierarchy_hash = value.store_identity.visible_hash;
        value.plan.source_topology_hash = value.canonical_topology->hash;
        value.plan.plan_hash = value.barrier_token.materialization_plan_hash;
        value.plan_arrays_retired = true;
        static_assert(kGpuPaintAuthorityAnnotationTokenVersion ==
            kSurfacePaintCompatibilityAnnotationTokenVersion,
            "sealed Page output must use the exact persisted annotation token domain");
        const uint64_t annotation_token = encoded->annotation_token();
        if (!annotation_token) return fail(GpuPaintHierarchyCompatibilityStatus::MaterializationRejected);
        value.encoded_lease = encoded->allocation_lease();
        encoded->take_data(value.selector_data);
        if (cancelled()) return fail(GpuPaintHierarchyCompatibilityStatus::Cancelled);
        const uint64_t copy_capacity = compatibility_selector_capacity_bytes(value.selector_data) + 256u;
        value.annotation_lease = SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(copy_capacity);
        if (!value.annotation_lease && !cancelled() && release_optional_artifacts() != 0u) {
            value.annotation_lease = SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(copy_capacity);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_final_materialization result=annotation_pressure_retry"
                    << " volume_id=" << request.volume_id
                    << " ready=" << bool(value.annotation_lease)
                    << " pressure_released_bytes=" << pressure_released_bytes;
            });
        }
        if (!value.annotation_lease) return fail(GpuPaintHierarchyCompatibilityStatus::BudgetExceeded);
        value.annotation_data = value.selector_data;
        if (!value.annotation_lease->try_resize(compatibility_selector_capacity_bytes(value.annotation_data) + 256u))
            return fail(GpuPaintHierarchyCompatibilityStatus::BudgetExceeded);
        if (cancelled()) return fail(GpuPaintHierarchyCompatibilityStatus::Cancelled);
        auto& receipt = value.receipt;
        receipt.bridge_version = request.bridge_version; receipt.revision = value.revision;
        receipt.store_identity = value.store_identity; receipt.mesh_hash = value.mesh_hash;
        receipt.source_annotation_timestamp = request.source_annotation_timestamp;
        receipt.topology_hash = value.plan.source_topology_hash;
        receipt.plan_hash = value.plan.plan_hash; receipt.annotation_token = annotation_token;
        receipt.previous_annotation_token = owner.m_published ? owner.m_published->annotation_token : 0u;
        receipt.previous_annotation_timestamp = owner.m_published ? owner.m_published->annotation_timestamp : 0u;
        receipt.annotation_changed = !owner.m_published || owner.m_published->selector_data != value.selector_data;
        if (owner.m_published) value.previous_annotation_data =
            std::shared_ptr<const TriangleSelector::TriangleSplittingData>(owner.m_published, &owner.m_published->selector_data);
        receipt.selector_bit_count = value.selector_data.bitstream.size();
        receipt.barrier_token = value.barrier_token; receipt.valid = true;
        report.actual_topology_hash = receipt.topology_hash;
        report.actual_plan_hash = receipt.plan_hash;
        value.ready = true;
        out_candidate = std::move(prepared);
        return fail(GpuPaintHierarchyCompatibilityStatus::Prepared);
    } catch (const std::bad_alloc&) { return fail(GpuPaintHierarchyCompatibilityStatus::BudgetExceeded); }
      catch (...) { return fail(GpuPaintHierarchyCompatibilityStatus::MaterializationRejected); }
}

GpuPaintHierarchyCompatibilityStatus gpu_paint_prepare_page_final_compatibility(
    GpuPaintHierarchyCompatibilityOwner& owner, const GpuPaintCanonicalPageBaseline& baseline,
    const TriangleMesh& mesh, const GpuPaintHierarchyCompatibilityPrepareRequest& request,
    GpuPaintHierarchyCompatibilityCandidate& candidate, GpuPaintHierarchyCompatibilityReport& report)
{
    return GpuPaintPageCompatibilityAccess::prepare(owner, baseline, mesh, request, candidate, report);
}

GpuPaintHierarchyCompatibilityStatus GpuPaintPageCompatibilityAccess::publish(
    GpuPaintHierarchyCompatibilityOwner&     owner,
    GpuPaintHierarchyCompatibilityCandidate& candidate,
    const SurfacePaintSparseStructuralStore* current_store,
    const GpuPaintCanonicalPageBaseline*     current_page,
    const TriangleMesh&                      current_mesh,
    FacetsAnnotation&                        annotation,
    TriangleSelector*                        live_selector,
    GpuPaintHierarchyCompatibilityReport&    out_report)
{
    GpuPaintHierarchyCompatibilityReport report;
    report.publication_count = owner.m_publication_count;
    if (!owner.on_owner_thread()) {
        report.status = GpuPaintHierarchyCompatibilityStatus::WrongThread;
        out_report    = report;
        return report.status;
    }
    if (!candidate.ready() || candidate.m_impl->topology == nullptr) {
        report.status = GpuPaintHierarchyCompatibilityStatus::CandidateNotReady;
        out_report    = report;
        return report.status;
    }
    bool candidate_selector_available = candidate.m_impl->selector != nullptr;
    if (live_selector != nullptr && candidate_selector_available &&
        !live_selector->can_replace_mutable_state_from(
            *candidate.m_impl->selector)) {
        report.stale_reason =
            GpuPaintHierarchyCompatibilityStaleReason::
                LiveSelectorShapeMismatch;
        report.status = GpuPaintHierarchyCompatibilityStatus::CandidateStale;
        out_report    = report;
        return report.status;
    }
    // Fast path: the candidate carries no private whole-mesh selector. The
    // live selector was already updated by the commit's derived-view import;
    // if that import did not run (rare failure), rebuild the canonical
    // selector here to repair the live state before publication.
    if (!candidate_selector_available && live_selector != nullptr &&
        !candidate.m_impl->derived_selector_synced) {
        try {
            auto repair = std::make_unique<TriangleSelector>(current_mesh);
            repair->deserialize(candidate.m_impl->selector_data, false);
            candidate.m_impl->selector      = std::move(repair);
            candidate_selector_available    = true;
        } catch (const std::bad_alloc&) {
            report.status = GpuPaintHierarchyCompatibilityStatus::BudgetExceeded;
            out_report    = report;
            return report.status;
        }
    }
    if (current_page != nullptr ? !candidate.page_baseline_matches(*current_page) :
        (current_store == nullptr || candidate.page_native() ||
         !store_matches(*current_store, candidate.m_impl->revision, candidate.m_impl->store_identity))) {
        report.status = current_page != nullptr || current_store == nullptr ||
                current_store->revision() != candidate.m_impl->revision ?
                            GpuPaintHierarchyCompatibilityStatus::RevisionMismatch :
                            GpuPaintHierarchyCompatibilityStatus::StoreIdentityMismatch;
        out_report    = report;
        return report.status;
    }

    uint64_t mesh_hash = 0u;
    if (owner.m_cached_topology &&
        owner.m_cached_topology_mesh_hash == candidate.m_impl->mesh_hash) {
        mesh_hash = candidate.m_impl->mesh_hash;
    } else {
        if (!gpu_paint_hierarchy_compatibility_mesh_hash(current_mesh, mesh_hash)) {
            report.status = GpuPaintHierarchyCompatibilityStatus::MeshInvalid;
            out_report    = report;
            return report.status;
        }
    }
    report.expected_mesh_hash = candidate.m_impl->mesh_hash;
    report.actual_mesh_hash   = mesh_hash;
    if (mesh_hash != candidate.m_impl->mesh_hash) {
        report.status = GpuPaintHierarchyCompatibilityStatus::MeshMismatch;
        out_report    = report;
        return report.status;
    }

    const bool topology_cache_hit = owner.m_cached_topology != nullptr &&
        owner.m_cached_topology_mesh_hash == mesh_hash;
    std::shared_ptr<const SurfacePaintCompatibilityTopology>
        current_topology_owner;
    bool raw_topology_equal = false;
    if (topology_cache_hit) {
        // Frozen topology cache hit: canonical hash equality below is the
        // O(1) authority check for this mesh revision; the raw vector compare
        // is only re-derived when the topology was freshly rebuilt.
        current_topology_owner = owner.m_cached_topology;
        report.materialization_result = SurfacePaintCompatibilityResult::Success;
        raw_topology_equal = true;
    } else {
        auto current_topology =
            std::make_shared<SurfacePaintCompatibilityTopology>();
        report.materialization_result =
            build_frozen_compatibility_topology(current_mesh,
                                                *current_topology);
        if (report.materialization_result ==
            SurfacePaintCompatibilityResult::Success) {
            current_topology_owner = std::move(current_topology);
            raw_topology_equal =
                candidate.m_impl->topology != nullptr &&
                compatibility_topologies_equal(*current_topology_owner,
                                               *candidate.m_impl->topology);
        }
    }
    if (report.materialization_result != SurfacePaintCompatibilityResult::Success) {
        report.status = map_materialization_failure(report.materialization_result);
        out_report    = report;
        return report.status;
    }
    std::shared_ptr<const SurfacePaintCanonicalCompatibilityTopology>
        canonical_topology;
    const bool canonical_cache_hit = topology_cache_hit &&
        owner.m_cached_canonical_topology != nullptr;
    if (canonical_cache_hit) {
        canonical_topology = owner.m_cached_canonical_topology;
        report.materialization_result = SurfacePaintCompatibilityResult::Success;
    } else {
        auto canonical =
            std::make_shared<SurfacePaintCanonicalCompatibilityTopology>();
        report.materialization_result =
            surface_paint_build_canonical_compatibility_topology(
                *current_topology_owner, *canonical,
                report.materialization_report);
        if (report.materialization_result ==
            SurfacePaintCompatibilityResult::Success) {
            canonical_topology = std::move(canonical);
        }
    }
    if (report.materialization_result != SurfacePaintCompatibilityResult::Success) {
        report.status = map_materialization_failure(report.materialization_result);
        out_report    = report;
        return report.status;
    }
    report.expected_topology_hash = candidate.m_impl->plan.source_topology_hash;
    report.actual_topology_hash   = canonical_topology->hash;
    if (report.actual_topology_hash != report.expected_topology_hash ||
        !raw_topology_equal) {
        report.stale_reason =
            GpuPaintHierarchyCompatibilityStaleReason::TopologyMismatch;
        report.status = GpuPaintHierarchyCompatibilityStatus::CandidateStale;
        out_report    = report;
        return report.status;
    }

    std::shared_ptr<GpuPaintHierarchyCompatibilityOwner::PublishedRecord>
        mutable_record;
    const bool publication_full_revalidation =
        full_compatibility_verify_enabled();
    try {
        const auto& receipt = candidate.m_impl->receipt;
        report.expected_plan_hash = receipt.plan_hash;
        report.actual_plan_hash = receipt.plan_hash;
        const bool prepared_receipt_matches = receipt.valid &&
            receipt.bridge_version ==
                kGpuPaintHierarchyCompatibilityBridgeVersion &&
            receipt.revision == candidate.m_impl->revision &&
            receipt.store_identity == candidate.m_impl->store_identity &&
            receipt.mesh_hash == candidate.m_impl->mesh_hash &&
            receipt.topology_hash ==
                candidate.m_impl->plan.source_topology_hash &&
            receipt.plan_hash != 0u &&
            receipt.plan_hash == candidate.m_impl->plan.plan_hash &&
            receipt.annotation_token != 0u &&
            receipt.selector_bit_count ==
                candidate.m_impl->selector_data.bitstream.size() &&
            receipt.selector_bit_count ==
                candidate.m_impl->annotation_data.bitstream.size() &&
            receipt.barrier_token == candidate.m_impl->barrier_token;
        if (!prepared_receipt_matches) {
            report.stale_reason =
                GpuPaintHierarchyCompatibilityStaleReason::
                    PreparedReceiptMismatch;
            report.status = GpuPaintHierarchyCompatibilityStatus::CandidateStale;
            out_report    = report;
            return report.status;
        }

        // This scalar is captured on the GUI thread before detached work
        // starts and is checked at the final publication boundary. Earlier
        // producer/heartbeat checks are useful optimizations, but cannot close
        // the race between taking a ready candidate and the later CallAfter
        // publication. Synchronous history recovery intentionally leaves the
        // field zero and uses its existing exact payload proof instead.
        if (receipt.source_annotation_timestamp != 0u &&
            annotation.timestamp() !=
                receipt.source_annotation_timestamp) {
            report.live_annotation_timestamp = annotation.timestamp();
            report.stale_reason =
                GpuPaintHierarchyCompatibilityStaleReason::
                    LiveAnnotationMismatch;
            report.status =
                GpuPaintHierarchyCompatibilityStatus::CandidateStale;
            out_report = report;
            return report.status;
        }

        report.expected_previous_annotation_token =
            receipt.previous_annotation_token;
        report.expected_previous_annotation_timestamp =
            receipt.previous_annotation_timestamp;
        report.actual_previous_annotation_token =
            owner.m_published != nullptr ?
                owner.m_published->annotation_token : 0u;
        report.actual_previous_annotation_timestamp =
            owner.m_published != nullptr ?
                owner.m_published->annotation_timestamp : 0u;
        report.live_annotation_timestamp = annotation.timestamp();
        report.previous_publication_scalar_match =
            receipt.previous_annotation_token ==
                report.actual_previous_annotation_token &&
            receipt.previous_annotation_timestamp ==
                report.actual_previous_annotation_timestamp;
        const bool initial_publication_baseline =
            owner.m_published == nullptr &&
            receipt.previous_annotation_token == 0u &&
            receipt.previous_annotation_timestamp == 0u &&
            candidate.m_impl->previous_annotation_data == nullptr;
        report.live_annotation_timestamp_match =
            owner.m_published != nullptr ?
                annotation.timestamp() ==
                    report.actual_previous_annotation_timestamp :
                initial_publication_baseline;

        bool previous_publication_current =
            report.previous_publication_scalar_match;
        bool live_annotation_current =
            report.live_annotation_timestamp_match;
        if (!previous_publication_current || !live_annotation_current) {
            // A history/current-value rebase may replace PublishedRecord or
            // even retire that transient record while preserving the exact
            // preceding FacetsAnnotation. Rejecting solely on scalar object
            // lifetimes leaves a valid new Store revision permanently
            // unpublished. The candidate retains an alias of the worker's
            // immutable preceding payload, so the exceptional path can prove
            // semantic continuity exactly. These O(payload) comparisons never
            // run on the normal commit path and occur after mouse-up, outside
            // dragging.
            const auto& captured_previous =
                candidate.m_impl->previous_annotation_data;
            if (captured_previous != nullptr) {
                if (owner.m_published != nullptr) {
                    // Most timestamp-only drift retains the same immutable
                    // PublishedRecord. Resolve that case by pointer identity;
                    // compare the payload only for an equivalent replacement.
                    report.previous_publication_exact_match =
                        captured_previous.get() ==
                            &owner.m_published->selector_data ||
                        *captured_previous ==
                            owner.m_published->selector_data;
                } else {
                    // A non-zero captured predecessor token plus the retained
                    // alias proves that the worker did not start from the
                    // initial/no-publication state. The live annotation exact
                    // comparison below is then the replacement publication
                    // proof when the transient owner record was retired.
                    report.previous_publication_exact_match =
                        receipt.previous_annotation_token != 0u;
                }
                if (report.previous_publication_exact_match) {
                    report.live_annotation_exact_match =
                        annotation.get_data() == *captured_previous;
                }
            }
            previous_publication_current =
                previous_publication_current ||
                report.previous_publication_exact_match;
            live_annotation_current = live_annotation_current ||
                (report.previous_publication_exact_match &&
                 report.live_annotation_exact_match);
            if (previous_publication_current && !live_annotation_current) {
                // Undo/Redo may already have installed the exact prepared
                // target in Model while this owner still retains its preceding
                // publication. Keep the sealed receipt, authority/topology,
                // source timestamp and captured predecessor checks above; only
                // whole-value equality can authorize adopting that target.
                report.live_prepared_annotation_exact_match =
                    annotation.get_data() == candidate.m_impl->selector_data;
                live_annotation_current = report.live_prepared_annotation_exact_match;
            }
            report.publication_baseline_rebased =
                previous_publication_current && live_annotation_current;
        }
        if (!previous_publication_current) {
            report.stale_reason =
                GpuPaintHierarchyCompatibilityStaleReason::
                    PreviousPublicationMismatch;
            report.status = GpuPaintHierarchyCompatibilityStatus::CandidateStale;
            out_report = report;
            return report.status;
        }
        if (!live_annotation_current) {
            report.stale_reason =
                GpuPaintHierarchyCompatibilityStaleReason::
                    LiveAnnotationMismatch;
            report.status = GpuPaintHierarchyCompatibilityStatus::CandidateStale;
            out_report = report;
            return report.status;
        }

        // The candidate is opaque and exposes no mutable plan/selector view.
        // Its sealed receipt was produced only after full materialization,
        // selector-token generation, and barrier construction succeeded. The
        // live Store revision/identity and frozen topology were rechecked above,
        // so production publication is now O(1). Retain the old whole-value
        // audit behind the explicit diagnostic switch.
        if (publication_full_revalidation && candidate.page_native()) {
            TriangleSelector oracle(current_mesh);
            oracle.deserialize(candidate.m_impl->selector_data, false);
            if (oracle.serialize() != candidate.m_impl->selector_data) {
                report.status = GpuPaintHierarchyCompatibilityStatus::SelectorRoundTripMismatch;
                out_report = report;
                return report.status;
            }
        } else if (publication_full_revalidation) {
            if (candidate.m_impl->plan_arrays_retired) {
                // The diagnostic switch may have changed after preparation.
                // Require a fresh complete plan instead of skipping the audit.
                report.stale_reason =
                    GpuPaintHierarchyCompatibilityStaleReason::
                        DiagnosticRevalidationMismatch;
                report.status = GpuPaintHierarchyCompatibilityStatus::CandidateStale;
                out_report = report;
                return report.status;
            }
            report.actual_plan_hash =
                surface_paint_compatibility_plan_hash(candidate.m_impl->plan);
            report.materialization_result =
                report.actual_plan_hash != receipt.plan_hash ?
                    SurfacePaintCompatibilityResult::InvalidInput :
                (candidate.m_impl->composed_projection ?
                    SurfacePaintCompatibilityResult::Success :
                    surface_paint_validate_compatibility_materialization(
                        current_store->hierarchy().snapshot(),
                        *canonical_topology, candidate.m_impl->plan,
                        report.materialization_report));
            SurfacePaintCompatibilityBarrierToken barrier;
            const bool selector_matches =
                !candidate_selector_available ||
                candidate.m_impl->selector->serialize() ==
                    candidate.m_impl->selector_data;
            const bool barrier_matches =
                report.materialization_result ==
                    SurfacePaintCompatibilityResult::Success &&
                make_barrier(candidate.m_impl->volume_id,
                             candidate.m_impl->revision,
                             candidate.m_impl->store_identity,
                             candidate.m_impl->composed_projection,
                             candidate.m_impl->plan,
                             report.actual_plan_hash, barrier) ==
                    SurfacePaintCompatibilityResult::Success &&
                barrier == receipt.barrier_token;
            if (!selector_matches || !barrier_matches) {
                report.stale_reason =
                    GpuPaintHierarchyCompatibilityStaleReason::
                        DiagnosticRevalidationMismatch;
                report.status =
                    GpuPaintHierarchyCompatibilityStatus::CandidateStale;
                out_report = report;
                return report.status;
            }
        } else {
            report.materialization_result =
                SurfacePaintCompatibilityResult::Success;
        }
        if (owner.m_publication_count == std::numeric_limits<uint64_t>::max()) {
            report.status = GpuPaintHierarchyCompatibilityStatus::InvalidInput;
            out_report    = report;
            return report.status;
        }

        mutable_record = std::make_shared<
            GpuPaintHierarchyCompatibilityOwner::PublishedRecord>();
        mutable_record->volume_id      = candidate.m_impl->volume_id;
        mutable_record->revision       = candidate.m_impl->revision;
        mutable_record->store_identity = candidate.m_impl->store_identity;
        mutable_record->mesh_hash      = candidate.m_impl->mesh_hash;
        mutable_record->composed_projection =
            candidate.m_impl->composed_projection;
        mutable_record->topology       = current_topology_owner;
        mutable_record->source_topology_hash = receipt.topology_hash;
        mutable_record->annotation_token = receipt.annotation_token;
        mutable_record->selector_bit_count =
            receipt.selector_bit_count;
        mutable_record->barrier_token  = candidate.m_impl->barrier_token;
        mutable_record->encoded_lease = candidate.m_impl->encoded_lease;
        mutable_record->annotation_lease = candidate.m_impl->receipt.annotation_changed &&
            !report.live_prepared_annotation_exact_match ? candidate.m_impl->annotation_lease : nullptr;
    } catch (const std::bad_alloc&) {
        report.status = GpuPaintHierarchyCompatibilityStatus::BudgetExceeded;
        out_report    = report;
        return report.status;
    } catch (...) {
        report.stale_reason =
            GpuPaintHierarchyCompatibilityStaleReason::UnexpectedException;
        report.status = GpuPaintHierarchyCompatibilityStatus::CandidateStale;
        out_report    = report;
        return report.status;
    }

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_compatibility_publish_validation"
            << " prepared_receipt_verified=1"
            << " full_revalidation="
            << PaintProfiling::bool_flag(
                   publication_full_revalidation)
            << " gui_plan_scan="
            << PaintProfiling::bool_flag(publication_full_revalidation)
            << " gui_selector_token_scan=0"
            << " live_prepared_annotation_exact_match="
            << PaintProfiling::bool_flag(report.live_prepared_annotation_exact_match);
    });

    // Cache installation is a failure-atomic no-throw tail: invalidate the
    // key, replace both immutable representations, and publish the new key
    // only after every allocating validation step has succeeded. The record
    // shares this exact raw topology so history receipt capture can prove the
    // cache/record pair by pointer identity.
    if (!topology_cache_hit || !canonical_cache_hit) {
        owner.m_cached_topology_mesh_hash = 0u;
        owner.m_cached_topology = current_topology_owner;
        owner.m_cached_canonical_topology = canonical_topology;
        owner.m_cached_topology_mesh_hash = mesh_hash;
    }

    // This is intentionally the first semantic publication mutation. The
    // previous published annotation token is an immutable owner receipt, so
    // equality is a scalar comparison. The second move-ready selector value
    // was allocated by prepare() (normally on the worker), making this update
    // allocation-free and independent of serialized facet count.
    if (report.live_prepared_annotation_exact_match) {
        // Model already owns this exact history target. Preserve its payload
        // and Undo/Redo timestamp while publishing the compact owner receipt.
        report.annotation_changed = false;
    } else {
        report.annotation_changed = annotation.set_serialized_prevalidated(
            std::move(candidate.m_impl->annotation_data),
            candidate.m_impl->receipt.annotation_changed,
            candidate.m_impl->annotation_lease);
    }
    mutable_record->annotation_timestamp = annotation.timestamp();
    if (live_selector != nullptr && candidate_selector_available) {
        const bool synchronized = live_selector->replace_mutable_state_from(
            *candidate.m_impl->selector);
        // The mesh identity preflight above makes this publication step
        // infallible; the assertion guards that no future refactor separates
        // the preflight from this no-throw swap.
        assert(synchronized);
        static_cast<void>(synchronized);
        report.live_selector_synchronized = synchronized;
    } else if (live_selector != nullptr) {
        // Fast path: the derived-view import already synchronized the live
        // selector, or the repair above replaced its state; no swap needed.
        report.live_selector_synchronized = true;
    }
    report.annotation_unchanged = !report.annotation_changed;
    const uint64_t selector_bit_count =
        candidate.m_impl->receipt.selector_bit_count;
    static_assert(std::is_nothrow_move_assignable<
                      SurfacePaintCompatibilityMaterializationPlan>::value,
                  "Private compatibility plan release must not throw");
    static_assert(std::is_nothrow_move_assignable<
                      TriangleSelector::TriangleSplittingData>::value,
                  "Selector publication record must not allocate");
    // Annotation now owns its failure-atomic copy. The retained record needs
    // only the exact selector value and sealed scalar receipt. The private plan
    // has served all publication proofs and must not become permanent owner
    // state: on large models its vectors account for most of a GiB.
    mutable_record->selector_data =
        std::move(candidate.m_impl->selector_data);
    // Move assignment swaps the record's default used_states into the
    // candidate. An exact history match also leaves the annotation copy
    // unused. Drop both buffers without allocating before returning leases.
    const auto release_capacity = [](auto& values) noexcept {
        std::decay_t<decltype(values)>{}.swap(values);
    };
    for (auto* payload : {&candidate.m_impl->selector_data, &candidate.m_impl->annotation_data}) {
        release_capacity(payload->triangles_to_split);
        release_capacity(payload->bitstream);
        release_capacity(payload->used_states);
    }
    owner.m_published            = std::move(mutable_record);
    owner.m_publication_required = true;
    owner.m_has_published        = true;
    ++owner.m_publication_count;
    report.publication_count  = owner.m_publication_count;
    report.selector_bit_count = selector_bit_count;
    candidate.m_impl->ready = false;
    candidate.m_impl->selector.reset();
    candidate.m_impl->previous_annotation_data.reset();
    candidate.m_impl->topology.reset();
    candidate.m_impl->canonical_topology.reset();
    candidate.m_impl->page_baseline.reset();
    // SurfacePaintCompatibilityMaterializationPlan is a handful of vectors of
    // trivially destructible records. Its noexcept move assignment releases
    // those backing allocations without a serialized per-element teardown.
    candidate.m_impl->plan =
        SurfacePaintCompatibilityMaterializationPlan{};
    // Release quota after the backing allocations, never before: a waiting
    // worker may begin immediately when reset() signals the shared pool.
    candidate.m_impl->memory_lease.reset();
    candidate.m_impl->encoded_lease.reset();
    candidate.m_impl->annotation_lease.reset();
    report.status = GpuPaintHierarchyCompatibilityStatus::Published;
    out_report    = report;
    return report.status;
}

GpuPaintHierarchyCompatibilityStatus gpu_paint_publish_hierarchy_compatibility_candidate(
    GpuPaintHierarchyCompatibilityOwner& owner, GpuPaintHierarchyCompatibilityCandidate& candidate,
    const SurfacePaintSparseStructuralStore& current_store, const TriangleMesh& mesh,
    FacetsAnnotation& annotation, TriangleSelector* selector,
    GpuPaintHierarchyCompatibilityReport& report)
{
    return GpuPaintPageCompatibilityAccess::publish(owner, candidate, &current_store, nullptr,
        mesh, annotation, selector, report);
}

GpuPaintHierarchyCompatibilityStatus gpu_paint_publish_page_final_compatibility(
    GpuPaintHierarchyCompatibilityOwner& owner, GpuPaintHierarchyCompatibilityCandidate& candidate,
    const GpuPaintCanonicalPageBaseline& page, const TriangleMesh& mesh,
    FacetsAnnotation& annotation, GpuPaintHierarchyCompatibilityReport& report)
{
    return GpuPaintPageCompatibilityAccess::publish(owner, candidate, nullptr, &page,
        mesh, annotation, nullptr, report);
}

GpuPaintHierarchyCompatibilityStatus gpu_paint_cancel_hierarchy_compatibility_candidate(GpuPaintHierarchyCompatibilityOwner&     owner,
                                                                                        GpuPaintHierarchyCompatibilityCandidate& candidate)
{
    if (!owner.on_owner_thread())
        return GpuPaintHierarchyCompatibilityStatus::WrongThread;
    if (candidate.m_impl != nullptr)
        candidate.m_impl->clear();
    return GpuPaintHierarchyCompatibilityStatus::Cancelled;
}

bool gpu_paint_capture_hierarchy_compatibility_history_receipt(
    const GpuPaintHierarchyCompatibilityOwner& source_owner,
    GpuPaintHierarchyCompatibilityHistoryReceipt& out_receipt) noexcept
{
    try {
        if (!source_owner.on_owner_thread() ||
            !source_owner.has_published_compatibility())
            return false;

        const GpuPaintHierarchyCompatibilityOwner::PublishedRecord& published =
            *source_owner.m_published;
        const SurfacePaintCompatibilityBarrierToken& barrier =
            published.barrier_token;
        if (published.proof_kind != GpuPaintAuthorityCompatibilityProofKind::FullTopology ||
            barrier.barrier_version != kSurfacePaintCompatibilityBarrierVersion ||
            published.volume_id == std::numeric_limits<uint64_t>::max() ||
            published.mesh_hash == 0u || published.topology == nullptr ||
            source_owner.m_cached_topology.get() != published.topology.get() ||
            source_owner.m_cached_topology_mesh_hash != published.mesh_hash ||
            source_owner.m_cached_canonical_topology == nullptr ||
            source_owner.m_cached_canonical_topology->facet_count !=
                published.topology->facet_count ||
            source_owner.m_cached_canonical_topology->hash !=
                published.source_topology_hash ||
            source_owner.m_cached_canonical_topology->canonical.size() !=
                static_cast<size_t>(published.topology->facet_count) * 3u ||
            published.topology->topology_version !=
                kSurfacePaintCompatibilityTopologyVersion ||
            published.topology->facet_edges.size() !=
                static_cast<size_t>(published.topology->facet_count) * 3u ||
            published.source_topology_hash == 0u ||
            published.annotation_token == 0u ||
            published.selector_bit_count !=
                published.selector_data.bitstream.size() ||
            published.selector_bit_count != barrier.selector_bit_count ||
            published.topology->facet_count == 0u ||
            published.topology->facet_count != barrier.facet_count ||
            barrier.materialization_plan_hash == 0u)
            return false;

        // Reconstruct the original token before exporting it. This is a small
        // scalar receipt check and proves that a partially replaced/corrupted
        // PublishedRecord cannot become a history authority source.
        SurfacePaintCompatibilityBarrierRequest source_request;
        source_request.volume_id = published.volume_id;
        source_request.mesh_revision = published.revision.mesh_revision;
        source_request.domain_revision = published.revision.domain_revision;
        source_request.commit_revision = published.revision.commit_revision;
        source_request.store_logical_hash =
            published.store_identity.visible_hash;
        source_request.expected_hierarchy_hash =
            published.store_identity.visible_hash;
        source_request.committed_snapshot_published = true;
        source_request.has_pending_work = false;
        SurfacePaintCompatibilityBarrierToken reconstructed;
        if (surface_paint_rebase_compatibility_barrier_token(
                source_request, barrier, published.topology->facet_count,
                reconstructed) != SurfacePaintCompatibilityResult::Success ||
            reconstructed != barrier)
            return false;

        GpuPaintHierarchyCompatibilityHistoryReceipt captured;
        captured.volume_id = published.volume_id;
        captured.revision = published.revision;
        captured.store_identity = published.store_identity;
        captured.mesh_hash = published.mesh_hash;
        captured.composed_projection = published.composed_projection;
        captured.topology = published.topology;
        captured.canonical_topology =
            source_owner.m_cached_canonical_topology;
        captured.topology_hash = published.source_topology_hash;
        captured.annotation_token = published.annotation_token;
        captured.selector_bit_count = published.selector_bit_count;
        captured.barrier = barrier;
        static_assert(std::is_nothrow_move_assignable<
                          GpuPaintHierarchyCompatibilityHistoryReceipt>::value,
                      "History receipt publication must not throw");
        out_receipt = std::move(captured);
        return true;
    } catch (...) {
        return false;
    }
}

bool gpu_paint_capture_hierarchy_compatibility_history_receipt(
    const GpuPaintHierarchyCompatibilityCandidate& source_candidate,
    GpuPaintHierarchyCompatibilityHistoryReceipt& out_receipt) noexcept
{
    try {
        if (source_candidate.m_impl == nullptr ||
            !source_candidate.m_impl->ready ||
            source_candidate.m_impl->topology == nullptr ||
            source_candidate.m_impl->canonical_topology == nullptr)
            return false;

        const GpuPaintHierarchyCompatibilityCandidate::Impl& candidate =
            *source_candidate.m_impl;
        const auto& prepared = candidate.receipt;
        const auto& plan = candidate.plan;
        const auto& barrier = candidate.barrier_token;
        const uint64_t selector_bit_count =
            candidate.selector_data.bitstream.size();
        const bool candidate_is_sealed =
            candidate.volume_id != std::numeric_limits<uint64_t>::max() &&
            candidate.mesh_hash != 0u && prepared.valid &&
            prepared.bridge_version ==
                kGpuPaintHierarchyCompatibilityBridgeVersion &&
            prepared.revision == candidate.revision &&
            prepared.store_identity == candidate.store_identity &&
            prepared.mesh_hash == candidate.mesh_hash &&
            prepared.topology_hash != 0u &&
            prepared.topology_hash == plan.source_topology_hash &&
            plan.facet_count != 0u &&
            plan.facet_count == candidate.topology->facet_count &&
            candidate.topology->topology_version ==
                kSurfacePaintCompatibilityTopologyVersion &&
            candidate.topology->facet_edges.size() ==
                static_cast<size_t>(plan.facet_count) * 3u &&
            candidate.canonical_topology->facet_count == plan.facet_count &&
            candidate.canonical_topology->canonical.size() ==
                static_cast<size_t>(plan.facet_count) * 3u &&
            candidate.canonical_topology->hash ==
                prepared.topology_hash &&
            (candidate.composed_projection ||
             plan.source_hierarchy_hash ==
                 candidate.store_identity.visible_hash) &&
            prepared.plan_hash != 0u &&
            prepared.plan_hash == plan.plan_hash &&
            prepared.annotation_token != 0u &&
            prepared.selector_bit_count == selector_bit_count &&
            prepared.selector_bit_count ==
                candidate.annotation_data.bitstream.size() &&
            barrier.materialization_plan_hash == prepared.plan_hash &&
            barrier.selector_bit_count == selector_bit_count &&
            barrier.facet_count == plan.facet_count &&
            prepared.barrier_token == barrier;
        if (!candidate_is_sealed)
            return false;

        // Recompute the complete scalar token from its source tuple. This
        // catches a torn/stale receipt without hashing the plan or selector.
        SurfacePaintCompatibilityBarrierRequest source_request;
        source_request.volume_id = candidate.volume_id;
        source_request.mesh_revision = candidate.revision.mesh_revision;
        source_request.domain_revision = candidate.revision.domain_revision;
        source_request.commit_revision = candidate.revision.commit_revision;
        source_request.store_logical_hash =
            candidate.store_identity.visible_hash;
        source_request.expected_hierarchy_hash =
            candidate.store_identity.visible_hash;
        source_request.committed_snapshot_published = true;
        source_request.has_pending_work = false;
        SurfacePaintCompatibilityBarrierToken reconstructed;
        if (surface_paint_rebase_compatibility_barrier_token(
                source_request, barrier, plan.facet_count,
                reconstructed) != SurfacePaintCompatibilityResult::Success ||
            reconstructed != barrier)
            return false;

        GpuPaintHierarchyCompatibilityHistoryReceipt captured;
        captured.volume_id = candidate.volume_id;
        captured.revision = candidate.revision;
        captured.store_identity = candidate.store_identity;
        captured.mesh_hash = candidate.mesh_hash;
        captured.composed_projection = candidate.composed_projection;
        captured.topology = candidate.topology;
        captured.canonical_topology = candidate.canonical_topology;
        captured.topology_hash = prepared.topology_hash;
        captured.annotation_token = prepared.annotation_token;
        captured.selector_bit_count = prepared.selector_bit_count;
        captured.barrier = barrier;
        out_receipt = std::move(captured);
        return true;
    } catch (...) {
        return false;
    }
}

GpuPaintHierarchyCompatibilityStatus GpuPaintPageCompatibilityAccess::prepare_annotation_record(
    const GpuPaintAuthorityModelVolumeKey& key, const GpuPaintAuthorityCompatibilityReceipt& receipt,
    const ModelVolume& actual_volume, const std::shared_ptr<const TriangleMesh>& expected_mesh_owner,
    uint64_t expected_annotation_epoch, uint64_t annotation_token,
    const GpuPaintHierarchyCompatibilityOwner& previous_owner,
    GpuPaintHierarchyCompatibilityOwner& out_private_owner,
    GpuPaintHierarchyCompatibilityReport& out_report)
{
    GpuPaintHierarchyCompatibilityReport report;
    const auto fail = [&](GpuPaintHierarchyCompatibilityStatus status) {
        report.status = status; out_report = report; return status;
    };
    const auto same_owner = [](const auto& a, const auto& b) {
        return a.get() == b.get() && !a.owner_before(b) && !b.owner_before(a);
    };
    const auto& annotation = actual_volume.surface_paint_annotation(key.annotation_target);
    const bool import_origin = receipt.proof_kind == GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin;
    if (receipt.barrier.selector_bit_count != annotation.get_data().bitstream.size())
        return fail(GpuPaintHierarchyCompatibilityStatus::AnnotationMismatch);
    if (previous_owner.m_publication_count == std::numeric_limits<uint64_t>::max())
        return fail(GpuPaintHierarchyCompatibilityStatus::InvalidInput);
    const uint64_t bytes = compatibility_selector_capacity_bytes(annotation.get_data()) + 256u;
    auto lease = SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(bytes);
    if (!lease) return fail(GpuPaintHierarchyCompatibilityStatus::BudgetExceeded);
    auto record = std::make_shared<GpuPaintHierarchyCompatibilityOwner::PublishedRecord>();
    record->encoded_lease = lease;
    record->volume_id = key.volume_id; record->revision = receipt.source_revision;
    record->store_identity = receipt.store_identity; record->mesh_hash = key.mesh_hash;
    record->proof_kind = receipt.proof_kind;
    record->composed_projection = receipt.composed_projection; record->topology = receipt.topology;
    record->source_topology_hash = receipt.source_topology_hash;
    record->selector_data = annotation.get_data(); record->annotation_token = annotation_token;
    record->annotation_timestamp = expected_annotation_epoch;
    record->selector_bit_count = record->selector_data.bitstream.size(); record->barrier_token = receipt.barrier;
    if (!lease->try_resize(compatibility_selector_capacity_bytes(record->selector_data) + 256u))
        return fail(GpuPaintHierarchyCompatibilityStatus::BudgetExceeded);
    if (annotation.timestamp() != expected_annotation_epoch ||
        !same_owner(expected_mesh_owner, actual_volume.mesh_ptr()))
        return fail(GpuPaintHierarchyCompatibilityStatus::CandidateStale);
    GpuPaintHierarchyCompatibilityOwner prepared = previous_owner;
    if (!import_origin) {
        prepared.m_cached_topology = receipt.topology;
        prepared.m_cached_canonical_topology = receipt.canonical_topology;
        prepared.m_cached_topology_mesh_hash = key.mesh_hash;
    }
    // Keep a different, still-unpublished target's existing obligation.
    // This private record restores only Model's Published predecessor.
    prepared.m_published = std::move(record); prepared.m_has_published = true;
    ++prepared.m_publication_count;
    static_assert(std::is_nothrow_move_assignable<GpuPaintHierarchyCompatibilityOwner>::value,
        "Prepared history annotation publication must not throw");
    out_private_owner = std::move(prepared);
    report.annotation_changed = false; report.annotation_unchanged = true;
    report.publication_baseline_rebased = true; report.live_annotation_timestamp = expected_annotation_epoch;
    report.live_annotation_exact_match = true; report.publication_count = out_private_owner.m_publication_count;
    return fail(GpuPaintHierarchyCompatibilityStatus::Published);
}

GpuPaintHierarchyCompatibilityAdmission gpu_paint_prepare_page_history_annotation_baseline(
    const GpuPaintAuthorityProjectRegistry& registry,
    const GpuPaintAuthorityModelVolumeKey& key,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_page_owner,
    const GpuPaintCanonicalPageBaseline& target_baseline,
    const ModelVolume& actual_volume,
    const std::shared_ptr<const TriangleMesh>& expected_mesh_owner,
    uint64_t expected_annotation_epoch,
    const GpuPaintHierarchyCompatibilityOwner& previous_owner,
    GpuPaintHierarchyCompatibilityOwner& out_private_owner,
    std::unique_ptr<GpuPaintAuthorityProjectRegistry>& out_private_registry,
    GpuPaintPageHistoryAnnotationPreparationReport& out_report,
    GpuPaintAuthorityProjectReport& out_project_report,
    GpuPaintHierarchyCompatibilityReport& out_compatibility_report,
    bool validate_only) noexcept
{
    GpuPaintPageHistoryAnnotationPreparationReport report;
    report.target_revision = target_baseline.revision;
    GpuPaintAuthorityProjectReport project;
    GpuPaintHierarchyCompatibilityReport compatibility;
    const auto finish = [&](GpuPaintHierarchyCompatibilityAdmission admission, const char* reason) {
        report.admission = admission; report.reason = reason;
        out_report = report; out_project_report = project; out_compatibility_report = compatibility;
        return admission;
    };
    const auto same_owner = [](const auto& left, const auto& right) {
        return left.get() == right.get() && !left.owner_before(right) && !right.owner_before(left);
    };
    try {
        const auto* object = actual_volume.get_object();
        const auto* model = object ? object->get_model() : nullptr;
        if (!registry.on_owner_thread() || !previous_owner.on_owner_thread() || !out_private_owner.on_owner_thread())
            return finish(GpuPaintHierarchyCompatibilityAdmission::Rejected, "wrong_thread");
        if (&previous_owner == &out_private_owner || !model || !expected_page_owner ||
            expected_page_owner->page_authority_circuit_broken() || !target_baseline.valid() ||
            key.bridge_version != kGpuPaintAuthorityProjectRegistryVersion ||
            !surface_paint_annotation_target_valid(key.annotation_target) ||
            key.annotation_target != registry.annotation_target() ||
            key.project_identity != registry.project_identity() || key.project_identity != model->id().id ||
            key.object_id != object->id().id || key.volume_id != actual_volume.id().id || key.mesh_hash == 0u ||
            std::find(model->objects.begin(), model->objects.end(), object) == model->objects.end() ||
            std::find(object->volumes.begin(), object->volumes.end(), &actual_volume) == object->volumes.end() ||
            !expected_mesh_owner || !same_owner(expected_mesh_owner, actual_volume.mesh_ptr()) ||
            target_baseline.root_count != actual_volume.mesh().facets_count())
            return finish(GpuPaintHierarchyCompatibilityAdmission::Rejected, "invalid_history_scope");
        const auto& annotation = actual_volume.surface_paint_annotation(key.annotation_target);
        if (!expected_annotation_epoch || annotation.timestamp() != expected_annotation_epoch)
            return finish(GpuPaintHierarchyCompatibilityAdmission::Rejected, "stale_model_annotation");
        uint64_t model_token = 0u;
        if (!gpu_paint_authority_annotation_token(annotation.get_data(), model_token) || !model_token)
            return finish(GpuPaintHierarchyCompatibilityAdmission::Rejected, "invalid_model_annotation");
        const bool local_owner_empty = !previous_owner.has_published_compatibility();
        std::shared_ptr<GpuPaintCanonicalStoreOwner> source_owner;
        std::shared_ptr<const GpuPaintCanonicalStoreValue> source;
        GpuPaintAuthorityCompatibilityReceipt receipt;
        const auto source_status = registry.lease_published_page_predecessor_for_painter(key, target_baseline.root_count,
            target_baseline.revision.mesh_revision, target_baseline.revision.domain_revision,
            model_token, source_owner, source, receipt, project);
        GpuPaintAuthorityProjectReport cpu_origin;
        if (local_owner_empty && source_status == GpuPaintAuthorityProjectStatus::NotApplicable) {
            GpuPaintAuthorityProjectObservation observation;
            if (registry.observe_volume(key, model_token, false, observation, cpu_origin) == GpuPaintAuthorityProjectStatus::Ready) {
                SurfacePaintAuthorityAdmissionToken token;
                registry.admit_volume(observation, token, cpu_origin);
            }
        }
        if (gpu_paint_page_history_annotation_unpublished_predecessor_allowed(local_owner_empty, project, cpu_origin)) {
            if (!validate_only) out_private_registry.reset();
            return finish(GpuPaintHierarchyCompatibilityAdmission::Ready, "unpublished_local_empty_predecessor");
        }
        if (local_owner_empty && source_status == GpuPaintAuthorityProjectStatus::NotApplicable) project = cpu_origin;
        if (source_status != GpuPaintAuthorityProjectStatus::Ready) {
            // Model still owns this exact Published annotation even when its old
            // GPU Page has left history. Restore only its annotation baseline.
            if ((project.core_status == SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch ||
                 project.core_status == SurfacePaintAuthorityObligationStatus::AnnotationMismatch) &&
                registry.lease_published_annotation_for_history(key, expected_page_owner, target_baseline,
                    model_token, receipt, project) == GpuPaintAuthorityProjectStatus::Ready) {
                if (validate_only)
                    return finish(GpuPaintHierarchyCompatibilityAdmission::Ready, "annotation_receipt_verified");
                const auto prepared = GpuPaintPageCompatibilityAccess::prepare_annotation_record(key, receipt,
                    actual_volume, expected_mesh_owner, expected_annotation_epoch, model_token,
                    previous_owner, out_private_owner, compatibility);
                if (prepared != GpuPaintHierarchyCompatibilityStatus::Published)
                    return finish(gpu_paint_page_history_annotation_compatibility_admission(prepared),
                        "private_annotation_baseline_rejected");
                out_private_registry.reset();
                report.source_revision = receipt.source_revision;
                report.baseline_rebound = true;
                report.current_published_predecessor = true;
                report.annotation_receipt_only = true;
                return finish(GpuPaintHierarchyCompatibilityAdmission::Ready, "published_annotation_receipt");
            }
            return finish(gpu_paint_page_history_annotation_project_admission(project), "published_checkpoint_unavailable");
        }
        report.current_published_predecessor = project.core_status == SurfacePaintAuthorityObligationStatus::Ready;
        if (!source || !same_owner(source_owner, expected_page_owner))
            return finish(GpuPaintHierarchyCompatibilityAdmission::Rejected, "checkpoint_owner_mismatch");
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalPageBaseline source_baseline;
        GpuPaintCanonicalStoreShadowReport shadow;
        if (expected_page_owner->prepare_page_history_transition_to_value(source, preflight, source_baseline, shadow) !=
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared || !preflight.armed())
            return finish(GpuPaintHierarchyCompatibilityAdmission::Rejected, "retained_checkpoint_preflight_rejected");
        report.source_revision = source_baseline.revision;
        if (validate_only)
            return finish(GpuPaintHierarchyCompatibilityAdmission::Ready, "retained_checkpoint_verified");
        GpuPaintHierarchyCompatibilityOwner private_owner;
        const auto prepared = gpu_paint_prepare_published_page_history_baseline(registry, key, expected_page_owner,
            source_baseline, actual_volume, expected_mesh_owner, expected_annotation_epoch,
            previous_owner, private_owner, compatibility);
        if (prepared != GpuPaintHierarchyCompatibilityStatus::Published)
            return finish(gpu_paint_page_history_annotation_compatibility_admission(prepared), "private_annotation_baseline_rejected");
        const bool exact_target = source_baseline.version == target_baseline.version &&
            source_baseline.revision == target_baseline.revision && source_baseline.semantic_identity == target_baseline.semantic_identity &&
            source_baseline.root_count == target_baseline.root_count && source_baseline.default_state == target_baseline.default_state &&
            source_baseline.page_authority == target_baseline.page_authority &&
            source_baseline.cpu_store_fallback_available == target_baseline.cpu_store_fallback_available &&
            source_baseline.compatibility_identity_available == target_baseline.compatibility_identity_available &&
            (!source_baseline.compatibility_identity_available || source_baseline.compatibility_identity == target_baseline.compatibility_identity) &&
            same_owner(source_baseline.receipt, target_baseline.receipt) && same_owner(source_baseline.archive, target_baseline.archive) &&
            same_owner(source_baseline.canonical_source, target_baseline.canonical_source);
        std::unique_ptr<GpuPaintAuthorityProjectRegistry> private_registry;
        if (exact_target) {
            private_registry = std::make_unique<GpuPaintAuthorityProjectRegistry>(registry);
            GpuPaintAuthorityCompatibilityHistoryReuse reuse;
            if (private_registry->rebind_published_page_checkpoint_for_painter(key, expected_page_owner,
                    source, target_baseline, model_token, reuse, project) != GpuPaintAuthorityProjectStatus::Applied)
                return finish(gpu_paint_page_history_annotation_project_admission(project), "private_registry_rebind_rejected");
        }
        // All proof checks and allocations precede publication of either private
        // output. A distinct, unpublished target keeps its Registry obligation.
        out_private_owner = std::move(private_owner);
        out_private_registry = std::move(private_registry);
        report.baseline_rebound = true; report.registry_rebound = exact_target;
        return finish(GpuPaintHierarchyCompatibilityAdmission::Ready, report.current_published_predecessor ?
            "published_record_predecessor_prepared" : "historical_checkpoint_predecessor_prepared");
    } catch (const std::bad_alloc&) {
        return finish(GpuPaintHierarchyCompatibilityAdmission::Deferred, "allocation_deferred");
    } catch (...) {
        return finish(GpuPaintHierarchyCompatibilityAdmission::Rejected, "unexpected_preparation_failure");
    }
}

GpuPaintHierarchyCompatibilityStatus gpu_paint_prepare_published_page_history_baseline(
    const GpuPaintAuthorityProjectRegistry& registry,
    const GpuPaintAuthorityModelVolumeKey& key,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& expected_page_owner,
    const GpuPaintCanonicalPageBaseline& target_baseline,
    const ModelVolume& actual_volume,
    const std::shared_ptr<const TriangleMesh>& expected_mesh_owner,
    uint64_t expected_annotation_epoch,
    const GpuPaintHierarchyCompatibilityOwner& previous_owner,
    GpuPaintHierarchyCompatibilityOwner& out_private_owner,
    GpuPaintHierarchyCompatibilityReport& out_report) noexcept
{
    GpuPaintHierarchyCompatibilityReport report;
    const auto fail = [&](GpuPaintHierarchyCompatibilityStatus status) {
        report.status = status; out_report = report; return status;
    };
    try {
        const auto same_owner = [](const auto& lhs, const auto& rhs) {
            return lhs.get() == rhs.get() && !lhs.owner_before(rhs) && !rhs.owner_before(lhs);
        };
        if (!registry.on_owner_thread() || !previous_owner.on_owner_thread() ||
            !out_private_owner.on_owner_thread())
            return fail(GpuPaintHierarchyCompatibilityStatus::WrongThread);
        const auto* object = actual_volume.get_object();
        const auto* model = object ? object->get_model() : nullptr;
        if (&previous_owner == &out_private_owner || !model || !expected_page_owner ||
            expected_page_owner->page_authority_circuit_broken() || !target_baseline.valid() ||
            !surface_paint_annotation_target_valid(key.annotation_target) ||
            key.annotation_target != registry.annotation_target() ||
            key.project_identity != model->id().id || key.object_id != object->id().id ||
            std::find(model->objects.begin(), model->objects.end(), object) == model->objects.end() ||
            std::find(object->volumes.begin(), object->volumes.end(), &actual_volume) == object->volumes.end() ||
            key.volume_id != actual_volume.id().id || key.mesh_hash == 0u ||
            !expected_mesh_owner || !same_owner(expected_mesh_owner, actual_volume.mesh_ptr()) ||
            target_baseline.root_count != actual_volume.mesh().facets_count())
            return fail(GpuPaintHierarchyCompatibilityStatus::InvalidInput);
        const auto& annotation = actual_volume.surface_paint_annotation(key.annotation_target);
        if (!expected_annotation_epoch || annotation.timestamp() != expected_annotation_epoch)
            return fail(GpuPaintHierarchyCompatibilityStatus::CandidateStale);
        uint64_t annotation_token = 0u;
        if (!gpu_paint_authority_annotation_token(annotation.get_data(), annotation_token) || !annotation_token)
            return fail(GpuPaintHierarchyCompatibilityStatus::AnnotationMismatch);
        std::shared_ptr<const GpuPaintCanonicalStoreValue> checkpoint;
        GpuPaintAuthorityCompatibilityReceipt receipt;
        GpuPaintAuthorityProjectReport project;
        if (registry.lease_exact_published_page_checkpoint_for_painter(key, expected_page_owner,
                target_baseline, annotation_token, checkpoint, receipt, project) != GpuPaintAuthorityProjectStatus::Ready ||
            !checkpoint)
            return fail(GpuPaintHierarchyCompatibilityStatus::AnnotationMismatch);
        GpuPaintCanonicalStoreHistoryPreflight history_preflight;
        GpuPaintCanonicalPageBaseline retained;
        GpuPaintCanonicalStoreShadowReport history_report;
        if (expected_page_owner->prepare_page_history_transition_to_value(checkpoint,
                history_preflight, retained, history_report) != GpuPaintCanonicalStoreShadowStatus::HistoryPrepared ||
            !history_preflight.armed())
            return fail(GpuPaintHierarchyCompatibilityStatus::CandidateStale);
        const auto semantic_tree = [](const GpuPaintCanonicalPageBaseline& value) {
            return value.receipt ? value.receipt->page_semantic_tree() :
                (value.archive ? value.archive->page_semantic_tree : nullptr);
        };
        // Only the owner's official history preflight can resolve a physical
        // cold replacement. A caller-written cold_origin link is no proof.
        if (retained.version != target_baseline.version || retained.revision != target_baseline.revision ||
            retained.semantic_identity != target_baseline.semantic_identity ||
            retained.page_authority != target_baseline.page_authority ||
            retained.cpu_store_fallback_available != target_baseline.cpu_store_fallback_available ||
            retained.root_count != target_baseline.root_count || retained.default_state != target_baseline.default_state ||
            retained.compatibility_identity_available != target_baseline.compatibility_identity_available ||
            (retained.compatibility_identity_available && retained.compatibility_identity != target_baseline.compatibility_identity) ||
            !same_owner(retained.canonical_source, target_baseline.canonical_source) ||
            !same_owner(semantic_tree(retained), semantic_tree(target_baseline)) ||
            !same_owner(retained.archive, target_baseline.archive) ||
            !same_owner(retained.receipt, target_baseline.receipt) ||
            receipt.source_revision != target_baseline.revision || receipt.annotation_token != annotation_token ||
            receipt.barrier.selector_bit_count != annotation.get_data().bitstream.size() ||
            receipt.barrier.volume_id != key.volume_id || receipt.barrier.facet_count != target_baseline.root_count ||
            receipt.barrier.commit_revision != target_baseline.revision.commit_revision ||
            receipt.barrier.mesh_revision != target_baseline.revision.mesh_revision ||
            receipt.barrier.domain_revision != target_baseline.revision.domain_revision)
            return fail(GpuPaintHierarchyCompatibilityStatus::CandidateStale);
        const bool import_origin = receipt.proof_kind == GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin;
        if (import_origin) {
            // Only the Registry's genuine import-origin checkpoint and the
            // owner's official StoreProjection preflight may use this compact
            // seal. No topology is inferred from a missing pointer.
            if (!gpu_paint_exact_import_origin_receipt_valid(key, target_baseline.root_count, receipt) ||
                checkpoint->kind() != GpuPaintCanonicalStoreValueKind::StoreProjection ||
                retained.page_authority || !retained.cpu_store_fallback_available ||
                !retained.compatibility_identity_available || retained.compatibility_identity != receipt.store_identity ||
                !retained.receipt || retained.receipt->provenance() !=
                    GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection ||
                !checkpoint->cpu_hierarchy_owner() ||
                retained.receipt->store_receipt().hierarchy_shared() != checkpoint->cpu_hierarchy_owner())
                return fail(GpuPaintHierarchyCompatibilityStatus::CandidateStale);
        } else if (receipt.proof_kind != GpuPaintAuthorityCompatibilityProofKind::FullTopology ||
                   !receipt.topology || !receipt.canonical_topology ||
                   receipt.barrier.barrier_version != kSurfacePaintCompatibilityBarrierVersion) {
            return fail(GpuPaintHierarchyCompatibilityStatus::CandidateStale);
        }
        return GpuPaintPageCompatibilityAccess::prepare_annotation_record(key, receipt, actual_volume,
            expected_mesh_owner, expected_annotation_epoch, annotation_token,
            previous_owner, out_private_owner, out_report);
    } catch (const std::bad_alloc&) { return fail(GpuPaintHierarchyCompatibilityStatus::BudgetExceeded); }
      catch (...) { return fail(GpuPaintHierarchyCompatibilityStatus::MaterializationRejected); }
}

GpuPaintHierarchyCompatibilityStatus
gpu_paint_adopt_hierarchy_compatibility_history_receipt(
    GpuPaintHierarchyCompatibilityOwner& target_owner,
    const SurfacePaintSparseStructuralStore& target_store,
    const TriangleMesh& current_mesh,
    const FacetsAnnotation& live_annotation,
    const GpuPaintHierarchyCompatibilityHistoryAdoptionRequest& request,
    const GpuPaintHierarchyCompatibilityHistoryReceipt& receipt,
    GpuPaintHierarchyCompatibilityReport& out_report) noexcept
{
    GpuPaintHierarchyCompatibilityReport report;
    report.publication_count = target_owner.m_publication_count;
    report.expected_mesh_hash = request.mesh_hash;
    report.expected_topology_hash = receipt.topology_hash;
    report.expected_plan_hash =
        receipt.barrier.materialization_plan_hash;

    if (!target_owner.on_owner_thread()) {
        report.status = GpuPaintHierarchyCompatibilityStatus::WrongThread;
        out_report = report;
        return report.status;
    }
    if (request.bridge_version !=
            kGpuPaintHierarchyCompatibilityBridgeVersion ||
        receipt.bridge_version !=
            kGpuPaintHierarchyCompatibilityBridgeVersion ||
        request.volume_id == std::numeric_limits<uint64_t>::max() ||
        request.mesh_hash == 0u) {
        out_report = report;
        return report.status;
    }
    if (!is_authority_stage(request.rollout_stage)) {
        report.status =
            GpuPaintHierarchyCompatibilityStatus::RolloutStageRejected;
        out_report = report;
        return report.status;
    }
    if (request.has_pending_work) {
        report.status = GpuPaintHierarchyCompatibilityStatus::PendingWork;
        out_report = report;
        return report.status;
    }
    if (!request.structural_store_published) {
        report.status =
            GpuPaintHierarchyCompatibilityStatus::StoreUnpublished;
        out_report = report;
        return report.status;
    }

    // Match normal prepare() semantics: once the caller declares a canonical
    // Authority Store, a failed adoption must not make save/slice fall through
    // to stale Legacy annotation.
    target_owner.m_publication_required = true;
    if (target_store.revision() != request.revision) {
        report.status =
            GpuPaintHierarchyCompatibilityStatus::RevisionMismatch;
        out_report = report;
        return report.status;
    }
    if (target_store.identity() != request.store_identity) {
        report.status =
            GpuPaintHierarchyCompatibilityStatus::StoreIdentityMismatch;
        out_report = report;
        return report.status;
    }

    try {
        const SurfacePaintCompatibilityBarrierToken& sealed = receipt.barrier;
        const uint64_t live_selector_bit_count =
            live_annotation.get_data().bitstream.size();
        const bool receipt_target_matches =
            receipt.volume_id == request.volume_id &&
            receipt.mesh_hash == request.mesh_hash &&
            receipt.store_identity == request.store_identity &&
            receipt.revision.mesh_revision ==
                request.revision.mesh_revision &&
            receipt.revision.domain_revision ==
                request.revision.domain_revision &&
            receipt.topology != nullptr &&
            receipt.topology_hash != 0u &&
            receipt.annotation_token != 0u &&
            receipt.selector_bit_count == live_selector_bit_count &&
            sealed.selector_bit_count == live_selector_bit_count &&
            sealed.materialization_plan_hash != 0u;
        if (!receipt_target_matches) {
            report.stale_reason =
                GpuPaintHierarchyCompatibilityStaleReason::
                    PreparedReceiptMismatch;
            report.status =
                GpuPaintHierarchyCompatibilityStatus::CandidateStale;
            out_report = report;
            return report.status;
        }

        uint64_t actual_mesh_hash = 0u;
        if (request.mesh_identity_prevalidated)
            actual_mesh_hash = request.mesh_hash;
        else if (!gpu_paint_hierarchy_compatibility_mesh_hash(
                     current_mesh, actual_mesh_hash)) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::MeshInvalid;
            out_report = report;
            return report.status;
        }
        report.actual_mesh_hash = actual_mesh_hash;
        if (actual_mesh_hash != request.mesh_hash) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::MeshMismatch;
            out_report = report;
            return report.status;
        }

        // A bridge-produced receipt shares both frozen forms. Validate its
        // pair by the sealed canonical hash, then prefer an already-bound
        // owner pair for the same exact mesh. No edge sort/hash/compare occurs
        // on the normal history path.
        const uint64_t current_facet_count = current_mesh.its.indices.size();
        const bool receipt_topology_shape_matches =
            receipt.topology != nullptr &&
            receipt.topology->topology_version ==
                kSurfacePaintCompatibilityTopologyVersion &&
            current_facet_count != 0u &&
            current_facet_count <= std::numeric_limits<uint32_t>::max() &&
            receipt.topology->facet_count == current_facet_count &&
            receipt.topology->facet_edges.size() ==
                static_cast<size_t>(receipt.topology->facet_count) * 3u &&
            sealed.facet_count == receipt.topology->facet_count;
        const bool receipt_canonical_shape_matches =
            receipt.canonical_topology == nullptr ||
            (receipt.topology != nullptr &&
             receipt.canonical_topology->facet_count ==
                 receipt.topology->facet_count &&
             receipt.canonical_topology->canonical.size() ==
                 static_cast<size_t>(receipt.topology->facet_count) * 3u &&
             receipt.canonical_topology->hash == receipt.topology_hash);
        if (!receipt_topology_shape_matches ||
            !receipt_canonical_shape_matches) {
            report.stale_reason =
                GpuPaintHierarchyCompatibilityStaleReason::TopologyMismatch;
            report.status =
                GpuPaintHierarchyCompatibilityStatus::CandidateStale;
            out_report = report;
            return report.status;
        }

        std::shared_ptr<const SurfacePaintCompatibilityTopology> topology;
        std::shared_ptr<const SurfacePaintCanonicalCompatibilityTopology>
            canonical_topology;
        const bool owner_topology_pair_available =
            target_owner.m_cached_topology != nullptr &&
            target_owner.m_cached_canonical_topology != nullptr &&
            target_owner.m_cached_topology_mesh_hash == request.mesh_hash &&
            target_owner.m_cached_topology->topology_version ==
                kSurfacePaintCompatibilityTopologyVersion &&
            target_owner.m_cached_topology->facet_count ==
                current_facet_count &&
            target_owner.m_cached_topology->facet_edges.size() ==
                static_cast<size_t>(current_facet_count) * 3u &&
            target_owner.m_cached_canonical_topology->facet_count ==
                current_facet_count &&
            target_owner.m_cached_canonical_topology->canonical.size() ==
                static_cast<size_t>(current_facet_count) * 3u &&
            target_owner.m_cached_canonical_topology->hash ==
                receipt.topology_hash;
        if (owner_topology_pair_available) {
            topology = target_owner.m_cached_topology;
            canonical_topology =
                target_owner.m_cached_canonical_topology;
        } else if (receipt.canonical_topology != nullptr) {
            topology = receipt.topology;
            canonical_topology = receipt.canonical_topology;
        } else {
            // An old/external proof without canonical provenance cannot enter
            // the O(1) adoption path when the owner has no verified pair.
            report.stale_reason =
                GpuPaintHierarchyCompatibilityStaleReason::TopologyMismatch;
            report.status =
                GpuPaintHierarchyCompatibilityStatus::CandidateStale;
            out_report = report;
            return report.status;
        }
        report.actual_topology_hash = canonical_topology->hash;

        const uint64_t annotation_timestamp = live_annotation.timestamp();
        if (annotation_timestamp == 0u) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::AnnotationMismatch;
            out_report = report;
            return report.status;
        }
        uint64_t live_annotation_token = 0u;
        if (request.annotation_identity_prevalidated) {
            if (request.annotation_timestamp != annotation_timestamp ||
                request.annotation_token == 0u ||
                request.annotation_token != receipt.annotation_token) {
                report.status =
                    GpuPaintHierarchyCompatibilityStatus::AnnotationMismatch;
                out_report = report;
                return report.status;
            }
            live_annotation_token = request.annotation_token;
        } else if (!gpu_paint_authority_annotation_token(
                       live_annotation.get_data(), live_annotation_token) ||
                   live_annotation_token != receipt.annotation_token) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::AnnotationMismatch;
            out_report = report;
            return report.status;
        }

        // Validate the old sealed token against its original revision before
        // rebasing it. Full Store identity equality above ensures a plan hash
        // from a visually equal but structurally different tree is rejected.
        SurfacePaintCompatibilityBarrierRequest source_barrier_request;
        source_barrier_request.volume_id = receipt.volume_id;
        source_barrier_request.mesh_revision = receipt.revision.mesh_revision;
        source_barrier_request.domain_revision =
            receipt.revision.domain_revision;
        source_barrier_request.commit_revision =
            receipt.revision.commit_revision;
        source_barrier_request.store_logical_hash =
            receipt.store_identity.visible_hash;
        source_barrier_request.expected_hierarchy_hash =
            receipt.store_identity.visible_hash;
        source_barrier_request.committed_snapshot_published = true;
        source_barrier_request.has_pending_work = false;
        SurfacePaintCompatibilityBarrierToken source_reconstructed;
        report.materialization_result =
            surface_paint_rebase_compatibility_barrier_token(
                source_barrier_request, sealed, topology->facet_count,
                source_reconstructed);
        if (report.materialization_result !=
                SurfacePaintCompatibilityResult::Success ||
            source_reconstructed != sealed) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::BarrierUnavailable;
            out_report = report;
            return report.status;
        }

        SurfacePaintCompatibilityBarrierRequest target_barrier_request;
        target_barrier_request.volume_id = request.volume_id;
        target_barrier_request.mesh_revision = request.revision.mesh_revision;
        target_barrier_request.domain_revision =
            request.revision.domain_revision;
        target_barrier_request.commit_revision =
            request.revision.commit_revision;
        target_barrier_request.store_logical_hash =
            request.store_identity.visible_hash;
        target_barrier_request.expected_hierarchy_hash =
            request.store_identity.visible_hash;
        target_barrier_request.committed_snapshot_published = true;
        target_barrier_request.has_pending_work = false;
        SurfacePaintCompatibilityBarrierToken rebased_barrier;
        report.materialization_result =
            surface_paint_rebase_compatibility_barrier_token(
                target_barrier_request, sealed, topology->facet_count,
                rebased_barrier);
        if (report.materialization_result !=
            SurfacePaintCompatibilityResult::Success) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::BarrierUnavailable;
            out_report = report;
            return report.status;
        }

        if (target_owner.m_publication_count ==
            std::numeric_limits<uint64_t>::max()) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::InvalidInput;
            out_report = report;
            return report.status;
        }

        auto record = std::make_shared<
            GpuPaintHierarchyCompatibilityOwner::PublishedRecord>();
        record->volume_id = request.volume_id;
        record->revision = request.revision;
        record->store_identity = request.store_identity;
        record->mesh_hash = request.mesh_hash;
        record->composed_projection = receipt.composed_projection;
        record->topology = topology;
        record->source_topology_hash = receipt.topology_hash;
        record->selector_data = live_annotation.get_data();
        record->annotation_token = live_annotation_token;
        record->annotation_timestamp = annotation_timestamp;
        record->selector_bit_count = live_selector_bit_count;
        record->barrier_token = rebased_barrier;

        // Final owner-thread recheck immediately precedes the no-throw compact
        // publication. History adoption never writes FacetsAnnotation.
        if (target_store.revision() != request.revision ||
            target_store.identity() != request.store_identity ||
            live_annotation.timestamp() != annotation_timestamp) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::CandidateStale;
            out_report = report;
            return report.status;
        }

        static_assert(std::is_nothrow_move_assignable<
                          std::shared_ptr<const GpuPaintHierarchyCompatibilityOwner::PublishedRecord>>::value,
                      "Compact history publication must not throw");
        target_owner.m_cached_topology = topology;
        target_owner.m_cached_canonical_topology = canonical_topology;
        target_owner.m_cached_topology_mesh_hash = request.mesh_hash;
        target_owner.m_published = std::move(record);
        target_owner.m_has_published = true;
        ++target_owner.m_publication_count;

        report.actual_plan_hash =
            rebased_barrier.materialization_plan_hash;
        report.selector_bit_count = live_selector_bit_count;
        report.publication_count = target_owner.m_publication_count;
        report.annotation_changed = false;
        report.annotation_unchanged = true;
        report.live_annotation_timestamp = annotation_timestamp;
        report.live_annotation_timestamp_match = true;
        report.live_annotation_exact_match = true;
        report.publication_baseline_rebased = true;
        report.materialization_result =
            SurfacePaintCompatibilityResult::Success;
        report.status = GpuPaintHierarchyCompatibilityStatus::Published;
        out_report = report;
        return report.status;
    } catch (const std::bad_alloc&) {
        report.status = GpuPaintHierarchyCompatibilityStatus::BudgetExceeded;
        out_report = report;
        return report.status;
    } catch (...) {
        report.stale_reason =
            GpuPaintHierarchyCompatibilityStaleReason::UnexpectedException;
        report.status =
            GpuPaintHierarchyCompatibilityStatus::MaterializationRejected;
        out_report = report;
        return report.status;
    }
}

GpuPaintHierarchyCompatibilityStatus
gpu_paint_adopt_hierarchy_compatibility_history_candidate(
    GpuPaintHierarchyCompatibilityOwner& target_owner,
    GpuPaintHierarchyCompatibilityCandidate& source_candidate,
    const SurfacePaintSparseStructuralStore& target_store,
    const TriangleMesh& current_mesh,
    const FacetsAnnotation& live_annotation,
    const GpuPaintHierarchyCompatibilityHistoryAdoptionRequest& request,
    GpuPaintHierarchyCompatibilityReport& out_report) noexcept
{
    GpuPaintHierarchyCompatibilityReport report;
    report.publication_count = target_owner.m_publication_count;
    try {
        GpuPaintHierarchyCompatibilityHistoryReceipt receipt;
        if (!source_candidate.ready()) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::CandidateNotReady;
            out_report = report;
            return report.status;
        }
        if (!gpu_paint_capture_hierarchy_compatibility_history_receipt(
                source_candidate, receipt)) {
            report.stale_reason =
                GpuPaintHierarchyCompatibilityStaleReason::
                    PreparedReceiptMismatch;
            report.status =
                GpuPaintHierarchyCompatibilityStatus::CandidateStale;
            out_report = report;
            return report.status;
        }
        // Unlike registry receipt adoption, this fallback still owns the
        // exact candidate selector. Require whole-value equality before
        // treating the current annotation as that prepared projection.
        if (source_candidate.m_impl->selector_data !=
            live_annotation.get_data()) {
            report.stale_reason =
                GpuPaintHierarchyCompatibilityStaleReason::
                    PreparedReceiptMismatch;
            report.status =
                GpuPaintHierarchyCompatibilityStatus::CandidateStale;
            out_report = report;
            return report.status;
        }
        const GpuPaintHierarchyCompatibilityStatus status =
            gpu_paint_adopt_hierarchy_compatibility_history_receipt(
                target_owner, target_store, current_mesh, live_annotation,
                request, receipt, report);
        if (status == GpuPaintHierarchyCompatibilityStatus::Published) {
            // Receipt adoption copied the live exact selector into compact
            // owner state. Only now consume the detached candidate and release
            // its plan followed by its quota lease.
            source_candidate.m_impl->clear();
        }
        out_report = report;
        return status;
    } catch (const std::bad_alloc&) {
        report.status = GpuPaintHierarchyCompatibilityStatus::BudgetExceeded;
        out_report = report;
        return report.status;
    } catch (...) {
        report.stale_reason =
            GpuPaintHierarchyCompatibilityStaleReason::UnexpectedException;
        report.status =
            GpuPaintHierarchyCompatibilityStatus::MaterializationRejected;
        out_report = report;
        return report.status;
    }
}
GpuPaintHierarchyCompatibilityStatus gpu_paint_acquire_hierarchy_compatibility_barrier(const GpuPaintHierarchyCompatibilityOwner& owner,
                                                                                       GpuPaintHierarchyRolloutStage          rollout_stage,
                                                                                       GpuPaintHierarchyCompatibilityConsumer consumer,
                                                                                       const SurfacePaintSparseStructuralStore& current_store,
                                                                                       const TriangleMesh&     current_mesh,
                                                                                       const FacetsAnnotation& annotation,
                                                                                       bool                    has_pending_work,
                                                                                       SurfacePaintCompatibilityBarrierToken& out_token,
                                                                                       GpuPaintHierarchyCompatibilityReport&  out_report)
{
    static_cast<void>(consumer); // Save and slice deliberately hash identically.
    GpuPaintHierarchyCompatibilityReport report;
    report.publication_count = owner.m_publication_count;
    if (!owner.on_owner_thread()) {
        report.status = GpuPaintHierarchyCompatibilityStatus::WrongThread;
        out_report    = report;
        return report.status;
    }
    if (!is_authority_stage(rollout_stage)) {
        report.status = GpuPaintHierarchyCompatibilityStatus::RolloutStageRejected;
        out_report    = report;
        return report.status;
    }
    if (has_pending_work) {
        report.status = GpuPaintHierarchyCompatibilityStatus::PendingWork;
        out_report    = report;
        return report.status;
    }
    if (!owner.has_published_compatibility()) {
        report.status = GpuPaintHierarchyCompatibilityStatus::StoreUnpublished;
        out_report    = report;
        return report.status;
    }
    const GpuPaintHierarchyCompatibilityOwner::PublishedRecord& published =
        *owner.m_published;
    if (current_store.revision() != published.revision) {
        report.status = GpuPaintHierarchyCompatibilityStatus::RevisionMismatch;
        out_report    = report;
        return report.status;
    }
    if (current_store.identity() != published.store_identity) {
        report.status = GpuPaintHierarchyCompatibilityStatus::StoreIdentityMismatch;
        out_report    = report;
        return report.status;
    }

    uint64_t mesh_hash = 0u;
    if (!gpu_paint_hierarchy_compatibility_mesh_hash(current_mesh, mesh_hash)) {
        report.status = GpuPaintHierarchyCompatibilityStatus::MeshInvalid;
        out_report    = report;
        return report.status;
    }
    report.expected_mesh_hash = published.mesh_hash;
    report.actual_mesh_hash   = mesh_hash;
    if (mesh_hash != published.mesh_hash) {
        report.status = GpuPaintHierarchyCompatibilityStatus::MeshMismatch;
        out_report    = report;
        return report.status;
    }

    SurfacePaintCompatibilityTopology current_topology;
    report.materialization_result =
        build_frozen_compatibility_topology(current_mesh, current_topology);
    if (report.materialization_result !=
        SurfacePaintCompatibilityResult::Success) {
        report.status = map_materialization_failure(
            report.materialization_result);
        out_report = report;
        return report.status;
    }
    report.expected_topology_hash = published.source_topology_hash;
    report.actual_topology_hash =
        compatibility_topology_hash(current_topology);
    if (report.expected_topology_hash == 0u ||
        report.actual_topology_hash != report.expected_topology_hash ||
        published.topology == nullptr ||
        !compatibility_topologies_equal(current_topology,
                                        *published.topology)) {
        report.stale_reason =
            GpuPaintHierarchyCompatibilityStaleReason::TopologyMismatch;
        report.status =
            GpuPaintHierarchyCompatibilityStatus::CandidateStale;
        out_report = report;
        return report.status;
    }
    if (annotation.get_data() != published.selector_data) {
        report.status =
            GpuPaintHierarchyCompatibilityStatus::AnnotationMismatch;
        out_report = report;
        return report.status;
    }

    try {
        const uint64_t selector_bit_count =
            published.selector_data.bitstream.size();
        const SurfacePaintCompatibilityBarrierToken& sealed =
            published.barrier_token;
        report.expected_plan_hash = sealed.materialization_plan_hash;
        report.actual_plan_hash   = sealed.materialization_plan_hash;
        report.selector_bit_count = selector_bit_count;
        if (published.volume_id == std::numeric_limits<uint64_t>::max() ||
            published.annotation_token == 0u ||
            published.annotation_timestamp == 0u ||
            published.selector_bit_count != selector_bit_count ||
            sealed.selector_bit_count != selector_bit_count ||
            sealed.facet_count != current_topology.facet_count ||
            sealed.materialization_plan_hash == 0u) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::BarrierUnavailable;
            out_report = report;
            return report.status;
        }

        // Recompute the small barrier receipt from current authority scalars.
        // This verifies every revision/store/hierarchy/selector field and its
        // input hash without retaining or scanning the exact plan on each save
        // or slice admission.
        SurfacePaintCompatibilityBarrierRequest barrier_request;
        barrier_request.volume_id = published.volume_id;
        barrier_request.mesh_revision = published.revision.mesh_revision;
        barrier_request.domain_revision = published.revision.domain_revision;
        barrier_request.commit_revision = published.revision.commit_revision;
        barrier_request.store_logical_hash =
            published.store_identity.visible_hash;
        barrier_request.expected_hierarchy_hash =
            published.store_identity.visible_hash;
        barrier_request.committed_snapshot_published = true;
        barrier_request.has_pending_work = false;
        SurfacePaintCompatibilityBarrierToken token;
        report.materialization_result =
            surface_paint_rebase_compatibility_barrier_token(
                barrier_request, sealed, current_topology.facet_count, token);
        if (report.materialization_result !=
                SurfacePaintCompatibilityResult::Success ||
            token != sealed) {
            report.status =
                GpuPaintHierarchyCompatibilityStatus::BarrierUnavailable;
            out_report = report;
            return report.status;
        }

        if (full_compatibility_verify_enabled() &&
            !published.composed_projection) {
            // Explicit diagnostics rebuild one private exact plan and compare
            // its complete stable hash with the sealed publication proof. This
            // path is never enabled by ordinary save/slice acquisition. Do not
            // call the reference validator here: it would construct a second
            // full plan and double the diagnostic peak.
            SurfacePaintCompatibilityMaterializationPlan diagnostic_plan;
            const auto diagnostic_snapshot = current_store.hierarchy().snapshot();
            // A persisted receipt contains an opaque plan hash, not the plan
            // representation. Try the bounded proof first for eligible values;
            // old v4 receipts still use the reference rebuild on a mismatch.
            bool compact_matches = false;
            if (diagnostic_snapshot.default_state == SurfacePaintState::Unpainted) {
                SurfacePaintCanonicalCompatibilityTopology diagnostic_topology;
                report.materialization_result = surface_paint_build_canonical_compatibility_topology(
                    current_topology, diagnostic_topology, report.materialization_report);
                if (report.materialization_result == SurfacePaintCompatibilityResult::Success) {
                    report.materialization_result = surface_paint_build_streamed_compatibility_materialization(
                        diagnostic_snapshot, diagnostic_topology, SurfacePaintCompatibilityBudget::unlimited(),
                        diagnostic_plan, report.materialization_report);
                    compact_matches = report.materialization_result == SurfacePaintCompatibilityResult::Success &&
                        diagnostic_plan.plan_hash == sealed.materialization_plan_hash;
                }
            }
            if (!compact_matches) {
                diagnostic_plan = {}; // Never overlap two complete candidates.
                report.materialization_result =
                surface_paint_build_compatibility_materialization(
                    diagnostic_snapshot, current_topology,
                    SurfacePaintCompatibilityBudget::unlimited(),
                    diagnostic_plan, report.materialization_report);
            }
            if (report.materialization_result !=
                SurfacePaintCompatibilityResult::Success) {
                report.status = map_materialization_failure(
                    report.materialization_result);
                out_report = report;
                return report.status;
            }
            report.actual_plan_hash =
                surface_paint_compatibility_plan_hash(diagnostic_plan);
            SurfacePaintCompatibilityBarrierToken diagnostic_token;
            const bool diagnostic_match =
                diagnostic_plan.source_topology_hash ==
                    published.source_topology_hash &&
                diagnostic_plan.source_hierarchy_hash ==
                    published.store_identity.visible_hash &&
                diagnostic_plan.plan_hash == report.actual_plan_hash &&
                report.actual_plan_hash == report.expected_plan_hash &&
                make_barrier(
                    published.volume_id, published.revision,
                    published.store_identity, false, diagnostic_plan,
                    report.actual_plan_hash, diagnostic_token) ==
                    SurfacePaintCompatibilityResult::Success &&
                diagnostic_token == sealed;
            if (!diagnostic_match) {
                report.stale_reason =
                    GpuPaintHierarchyCompatibilityStaleReason::
                        DiagnosticRevalidationMismatch;
                report.status =
                    GpuPaintHierarchyCompatibilityStatus::CandidateStale;
                out_report = report;
                return report.status;
            }
        } else {
            report.materialization_result =
                SurfacePaintCompatibilityResult::Success;
        }

        report.status = GpuPaintHierarchyCompatibilityStatus::Published;
        out_token     = token;
        out_report    = report;
        return report.status;
    } catch (const std::bad_alloc&) {
        report.status = GpuPaintHierarchyCompatibilityStatus::BudgetExceeded;
        out_report    = report;
        return report.status;
    } catch (...) {
        report.status =
            GpuPaintHierarchyCompatibilityStatus::BarrierUnavailable;
        out_report = report;
        return report.status;
    }
}
} // namespace Slic3r::GUI
