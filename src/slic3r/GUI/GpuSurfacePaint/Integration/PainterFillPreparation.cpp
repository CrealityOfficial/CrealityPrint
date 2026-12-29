// Optional hover preparation. Workers own a snapshot and never access a GUI
// selector, ModelVolume, canvas, authority store, or OpenGL context.
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "../Compatibility/BackgroundPreparation.hpp"
#include "../Policy/MemoryBudget.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include <climits>
#include <cmath>
#include <stdexcept>
#include <thread>
#include <imgui/imgui.h>

namespace Slic3r::GUI {
namespace {
constexpr uint64_t snapshot_step_bytes = 8u << 20;
constexpr uint64_t fill_gui_step_budget_us = 4000u;
template<class T> uint64_t owned_vector_bytes(const std::vector<T>& values)
{ return uint64_t(values.capacity()) * sizeof(T); }
uint64_t owned_graph_bytes(const TriangleSelector::FillRegionGraph& graph)
{
    uint64_t bytes = owned_vector_bytes(graph.facets);
    bytes = gpu_paint_memory_add(bytes, owned_vector_bytes(graph.offsets));
    bytes = gpu_paint_memory_add(bytes, owned_vector_bytes(graph.neighbors));
    bytes = gpu_paint_memory_add(bytes, owned_vector_bytes(graph.states));
    bytes = gpu_paint_memory_add(bytes, owned_vector_bytes(graph.areas));
    return gpu_paint_memory_add(bytes, owned_vector_bytes(graph.neighbor_states));
}
template<class Job> void detach_fill_worker(std::thread& worker, const std::shared_ptr<Job>& job)
{
    try { worker.detach(); }
    catch (...) {
        job->cancelled.store(true, std::memory_order_relaxed);
        // Only a failed thread detach can reach this join; ordinary cancellation
        // and tool shutdown never wait for worker completion on the GUI thread.
        if (worker.joinable()) worker.join();
        throw;
    }
}
}

struct TriangleSelectorGUI::FillPreparation {
    struct Selector final : TriangleSelector {
        Selector(const TriangleMesh& mesh,
                 std::shared_ptr<const std::vector<Vec3i32>> neighbors,
                 std::shared_ptr<const std::vector<Vec3f>> normals, float edge_limit,
                 int invalid, uint64_t revision, uint64_t topology_revision)
            : TriangleSelector(mesh, std::move(neighbors), std::move(normals),
                               edge_limit, ImmutableGeometryTag{})
        {
            m_invalid_triangles = invalid;
            m_fill_region_revision = revision;
            m_fill_region_topology_revision = topology_revision;
        }
        auto& triangles() { return m_triangles; }
        auto& vertices() { return m_vertices; }
    };
    enum class Stage { RefreshValidate, RefreshStates, Snapshot, Graph, Gpu, Finalize }
        stage = Stage::Snapshot;
    std::shared_ptr<const TriangleMesh> mesh;
    std::unique_ptr<Selector> selector;
    std::atomic<bool> cancelled{false}, done{false};
    // A conservative reservation during worker allocation; no cross-thread
    // reads of vector capacity while the worker owns those vectors.
    std::atomic<uint64_t> accounted_bytes{0};
    bool launched = false, graph_ok = false, topology_hit = false;
    bool finalize_ok = false, retain_topology = true;
    int last_gui_frame = -1;
    uint64_t revision = 0, topology_revision = 0, started_us = 0;
    uint64_t selection_revision = 0;
    uint64_t host_limit = 0, gpu_limit = 0, graph_budget = 0;
    uint64_t snapshot_us = 0, graph_us = 0, refresh_us = 0;
    uint64_t finalize_us = 0, index_budget = 0;
    uint64_t selection_clear_us = 0;
    uint64_t active_us = 0, max_step_us = 0, retained_gpu_before = 0;
    uint32_t steps = 0;
    float angle = 0.f;
    size_t refresh_node = 0;
    FillRegionGraph graph;
    std::vector<uint32_t> labels, heads, next;
    GpuPaintFillComponentsReport report;
    GpuPaintFillLabelIndexReport finalize_report;
};

struct TriangleSelectorGUI::ExactFillPreparation {
    enum class Stage { Snapshot, Worker, Failed } stage = Stage::Snapshot;
    std::shared_ptr<const TriangleMesh> mesh;
    TriangleSplittingData data;
    std::unique_ptr<TriangleSelector> selector;
    StateOnlySyncPlan plan;
    const TriangleSelector* owner = nullptr; // Identity only; never read by worker.
    std::atomic<bool> cancelled{false}, done{false};
    std::atomic<uint64_t> accounted_bytes{0};
    uint64_t revision = 0, topology_revision = 0, dirty_revision = 0, selection_revision = 0;
    uint64_t started_us = 0, elapsed_us = 0, payload_bytes = 0, allowed_bytes = 0;
    uint64_t snapshot_bytes = 0, snapshot_us = 0, proof_us = 0, full_prepare_us = 0;
    uint64_t gui_active_us = 0, max_gui_step_us = 0;
    uint32_t steps = 0;
    size_t input_mapping_count = 0, input_bit_count = 0;
    bool exact = false, state_only = false, needs_full = false, launched = false;
    bool data_captured = false, reported = false;
    const char* reason = "snapshot_pending";
};

uint64_t TriangleSelectorGUI::gpu_fill_preparation_bytes() const noexcept
{
    uint64_t bytes = m_gpu_fill_preparation ?
        m_gpu_fill_preparation->accounted_bytes.load(std::memory_order_relaxed) : 0u;
    if (m_gpu_fill_retired_preparation)
        bytes = gpu_paint_memory_add(bytes,
            m_gpu_fill_retired_preparation->accounted_bytes.load(std::memory_order_relaxed));
    if (m_gpu_fill_exact_preparation)
        bytes = gpu_paint_memory_add(bytes,
            m_gpu_fill_exact_preparation->accounted_bytes.load(std::memory_order_relaxed));
    if (m_gpu_fill_retired_exact)
        bytes = gpu_paint_memory_add(bytes,
            m_gpu_fill_retired_exact->accounted_bytes.load(std::memory_order_relaxed));
    return bytes;
}

void TriangleSelectorGUI::cancel_gpu_fill_exact_snapshot() noexcept
{
    if (m_gpu_fill_retired_exact && m_gpu_fill_retired_exact->done.load(std::memory_order_acquire))
        m_gpu_fill_retired_exact.reset();
    if (m_gpu_fill_exact_preparation) {
        m_gpu_fill_exact_preparation->cancelled.store(true, std::memory_order_relaxed);
        if (m_gpu_fill_exact_preparation->launched &&
            !m_gpu_fill_exact_preparation->done.load(std::memory_order_acquire))
            m_gpu_fill_retired_exact = std::move(m_gpu_fill_exact_preparation);
        else
            m_gpu_fill_exact_preparation.reset();
    }
    m_gpu_fill_exact_pending = false;
}

GpuPaintFillStepStatus TriangleSelectorGUI::prepare_gpu_fill_exact_snapshot(
    const TriangleSplittingData& data, std::unique_ptr<TriangleSelector>& prepared,
    StateOnlySyncPlan& state_only_plan)
{
    using Status = GpuPaintFillStepStatus;
    const uint64_t step_started = PaintProfiling::timestamp_us();
    m_gpu_fill_exact_pending = false;
    if (!m_gpu_fill_enabled || !m_gpu_fill_mesh_owner || m_gpu_fill_mesh_owner.get() != &m_mesh)
        return Status::Failed;
    const uint64_t revision = fill_region_revision(), topology = fill_region_topology_revision();
    const auto matches = [&](const ExactFillPreparation& job) {
        return job.owner == this && job.mesh.get() == &m_mesh && job.revision == revision &&
            job.topology_revision == topology && job.dirty_revision == m_pending_changed_source_facets_revision &&
            job.selection_revision == seed_fill_selection_revision() &&
            (job.data_captured ? job.data == data :
                job.input_mapping_count == data.triangles_to_split.size() && job.input_bit_count == data.bitstream.size());
    };
    if (m_gpu_fill_exact_preparation && !matches(*m_gpu_fill_exact_preparation))
        cancel_gpu_fill_exact_snapshot();
    const auto record_step = [&](const std::shared_ptr<ExactFillPreparation>& job) {
        const uint64_t elapsed = PaintProfiling::timestamp_us() - step_started;
        job->gui_active_us += elapsed;
        job->max_gui_step_us = std::max(job->max_gui_step_us, elapsed);
        ++job->steps;
    };
    const auto pending = [&](const std::shared_ptr<ExactFillPreparation>& job = {}) {
        if (job) record_step(job);
        m_gpu_fill_exact_pending = true;
        return Status::Pending;
    };
    const auto report = [&](const std::shared_ptr<ExactFillPreparation>& job, bool ready) {
        if (job->reported) return;
        job->reported = true;
        PaintProfiling::log_info([&](auto& out) {
            out << "phase=gpu_paint_fill_exact_prepare async=1"
                << " result=" << (ready ? "ready" : "failed")
                << " terminal=" << int(!ready) << " reason=" << job->reason
                << " stage=" << (job->launched ? "worker" : "snapshot")
                << " selector_sync=" << (job->state_only ? "async_state_only" : "async_full_replace")
                << " selector_revision=" << revision << " topology_revision=" << topology
                << " snapshot_bytes=" << job->snapshot_bytes << " snapshot_us=" << job->snapshot_us
                << " worker_proof_us=" << job->proof_us << " worker_full_prepare_us=" << job->full_prepare_us
                << " worker_us=" << job->elapsed_us << " gui_active_us=" << job->gui_active_us
                << " max_gui_step_us=" << job->max_gui_step_us << " async_steps=" << job->steps
                << " total_us=" << PaintProfiling::timestamp_us() - job->started_us
                << " authority_mutated=0";
        });
    };
    const auto fail = [&](const std::shared_ptr<ExactFillPreparation>& job, const char* reason) {
        job->reason = reason;
        job->selector.reset(); job->plan = {}; job->exact = false;
        job->stage = ExactFillPreparation::Stage::Failed;
        job->accounted_bytes.store(job->payload_bytes, std::memory_order_relaxed);
        job->done.store(true, std::memory_order_release);
        record_step(job); report(job, false);
        return Status::Failed;
    };
    if (m_gpu_fill_retired_exact) {
        if (!m_gpu_fill_retired_exact->done.load(std::memory_order_acquire)) return pending();
        m_gpu_fill_retired_exact.reset();
    }
    if (m_gpu_fill_exact_preparation && m_gpu_fill_exact_preparation->launched) {
        auto job = m_gpu_fill_exact_preparation;
        if (!job->done.load(std::memory_order_acquire)) return pending(job);
        const bool exact = job->exact && matches(*job) &&
            (job->state_only ? state_only_sync_plan_current(job->plan) :
                job->selector && can_replace_mutable_state_from(*job->selector));
        record_step(job); report(job, exact);
        if (!exact) {
            // Retain this terminal key, including its immutable payload, so a
            // rejected optional job is not relaunched on every render/hover.
            job->stage = ExactFillPreparation::Stage::Failed;
            return Status::Failed;
        }
        if (job->state_only) state_only_plan = std::move(job->plan);
        else prepared = std::move(job->selector);
        m_gpu_fill_exact_preparation.reset();
        return Status::Complete;
    }
    if (m_gpu_fill_exact_preparation &&
        m_gpu_fill_exact_preparation->stage == ExactFillPreparation::Stage::Failed)
        return Status::Failed;
    // Stop obsolete optional work, but keep the completed geometry CSR and its
    // SSBO cache until exact proof says whether topology really changed.
    if (!m_gpu_fill_exact_preparation) cancel_gpu_fill_preparation();
    reap_gpu_fill_preparation();
    if (m_gpu_fill_retired_preparation) return pending();
    std::shared_ptr<ExactFillPreparation> job = m_gpu_fill_exact_preparation;
    try {
        if (!job) {
            job = std::make_shared<ExactFillPreparation>();
            job->owner = this; job->mesh = m_gpu_fill_mesh_owner;
            job->revision = revision; job->topology_revision = topology;
            job->dirty_revision = m_pending_changed_source_facets_revision;
            job->selection_revision = seed_fill_selection_revision();
            job->started_us = step_started;
            job->input_mapping_count = data.triangles_to_split.size();
            job->input_bit_count = data.bitstream.size();
            m_gpu_fill_exact_preparation = job;
            const uint64_t retained = gpu_fill_host_bytes();
            const auto budget = gpu_paint_query_memory_budget(retained);
            const uint64_t host_limit = std::min<uint64_t>(uint64_t(1) << 30, budget.host_limit_bytes);
            if (retained >= host_limit) return fail(job, "host_budget");
            job->allowed_bytes = host_limit - retained;
            const uint64_t input_bytes = uint64_t(data.triangles_to_split.size()) * sizeof(TriangleBitStreamMapping) +
                ((data.bitstream.size() + 63u) / 64u) * 8u + 32u;
            if (input_bytes > job->allowed_bytes) return fail(job, "input_payload_budget");
            job->data = data; job->data_captured = true;
            job->payload_bytes = uint64_t(job->data.triangles_to_split.capacity()) * sizeof(TriangleBitStreamMapping) +
                (job->data.bitstream.capacity() + 7u) / 8u + 32u;
            if (job->payload_bytes > job->allowed_bytes) return fail(job, "input_payload_capacity_budget");
            // A logically reset entry shell may have no encoded
            // paint, but still has no mutable source arrays.
            job->needs_full = has_deferred_state() || source_geometry_deferred();
            if (job->needs_full) {
                job->selector = make_isolated_geometry_selector();
            } else {
                const uint64_t snapshot_bytes = uint64_t(m_triangles.size()) * sizeof(Triangle) +
                    uint64_t(m_vertices.size()) * sizeof(Vertex) +
                    uint64_t(m_pending_paint_changed_source_facets.size() + m_pending_render_changed_source_facets.size()) * sizeof(int) +
                    uint64_t(m_pending_paint_changed_source_facet_mask.size() + m_pending_render_changed_source_facet_mask.size());
                if (snapshot_bytes > job->allowed_bytes - job->payload_bytes)
                    return fail(job, "snapshot_budget");
                job->selector = make_isolated_state_only_selector();
                if (!job->selector) return fail(job, "snapshot_unavailable");
                job->snapshot_bytes = isolated_state_only_storage_bytes(*job->selector);
                if (job->snapshot_bytes > job->allowed_bytes - job->payload_bytes)
                    return fail(job, "snapshot_capacity_budget");
            }
            job->accounted_bytes.store(job->allowed_bytes, std::memory_order_relaxed);
            PaintProfiling::log_info([&](auto& out) {
                out << "phase=gpu_paint_fill_exact_prepare async=1 result=pending"
                    << " stage=" << (job->needs_full ? "worker" : "snapshot")
                    << " selector_revision=" << revision << " topology_revision=" << topology
                    << " snapshot_bytes=" << job->snapshot_bytes << " authority_mutated=0";
            });
        }
        bool complete = job->needs_full;
        if (!complete) {
            const uint64_t capture_started = PaintProfiling::timestamp_us();
            do {
                if (!copy_isolated_state_only_snapshot_step(*job->selector, size_t(8u << 20), complete))
                    return fail(job, "snapshot_stale");
            } while (!complete && PaintProfiling::timestamp_us() - step_started < 4000u);
            job->snapshot_us += PaintProfiling::timestamp_us() - capture_started;
        }
        if (!complete) return pending(job);
        job->stage = ExactFillPreparation::Stage::Worker;
        std::thread worker([job] {
            gpu_paint_lower_optional_thread_priority();
            const uint64_t started = PaintProfiling::timestamp_us();
            try {
                if (!job->cancelled.load(std::memory_order_relaxed) && !job->needs_full) {
                    StateOnlySyncFailure failure = StateOnlySyncFailure::None;
                    const uint64_t proof_started = PaintProfiling::timestamp_us();
                    job->state_only = job->selector->prepare_state_only_deserialize(job->data, job->plan,
                        job->allowed_bytes - job->snapshot_bytes - job->payload_bytes, &failure);
                    job->proof_us = PaintProfiling::timestamp_us() - proof_started;
                    if (job->state_only) { job->exact = true; job->reason = "exact_tree_match"; }
                    else if (failure == StateOnlySyncFailure::TopologyMismatch) job->needs_full = true;
                    else job->reason = failure == StateOnlySyncFailure::HostBudget ? "proof_host_budget" :
                        failure == StateOnlySyncFailure::HostAllocation ? "proof_host_allocation" : "invalid_snapshot_or_input";
                }
                if (job->needs_full && !job->cancelled.load(std::memory_order_relaxed)) {
                    const uint64_t full_started = PaintProfiling::timestamp_us();
                    // Validate the complete canonical stream, including roots,
                    // extension nibbles and used states, before deserialize.
                    uint64_t nodes = job->mesh->its.indices.size(), vertices = job->mesh->its.vertices.size();
                    size_t cursor = 0;
                    std::array<bool, size_t(EnforcerBlockerType::ExtruderMax) + 1u> used{};
                    if (job->data.bitstream.size() % 4u != 0u || job->data.used_states.size() != used.size())
                        throw std::runtime_error("invalid exact fill stream");
                    auto nibble = [&]() -> unsigned {
                        if (job->data.bitstream.size() - cursor < 4u) throw std::runtime_error("truncated exact fill stream");
                        unsigned code = 0;
                        for (unsigned bit = 0; bit != 4; ++bit) code |= unsigned(job->data.bitstream[cursor++]) << bit;
                        return code;
                    };
                    int previous_root = -1;
                    for (const auto& mapping : job->data.triangles_to_split) {
                        if (mapping.triangle_idx <= previous_root || mapping.triangle_idx < 0 ||
                            size_t(mapping.triangle_idx) >= job->mesh->its.indices.size() ||
                            mapping.bitstream_start_idx < 0 || size_t(mapping.bitstream_start_idx) != cursor)
                            throw std::runtime_error("invalid exact fill mapping");
                        previous_root = mapping.triangle_idx;
                        size_t remaining = 1;
                        bool root = true;
                        while (remaining != 0u) {
                            if (job->cancelled.load(std::memory_order_relaxed)) throw std::runtime_error("cancelled");
                            const unsigned code = nibble(), sides = code & 3u;
                            --remaining;
                            if (sides) {
                                if ((sides == 3u && (code >> 2u) != 0u) || (sides != 3u && (code >> 2u) >= 3u))
                                    throw std::runtime_error("invalid exact fill descriptor");
                                remaining += sides + 1u; nodes += sides + 1u; vertices += sides;
                                if (remaining > (job->data.bitstream.size() - cursor) / 4u)
                                    throw std::runtime_error("truncated exact fill tree");
                            } else {
                                unsigned state = code >> 2u;
                                if (state == 3u) {
                                    unsigned extension;
                                    do {
                                        extension = nibble(); state += extension;
                                        if (state > unsigned(EnforcerBlockerType::ExtruderMax))
                                            throw std::runtime_error("invalid exact fill state");
                                    } while (extension == 15u);
                                }
                                if (root && state == 0u) throw std::runtime_error("noncanonical empty root");
                                used[state] = true;
                            }
                            root = false;
                        }
                    }
                    if (cursor != job->data.bitstream.size()) throw std::runtime_error("trailing exact fill bits");
                    for (size_t state = 0; state != used.size(); ++state)
                        if (used[state] != job->data.used_states[state]) throw std::runtime_error("invalid exact fill used states");
                    const uint64_t peak = nodes * sizeof(Triangle) + vertices * sizeof(Vertex) +
                        uint64_t(job->mesh->its.indices.size()) * 26u + job->payload_bytes * 3u + (4u << 20);
                    if (peak <= job->allowed_bytes && nodes < uint64_t(INT_MAX) && vertices < uint64_t(INT_MAX)) {
                        // Drop the proof snapshot before admitting replacement
                        // geometry; the shared immutable owners remain alive.
                        auto replacement = make_isolated_geometry_selector(*job->selector);
                        job->selector = std::move(replacement);
                        reserve_isolated_geometry_storage(*job->selector, size_t(nodes), size_t(vertices));
                        job->selector->reset();
                        job->selector->deserialize(job->data, false);
                        job->exact = job->selector->serialize() == job->data;
                        job->reason = job->exact ? "topology_full_replace" : "full_exact_proof_failed";
                    } else job->reason = "full_prepare_host_budget";
                    job->full_prepare_us = PaintProfiling::timestamp_us() - full_started;
                }
            } catch (const std::bad_alloc&) { job->exact = false; job->reason = "worker_host_allocation"; }
              catch (...) { job->exact = false; job->reason = "invalid_input_or_worker_failure"; }
            if (job->cancelled.load(std::memory_order_relaxed)) {
                job->exact = false; job->reason = "cancelled";
            }
            if (job->state_only || !job->exact) job->selector.reset();
            if (!job->exact) job->plan = {};
            job->elapsed_us = PaintProfiling::timestamp_us() - started;
            job->accounted_bytes.store(job->state_only && job->exact ?
                job->payload_bytes + job->plan.owned_bytes() :
                job->exact ? job->allowed_bytes : job->payload_bytes, std::memory_order_relaxed);
            job->done.store(true, std::memory_order_release);
        });
        job->launched = true;
        detach_fill_worker(worker, job);
        PaintProfiling::log_info([&](auto& out) {
            out << "phase=gpu_paint_fill_exact_prepare async=1 result=pending stage=worker"
                << " selector_revision=" << revision << " topology_revision=" << topology
                << " snapshot_us=" << job->snapshot_us << " authority_mutated=0";
        });
        return pending(job);
    } catch (const std::exception&) {
        if (job) return fail(job, "snapshot_allocation_or_worker_start");
        return Status::Failed;
    }
}

void TriangleSelectorGUI::reap_gpu_fill_preparation() noexcept
{
    auto& retired = m_gpu_fill_retired_preparation;
    if (!retired || (retired->launched && !retired->done.load(std::memory_order_acquire))) return;
    // Finalization owns the graph, so cancellation must not destroy a still
    // valid CSR just because colors or hover selection changed. Read its
    // vectors only after the worker's release/acquire completion boundary.
    auto& graph = retired->graph;
    if (retired->retain_topology && m_gpu_fill_enabled && m_gpu_fill_graph.facets.empty() &&
        retired->topology_revision == fill_region_topology_revision() &&
        graph.topology_revision == retired->topology_revision &&
        graph.topology_owner && graph.validated_symmetric && !graph.facets.empty() &&
        graph.states.size() == graph.facets.size() && graph.offsets.size() == graph.facets.size() + 1u) {
        m_gpu_fill_graph = std::move(graph);
        m_gpu_fill_topology_revision = retired->topology_revision;
        m_gpu_fill_topology_angle = retired->angle;
        m_gpu_fill_topology_gap = false;
        m_gpu_fill_ready = false;
        m_gpu_fill_selection_revision = 0u;
        cancel_gpu_fill_contour_preparation();
        // Keep the graph's captured content revision: the next preparation
        // must refresh colors before it can compute or publish components.
    }
    retired.reset();
}

void TriangleSelectorGUI::cancel_gpu_fill_preparation() noexcept
{
    reap_gpu_fill_preparation();
    if (m_gpu_fill_preparation) {
        auto& job = m_gpu_fill_preparation;
        job->cancelled.store(true, std::memory_order_relaxed);
        // There is at most one retired worker. Admission waits for it before
        // starting another graph/finalization job. Completed jobs also pass
        // through reap so their valid private CSR can be retained.
        m_gpu_fill_retired_preparation = std::move(job);
        m_gpu_fill_attempt_revision = 0;
        m_gpu_fill_attempt_topology_revision = 0;
    }
    m_gpu_fill_compute.cancel_pending_compute();
    m_gpu_fill_preview_pending = false;
    reap_gpu_fill_preparation();
}

GpuPaintFillStepStatus TriangleSelectorGUI::prepare_gpu_fill_preview(float angle)
{
    using Status = GpuPaintFillStepStatus;
    m_gpu_fill_preview_pending = false;
    if (source_geometry_deferred()) return Status::Failed;
    // Reaching preview means the caller has proved the live selector exact.
    // A verified-cache shortcut may have superseded an older exact worker.
    cancel_gpu_fill_exact_snapshot();
    if (!m_gpu_fill_enabled || !std::isfinite(angle) || m_triangles.empty())
        return Status::Failed;
    if (!m_gpu_fill_compute.available()) {
        release_gpu_fill_resources();
        return Status::Failed;
    }
    const uint64_t revision = fill_region_revision();
    const uint64_t topology = fill_region_topology_revision();
    const auto matches = [&](const FillPreparation& job) {
        // Components depend on geometry, color and angle, not the mouse hit
        // or live selection flags. The empty-selection proof is checked at
        // publication separately, so ordinary cursor motion cannot restart it.
        return job.revision == revision && job.topology_revision == topology && job.angle == angle;
    };
    if (m_gpu_fill_preparation && !matches(*m_gpu_fill_preparation))
        cancel_gpu_fill_preparation();
    const auto pending = [&] {
        m_gpu_fill_preview_pending = true;
        return Status::Pending;
    };
    reap_gpu_fill_preparation();
    if (m_gpu_fill_retired_preparation) return pending();
    if (m_gpu_fill_retired_exact) {
        if (!m_gpu_fill_retired_exact->done.load(std::memory_order_acquire)) return pending();
        m_gpu_fill_retired_exact.reset();
    }
    const bool same_attempt = m_gpu_fill_attempt_revision == revision &&
        m_gpu_fill_attempt_topology_revision == topology && m_gpu_fill_angle == angle && !m_gpu_fill_gap;
    if (!m_gpu_fill_preparation && same_attempt)
        return m_gpu_fill_ready ? Status::Complete : Status::Failed;

    const int gui_frame = ImGui::GetCurrentContext() ? ImGui::GetFrameCount() : -1;
    // Tool prewarming and Moving can both reach this selector in one GUI
    // frame. They share one time slice and one short GPU dispatch burst.
    if (m_gpu_fill_preparation && gui_frame >= 0 &&
        m_gpu_fill_preparation->last_gui_frame == gui_frame) return pending();
    const uint64_t step_started = PaintProfiling::timestamp_us();
    const auto fail = [&](const char* reason) {
        if (m_gpu_fill_preparation) {
            auto& job = *m_gpu_fill_preparation;
            job.retain_topology = false;
            PaintProfiling::log_info([&](auto& out) {
                out << "phase=gpu_paint_fill_components result=cpu_fallback async=1"
                    << " reason=" << reason << " selector_revision=" << revision
                    << " topology_revision=" << topology << " topology_hit=" << int(job.topology_hit)
                    << " total_us=" << PaintProfiling::timestamp_us() - job.started_us
                    << " authority_mutated=0";
            });
        }
        cancel_gpu_fill_preparation();
        m_gpu_fill_compute.release_gpu_resources();
        m_gpu_fill_graph = {};
        m_gpu_fill_topology_revision = 0;
        m_gpu_fill_ready = false;
        cancel_gpu_fill_contour_preparation();
        m_gpu_fill_contour_cache.clear();
        // Do not retry a rejected key on every hover frame.
        m_gpu_fill_attempt_revision = revision;
        m_gpu_fill_attempt_topology_revision = topology;
        m_gpu_fill_angle = angle;
        m_gpu_fill_gap = false;
        return Status::Failed;
    };
    try {
        if (!m_gpu_fill_preparation) {
            auto job = std::make_shared<FillPreparation>();
            job->revision = revision; job->topology_revision = topology; job->angle = angle;
            job->started_us = step_started;
            job->last_gui_frame = gui_frame;
            job->retained_gpu_before = m_gpu_fill_compute.retained_gpu_bytes();
            m_gpu_fill_preparation = job;
            m_gpu_fill_attempt_revision = revision;
            m_gpu_fill_attempt_topology_revision = topology;
            m_gpu_fill_angle = angle; m_gpu_fill_gap = false;
            m_gpu_fill_ready = false;
            m_gpu_fill_selected_component = UINT32_MAX;
            m_gpu_fill_selection_revision = 0;
            // Keep clearing atomic: cancelling a partially cleared live set
            // would break the legacy tools' selected-leaf reuse shortcut.
            const uint64_t clear_started = PaintProfiling::timestamp_us();
            seed_fill_unselect_all_triangles();
            job->selection_clear_us = PaintProfiling::timestamp_us() - clear_started;
            job->selection_revision = seed_fill_selection_revision();
            std::vector<uint32_t>().swap(m_gpu_fill_labels);
            std::vector<uint32_t>().swap(m_gpu_fill_heads);
            std::vector<uint32_t>().swap(m_gpu_fill_next);
            cancel_gpu_fill_contour_preparation();
            m_gpu_fill_contour_cache.clear();
            std::vector<Vec2i32>().swap(m_gpu_fill_contour_scratch);
            job->topology_hit = m_gpu_fill_topology_revision == topology &&
                m_gpu_fill_topology_angle == angle && !m_gpu_fill_topology_gap &&
                m_gpu_fill_graph.topology_revision == topology &&
                m_gpu_fill_graph.validated_symmetric && m_gpu_fill_graph.topology_owner &&
                !m_gpu_fill_graph.facets.empty();
            if (!job->topology_hit) {
                m_gpu_fill_compute.release_gpu_resources();
                m_gpu_fill_graph = {};
                m_gpu_fill_topology_revision = 0;
            }
            const auto telemetry = gpu_paint_query_memory_budget(0).telemetry;
            job->host_limit = std::min<uint64_t>(uint64_t(1) << 30,
                gpu_paint_select_memory_budget(telemetry, gpu_fill_host_bytes()).host_limit_bytes);
            job->gpu_limit = std::min<uint64_t>(uint64_t(1) << 30,
                gpu_paint_select_memory_budget(telemetry,
                    m_gpu_fill_compute.retained_gpu_bytes()).gpu_limit_bytes);
            const uint64_t existing_bytes = gpu_fill_host_bytes();
            if (existing_bytes >= job->host_limit) return fail("async_host_budget");
            if (job->topology_hit) {
                const auto& graph = m_gpu_fill_graph;
                if (has_deferred_state() || source_geometry_deferred() ||
                    graph.states.size() != graph.facets.size() ||
                    graph.offsets.size() != graph.facets.size() + 1u ||
                    graph.offsets.front() != 0u || graph.offsets.back() != graph.neighbors.size() ||
                    !graph.areas.empty() || !graph.neighbor_states.empty())
                    return fail("topology_refresh_failed");
                job->stage = FillPreparation::Stage::RefreshValidate;
            } else {
                // The shared mesh and immutable neighbor/normal owners outlive
                // the GUI selector even when the tool closes during preparation.
                if (!m_gpu_fill_mesh_owner || m_gpu_fill_mesh_owner.get() != &m_mesh ||
                    has_deferred_state() || source_geometry_deferred())
                    return fail("async_snapshot_owner_unavailable");
                const uint64_t snapshot_bytes = uint64_t(m_triangles.size()) * sizeof(Triangle) +
                    uint64_t(m_vertices.size()) * sizeof(Vertex);
                if (snapshot_bytes >= job->host_limit - existing_bytes)
                    return fail("async_snapshot_budget");
                job->mesh = m_gpu_fill_mesh_owner;
                job->selector = std::make_unique<FillPreparation::Selector>(*job->mesh,
                    m_neighbors_owner, m_face_normals_owner, m_edge_limit, m_invalid_triangles,
                    revision, topology);
                job->selector->triangles().reserve(m_triangles.size());
                job->selector->vertices().reserve(m_vertices.size());
                const uint64_t allocated = owned_vector_bytes(job->selector->triangles()) +
                    owned_vector_bytes(job->selector->vertices());
                if (allocated >= job->host_limit - existing_bytes)
                    return fail("async_snapshot_capacity_budget");
                job->accounted_bytes.store(allocated, std::memory_order_relaxed);
                job->graph_budget = job->host_limit - existing_bytes - allocated;
            }
            PaintProfiling::log_info([&](auto& out) {
                out << "phase=gpu_paint_fill_prepare result=pending async=1"
                    << " stage=" << (job->topology_hit ? "state_refresh" : "snapshot")
                    << " selector_revision=" << revision << " topology_revision=" << topology
                    << " topology_hit=" << int(job->topology_hit)
                    << " snapshot_bytes=" << job->accounted_bytes.load(std::memory_order_relaxed)
                    << " selection_clear_us=" << job->selection_clear_us
                    << " host_byte_budget=" << job->host_limit << " byte_budget=" << job->gpu_limit;
            });
        }
        auto job = m_gpu_fill_preparation;
        job->last_gui_frame = gui_frame;
        const auto finish_step = [&] {
            if (gpu_fill_host_bytes() > job->host_limit) return fail("async_host_capacity_budget");
            const uint64_t elapsed = PaintProfiling::timestamp_us() - step_started;
            job->active_us += elapsed; job->max_step_us = std::max(job->max_step_us, elapsed); ++job->steps;
            return pending();
        };
        const auto time_left = [&] {
            const uint64_t elapsed = PaintProfiling::timestamp_us() - step_started;
            return elapsed < fill_gui_step_budget_us ? fill_gui_step_budget_us - elapsed : 0u;
        };
        if (job->steps != 0u && job->steps % 16u == 0u) {
            const auto telemetry = gpu_paint_query_memory_budget(0).telemetry;
            const uint64_t host_limit = std::min<uint64_t>(uint64_t(1) << 30,
                gpu_paint_select_memory_budget(telemetry, gpu_fill_host_bytes()).host_limit_bytes);
            const uint64_t gpu_limit = std::min<uint64_t>(uint64_t(1) << 30,
                gpu_paint_select_memory_budget(telemetry, m_gpu_fill_compute.retained_gpu_bytes()).gpu_limit_bytes);
            if (host_limit < job->host_limit || gpu_limit < job->gpu_limit)
                return fail("async_memory_pressure");
        }
        // Multiple small operations may fit in one GUI slice. Do not turn each
        // 8 MiB copy into a separate scheduled frame.
        for (;;) {
            if (time_left() == 0u) return finish_step();
            if (job->stage == FillPreparation::Stage::RefreshValidate ||
                job->stage == FillPreparation::Stage::RefreshStates) {
                const uint64_t refresh_started = PaintProfiling::timestamp_us();
                auto& graph = m_gpu_fill_graph;
                const bool validating = job->stage == FillPreparation::Stage::RefreshValidate;
                while (job->refresh_node < graph.facets.size()) {
                    const size_t i = job->refresh_node++;
                    const int facet = graph.facets[i];
                    if (validating) {
                        if (facet < 0 || size_t(facet) >= m_triangles.size() ||
                            (i != 0u && graph.facets[i - 1u] >= facet) ||
                            !m_triangles[facet].valid() || m_triangles[facet].is_split() ||
                            graph.offsets[i] > graph.offsets[i + 1u] ||
                            graph.offsets[i + 1u] > graph.neighbors.size())
                            return fail("topology_refresh_failed");
                        for (uint32_t e = graph.offsets[i]; e < graph.offsets[i + 1u]; ++e)
                            if (graph.neighbors[e] >= graph.facets.size())
                                return fail("topology_refresh_failed");
                    } else {
                        // The graph stays unready with its previous content revision
                        // until all slices finish; callers cannot consume this prefix.
                        graph.states[i] = uint32_t(m_triangles[facet].get_state());
                    }
                    if ((job->refresh_node & 4095u) == 0u && time_left() == 0u) break;
                }
                job->refresh_us += PaintProfiling::timestamp_us() - refresh_started;
                if (job->refresh_node == graph.facets.size()) {
                    job->refresh_node = 0;
                    if (validating) job->stage = FillPreparation::Stage::RefreshStates;
                    else {
                        graph.revision = revision;
                        job->stage = FillPreparation::Stage::Gpu;
                        PaintProfiling::log_info([&](auto& out) {
                            out << "phase=gpu_paint_fill_prepare result=pending async=1 stage=gpu"
                                << " selector_revision=" << revision << " topology_revision=" << topology
                                << " topology_hit=1 state_refresh_us=" << job->refresh_us;
                        });
                    }
                }
                continue;
            }
            if (job->stage == FillPreparation::Stage::Snapshot) {
                const uint64_t capture_started = PaintProfiling::timestamp_us();
                auto& triangles = job->selector->triangles();
                auto& vertices = job->selector->vertices();
                if (triangles.size() < m_triangles.size()) {
                    const size_t end = std::min(m_triangles.size(), triangles.size() +
                        size_t(snapshot_step_bytes / sizeof(Triangle)));
                    triangles.insert(triangles.end(), m_triangles.begin() + triangles.size(), m_triangles.begin() + end);
                } else if (vertices.size() < m_vertices.size()) {
                    const size_t end = std::min(m_vertices.size(), vertices.size() +
                        size_t(snapshot_step_bytes / sizeof(Vertex)));
                    vertices.insert(vertices.end(), m_vertices.begin() + vertices.size(), m_vertices.begin() + end);
                }
                job->snapshot_us += PaintProfiling::timestamp_us() - capture_started;
                if (triangles.size() == m_triangles.size() && vertices.size() == m_vertices.size()) {
                    job->stage = FillPreparation::Stage::Graph;
                    // No GUI access to selector/graph until done acquire succeeds.
                    job->accounted_bytes.fetch_add(job->graph_budget, std::memory_order_relaxed);
                    std::thread worker([job] {
                        gpu_paint_lower_optional_thread_priority();
                        const uint64_t started = PaintProfiling::timestamp_us();
                        try {
                            if (!job->cancelled.load(std::memory_order_relaxed))
                                job->graph_ok = job->selector->build_fill_region_graph(
                                    job->angle, false, job->graph_budget, job->graph, true);
                        } catch (...) { job->graph_ok = false; }
                        job->graph_us = PaintProfiling::timestamp_us() - started;
                        job->selector.reset();
                        // Cancellation only revokes publication. Keep any
                        // completed qualified CSR until the owner reaps it;
                        // a color change can reuse the same leaf topology.
                        job->accounted_bytes.store(owned_graph_bytes(job->graph), std::memory_order_relaxed);
                        job->done.store(true, std::memory_order_release);
                    });
                    job->launched = true;
                    detach_fill_worker(worker, job);
                    PaintProfiling::log_info([&](auto& out) {
                        out << "phase=gpu_paint_fill_prepare result=pending async=1 stage=graph"
                            << " selector_revision=" << revision << " topology_revision=" << topology
                            << " snapshot_us=" << job->snapshot_us;
                    });
                }
                if (job->stage == FillPreparation::Stage::Graph) return finish_step();
                continue;
            }
            if (job->stage == FillPreparation::Stage::Graph) {
                if (!job->done.load(std::memory_order_acquire)) return finish_step();
                if (!job->graph_ok) return fail("async_graph_budget_or_topology");
                m_gpu_fill_graph = std::move(job->graph);
                job->accounted_bytes.store(0, std::memory_order_relaxed);
                m_gpu_fill_topology_revision = topology;
                m_gpu_fill_topology_angle = angle;
                m_gpu_fill_topology_gap = false;
                job->stage = FillPreparation::Stage::Gpu;
                PaintProfiling::log_info([&](auto& out) {
                    out << "phase=gpu_paint_fill_prepare result=pending async=1 stage=gpu"
                        << " selector_revision=" << revision << " graph_us=" << job->graph_us
                        << " leaf_nodes=" << m_gpu_fill_graph.facets.size();
                });
            }
            if (job->stage == FillPreparation::Stage::Finalize) {
                if (!job->done.load(std::memory_order_acquire)) return finish_step();
                if (!job->finalize_ok || !job->finalize_report.labels_validated)
                    return fail(job->finalize_report.reason);
                break;
            }
            const uint64_t nodes = m_gpu_fill_graph.facets.size();
            const uint64_t graph_bytes = owned_graph_bytes(m_gpu_fill_graph);
            const uint64_t contour_bytes = owned_vector_bytes(m_gpu_fill_contour_stamps);
            if (graph_bytes > job->host_limit || contour_bytes > job->host_limit - graph_bytes ||
                nodes * 3u * sizeof(uint32_t) > job->host_limit - graph_bytes - contour_bytes)
                return fail("async_component_index_budget");
            if (job->stage == FillPreparation::Stage::Gpu) {
                // This dedicated API only completes GPU readback. Its output
                // remains private and cannot qualify a hover/edit selection.
                const auto status = m_gpu_fill_compute.compute_async_readback_step(m_gpu_fill_graph,
                    job->gpu_limit, job->labels, job->report, snapshot_step_bytes,
                    std::max<uint64_t>(1u, time_left()));
                if (status == Status::Failed) return fail(job->report.reason);
                if (status == Status::Pending) return finish_step();
                if (!job->report.readback_complete || job->report.labels_validated ||
                    job->labels.size() != nodes) return fail("async_readback_contract");
                const uint64_t label_bytes = owned_vector_bytes(job->labels);
                job->accounted_bytes.store(label_bytes, std::memory_order_relaxed);
                const uint64_t retained = gpu_fill_host_bytes();
                if (retained > job->host_limit ||
                    nodes * 2u * sizeof(uint32_t) > job->host_limit - retained)
                    return fail("async_component_index_budget");
                job->index_budget = job->host_limit - retained;
                // Move ownership, not the CSR contents. No GUI consumer sees
                // this graph while the worker validates labels and builds the
                // component chains; ready remains false until atomic publish.
                job->graph = std::move(m_gpu_fill_graph);
                job->accounted_bytes.store(graph_bytes + label_bytes + job->index_budget,
                    std::memory_order_relaxed);
                job->stage = FillPreparation::Stage::Finalize;
                // The earlier graph worker may have left done=true. Reset it
                // before starting the second worker, and do not mark launched
                // until thread construction succeeds (including on warm jobs).
                job->launched = false;
                job->done.store(false, std::memory_order_relaxed);
                std::thread worker([job] {
                    gpu_paint_lower_optional_thread_priority();
                    const uint64_t started = PaintProfiling::timestamp_us();
                    try {
                        job->finalize_ok = gpu_paint_validate_fill_labels_and_build_index(
                            job->graph, job->labels, job->index_budget, job->heads, job->next,
                            job->finalize_report, &job->cancelled);
                    } catch (...) {
                        job->finalize_ok = false;
                        job->finalize_report.reason = "async_label_index_worker_failure";
                    }
                    job->finalize_us = PaintProfiling::timestamp_us() - started;
                    if (job->cancelled.load(std::memory_order_relaxed)) {
                        job->finalize_ok = false;
                        job->finalize_report.reason = "cancelled";
                        std::vector<uint32_t>().swap(job->labels);
                        std::vector<uint32_t>().swap(job->heads);
                        std::vector<uint32_t>().swap(job->next);
                        // Keep the qualified CSR until the owner reaps this
                        // task. A pure color change may still reuse topology.
                    }
                    job->accounted_bytes.store(owned_graph_bytes(job->graph) +
                        owned_vector_bytes(job->labels) + owned_vector_bytes(job->heads) +
                        owned_vector_bytes(job->next), std::memory_order_relaxed);
                    job->done.store(true, std::memory_order_release);
                });
                job->launched = true;
                detach_fill_worker(worker, job);
                PaintProfiling::log_info([&](auto& out) {
                    out << "phase=gpu_paint_fill_prepare result=pending async=1 stage=label_index_worker"
                        << " selector_revision=" << revision << " topology_revision=" << topology
                        << " leaf_nodes=" << nodes << " graph_moved=1"
                        << " readback_complete=1 labels_validated=0"
                        << " index_byte_budget=" << job->index_budget;
                });
                return finish_step();
            }
            return fail("async_prepare_stage_invalid");
        }

        // Publish the graph and all derived arrays together, only after the
        // CPU worker completed every validation and the live key still agrees.
        if (!matches(*job) || job->graph.revision != revision ||
            job->graph.topology_revision != topology || !job->graph.topology_owner ||
            !job->graph.validated_symmetric || job->heads.size() != job->labels.size() ||
            job->next.size() != job->labels.size() || job->labels.size() != job->graph.facets.size())
            return fail("async_finalize_key_or_shape_changed");
        if (gpu_fill_host_bytes() > job->host_limit) return fail("async_host_capacity_budget");
        const uint64_t nodes = job->graph.facets.size();
        m_gpu_fill_graph = std::move(job->graph);
        m_gpu_fill_topology_revision = topology;
        m_gpu_fill_topology_angle = angle;
        m_gpu_fill_topology_gap = false;
        m_gpu_fill_labels = std::move(job->labels);
        m_gpu_fill_heads = std::move(job->heads);
        m_gpu_fill_next = std::move(job->next);
        job->accounted_bytes.store(0, std::memory_order_relaxed);
        m_gpu_fill_ready = true;
        // A CPU tool may change selection while this seed-independent task
        // runs. Reuse the initial empty set only if its generation still agrees;
        // otherwise the next selection follows the ordinary exact clear path.
        m_gpu_fill_selected_component = UINT32_MAX;
        m_gpu_fill_selection_revision = job->selection_revision == seed_fill_selection_revision() ?
            job->selection_revision : 0u;
        const uint64_t final_step_us = PaintProfiling::timestamp_us() - step_started;
        job->active_us += final_step_us;
        job->max_step_us = std::max(job->max_step_us, final_step_us); ++job->steps;
        PaintProfiling::log_info([&](auto& out) {
            const auto& report = job->report;
            out << "phase=gpu_paint_fill_components tool=bucket_fill result=ready async=1 reason=complete"
                << " selector_revision=" << revision << " topology_revision=" << topology
                << " topology_hit=" << int(job->topology_hit)
                << " topology_gpu_reused=" << int(report.topology_gpu_reused)
                << " leaf_nodes=" << nodes << " source_facets=" << m_orig_size_indices
                << " uploaded_bytes=" << report.uploaded_bytes
                << " retained_gpu_bytes_before=" << job->retained_gpu_before
                << " retained_gpu_bytes=" << report.retained_gpu_bytes << " rounds=" << report.rounds
                << " retained_bytes=" << gpu_fill_host_bytes()
                << " byte_budget=" << job->gpu_limit << " host_byte_budget=" << job->host_limit
                << " snapshot_us=" << job->snapshot_us << " graph_us=" << job->graph_us
                << " selection_clear_us=" << job->selection_clear_us
                << " state_refresh_us=" << job->refresh_us << " component_index_us=0"
                << " cpu_finalize_async=1 labels_validated=1"
                << " worker_validation_index_us=" << job->finalize_report.validation_index_us
                << " worker_finalize_us=" << job->finalize_us
                << " worker_index_bytes=" << job->finalize_report.retained_host_bytes
                << " worker_validated_nodes=" << job->finalize_report.nodes_validated
                << " worker_validated_edges=" << job->finalize_report.edges_validated
                << " cpu_validation_us=" << report.cpu_validation_us
                << " ssbo_upload_us=" << report.ssbo_upload_us << " dispatch_us=" << report.dispatch_us
                << " status_clear_us=" << report.status_clear_us
                << " status_clear_calls=" << report.status_clear_calls
                << " status_readback_us=" << report.status_readback_us
                << " label_readback_us=" << report.label_readback_us
                << " label_validation_us=" << report.label_validation_us
                << " async_steps=" << job->steps << " gpu_async_steps=" << report.async_steps
                << " gpu_micro_steps=" << report.micro_steps
                << " upload_calls=" << report.upload_calls << " readback_calls=" << report.readback_calls
                << " readback_bytes=" << report.readback_bytes << " dispatch_calls=" << report.dispatch_calls
                << " dispatch_yield_steps=" << report.dispatch_yield_steps
                << " fence_submissions=" << report.fence_submissions
                << " fence_pending_steps=" << report.fence_pending_steps
                << " fence_polls=" << report.fence_polls << " fence_wait_us=" << report.fence_wait_us
                << " gui_active_us=" << job->active_us << " max_gui_step_us=" << job->max_step_us
                << " total_us=" << PaintProfiling::timestamp_us() - job->started_us
                << " authority_mutated=0";
        });
        m_gpu_fill_preparation.reset();
        return Status::Complete;
    } catch (const std::exception&) {
        return fail("async_host_allocation_or_worker_start");
    }
}
} // namespace Slic3r::GUI
