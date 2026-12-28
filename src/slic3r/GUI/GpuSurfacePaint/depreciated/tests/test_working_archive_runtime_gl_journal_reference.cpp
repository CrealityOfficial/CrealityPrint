// Uses the production runtime and work shader in the hidden GL test context.
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchyWorkingRuntime.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/SparseHierarchyStoreBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/PersistentHierarchyJournal.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Operations/HeightRange.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/StrokePipeline.hpp"
#include "libslic3r/SurfacePaint/PaintBVH.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace {
using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
void require(bool okay, const char* why) { if (!okay) throw std::runtime_error(why); }
void check_status(Status status, const char* phase)
{
    if (status != Status::Success && status != Status::Pending && status != Status::Paused &&
        status != Status::Busy && status != Status::NoCandidate)
        throw std::runtime_error(std::string(phase) + ": runtime status=" + std::to_string(unsigned(status)));
}
struct Fixture {
    GLuint buffers[4]{}, textures[3]{};
    GpuPaintPersistentHierarchyWorkingRuntime runtime;
    GpuPaintPersistentHierarchyGlView source;
    explicit Fixture(uint32_t facets, uint32_t default_state = 0)
    {
        // The production implicit-default source needs only one uniform root.
        // Large facet_count exercises directory sizing, not a synthetic mesh.
        GpuPaintPersistentHierarchyGpuHeader header;
        header.root_count = facets; header.page_capacity = 1;
        header.allocator_epoch_lo = header.working_revision_lo = 1;
        header.logical_hash_lo = header.wire_hash_lo = 1;
        header.publication_state = uint32_t(GpuPaintPersistentHierarchyPublicationState::Ready);
        header.free_base = 0; header.free_count = 1;
        const uint32_t root[4]{default_state, 1, UINT32_MAX, 0};
        const uint32_t children[16]{};
        const uint32_t slot[4]{};
        const void* data[]{&header, root, children, slot};
        const GLsizeiptr sizes[]{sizeof(header), sizeof(root), sizeof(children), sizeof(slot)};
        glGenBuffers(4, buffers); glGenTextures(3, textures);
        for (unsigned i = 0; i < 4; ++i) {
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[i]);
            glBufferData(GL_SHADER_STORAGE_BUFFER, sizes[i], data[i], GL_STATIC_DRAW);
            source.resident_bytes += sizes[i];
            if (i) { glBindTexture(GL_TEXTURE_BUFFER, textures[i - 1]); glTexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, buffers[i]); }
        }
        source.header_ssbo = buffers[0]; source.root_ssbo = buffers[1];
        source.child_block_ssbo = buffers[2]; source.pool_slot_ssbo = buffers[3];
        source.root_tbo = textures[0]; source.child_block_tbo = textures[1]; source.pool_slot_tbo = textures[2];
        source.root_count = facets; source.page_capacity = 1;
        source.allocator_epoch = source.working_revision = source.logical_hash = source.wire_hash = 1;
        source.owner_resident_bytes = source.resident_bytes;
        source.resident = source.publication_verified = source.implicit_default_roots = true;
        require(glGetError() == GL_NO_ERROR, "source allocation");
    }
    ~Fixture()
    {
        gpu_paint_persistent_hierarchy_working_release(runtime);
        require(runtime.completion_receipt_ssbo == 0u && runtime.completion_receipt_header_ssbo == 0u &&
            runtime.completion_receipt_journal_control_ssbo == 0u && runtime.completion_receipt_stroke_id == 0u,
            "runtime release must retire completion storage and its source identity");
        glDeleteTextures(3, textures); glDeleteBuffers(4, buffers);
    }
};
void run(GLuint program, uint32_t facets, uint32_t batch, size_t node_budget = 0,
    bool private_next = false, bool append_during_checkpoint = false,
    bool inject_relocated_journal_overflow = false, bool region_cells = false,
    bool deferred_journal_prewarm = false)
{
    Fixture f(facets);
    auto& runtime = f.runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(facets, true);
    if (deferred_journal_prewarm) {
        auto prewarm = options;
        prewarm.defer_journal_allocation = true;
        require(gpu_paint_persistent_hierarchy_working_prewarm(runtime, facets,
            prewarm, report, f.source.owner_resident_bytes) == Status::Success,
            "deferred Journal prewarm before the first legacy stroke");
        for (const auto* set : {&runtime.ready, &runtime.candidate})
            require(set->cow_override_ssbo != 0u && set->journal_ssbo == 0u &&
                set->journal_control_ssbo == 0u && set->dispatch_evidence_ssbo == 0u &&
                set->journal_capacity == 0u && set->dispatch_evidence_word_capacity == 0u,
                "deferred prewarm must keep COW storage without Journal/index allocation");
        require(report.journal_record_bytes == 0u && report.journal_control_bytes == 0u &&
            report.journal_index_bytes == 0u && report.page_dirty_bitmap_bytes == 0u,
            "deferred evidence must not be charged as allocated storage");
    }
    require(gpu_paint_persistent_hierarchy_working_begin(runtime, f.source, 1, 1, 1, 7, report) == Status::Success, "begin");
    GpuPaintSparseHierarchyStoreOwner owner;
    if (node_budget != 0 || private_next) {
        const size_t limit = node_budget != 0 ? node_budget : 1000000;
        SurfacePaintRevision revision;
        revision.mesh_revision = revision.domain_revision = revision.commit_revision = 1;
        revision.stroke_id = 0;
        SurfacePaintSparseStructuralStore store;
        require(SurfacePaintSparseStructuralStore::build(revision, limit,
            SurfacePaintSparseHierarchy{}, store) == SurfacePaintSparseStructuralStoreStatus::Applied,
            "budget test Store initialization");
        owner.store = std::move(store);
        owner.initialized = true; owner.facet_count = facets; owner.last_stroke_id = 0;
        revision.stroke_id = 7;
        require(gpu_paint_persistent_hierarchy_working_begin_private_next_store(runtime,
            owner.store.hierarchy_shared(), revision, facets, limit, owner), "budget worker begin");
    }
    options.archive_checkpoint_pages = 1;
    options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = batch;
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    uint32_t segments = 64;
    uint64_t update_serial = 1;
    bool appended_while_busy = false, recovered_without_input = false;
    GpuPaintPersistentHierarchyWorkingSegment tail_segment;
    GpuPaintRegionEdit expected_region;
    for (uint32_t i = 0; i < segments; ++i) {
        GpuPaintPersistentHierarchyWorkingSegment segment;
        segment.operation = GpuPaintWorkingOperation::HeightRange;
        auto& fp = segment.fixed_point;
        fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 3;
        fp.max_lod = 6; fp.coordinate_error_q = 8; fp.inside_proof_enabled = 1;
        segment.coverage.coverage_radius_q = 400;
        fp.inside_radius_q = 392; fp.outside_radius_q = 408; fp.precision_edge_limit_q = 128;
        GpuPaintSparseFixedPointRootGpuRecord root;
        // High source IDs must survive compact local journal indexing and
        // checkpoint root reordering; low IDs could mask a dense-index bug.
        root.facet_id = facets - 16u + (i * 7u) % 16u;
        root.az = root.cz = -2048 + int32_t(i / 16) * 768;
        root.bz = 2048 + int32_t(i / 16) * 768;
        segment.roots.push_back(root);
        if (region_cells) {
            SurfacePaintCellKey key;
            require(surface_paint_child_cell_key(surface_paint_root_cell_key(root.facet_id),
                SurfacePaintChild(i / 16u), key), "region first child");
            require(surface_paint_child_cell_key(key, SurfacePaintChild::Corner0, key), "region second child");
            const uint32_t states[]{2u, 3u, 64u, 0u};
            GpuPaintRegionEdit edit; edit.cells.push_back({key, states[i / 16u]});
            expected_region.cells.push_back(edit.cells.front());
            std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
            require(gpu_paint_build_region_segments(edit, facets, batches, 1u) && batches.size() == 1u, "region batch input");
            segment = std::move(batches.front());
        }
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 2, facets, wire, append, wire_report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success, "build height wire");
        if (i == 0u) tail_segment = segment;
    }
    // A new facet makes the retained tail observable in the exact output.
    tail_segment.roots.front().facet_id = facets - 17u;
    uint32_t checkpoints = 0, compactions = 0;
    bool archive_journal_copy_observed = false;
    bool deferred_parent = false;
    bool overflow_injected = false, overflow_retry_observed = false;
    uint32_t injected_compactions = 0, injected_ready_prefix = 0;
    uint64_t injected_publication = 0;
    auto compact = [&](bool expect_deferred) {
        const auto remove = runtime.ready.applied_segment_count - 1;
        GpuPaintPersistentHierarchyWorkingWire suffix;
        GpuPaintPersistentHierarchyWorkingWireAppendState suffix_append;
        require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(wire, append, remove, facets,
            suffix, suffix_append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success, "compact wire");
        const auto old_base = runtime.wire_base_segment_count;
        const auto old_applied = runtime.ready.applied_segment_count;
        const auto status = gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(runtime, wire, suffix,
            remove, wire_report.compacted_root_record_count, update_serial, report);
        if (expect_deferred) {
            require(status == Status::Paused && report.cow_checkpoint_requested &&
                runtime.wire_base_segment_count == old_base && runtime.ready.applied_segment_count == old_applied,
                "compaction overtaking parent must defer without changing wire epoch");
            deferred_parent = true;
        } else {
            require(status == Status::Success, "rebase archived prefix");
            wire = std::move(suffix); append = std::move(suffix_append); ++compactions;
            require(runtime.wire_base_segment_count == old_base + remove, "wire base must advance exactly");
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    const auto stopped_for_budget = [&](Status status) {
        if (status != Status::AdmissionRejected || node_budget == 0)
            return false;
        require(report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::HostNodeBudget &&
            report.host_required_nodes > node_budget && report.host_node_budget == node_budget,
            "host exhaustion must retain its own reason and quota");
        require(runtime.wire_base_segment_count + runtime.ready.applied_segment_count < segments,
            "host exhaustion was detected only after finishing the stroke");
        require(owner.store.hierarchy_shared()->explicit_node_count() == 0,
            "failed preparation changed live Store");
        require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, update_serial, options, report) ==
            Status::AdmissionRejected, "failed worker must not disappear into a full replay retry");
        std::cout << "Host node budget=" << node_budget << " stopped before final segment; authority unchanged\n";
        return true;
    };
    for (;;) {
        require(std::chrono::steady_clock::now() < deadline, "archive runtime timed out");
        const auto polled = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
        if (stopped_for_budget(polled)) return;
        check_status(polled, "poll");
        if (overflow_injected && !overflow_retry_observed && polled != Status::Pending) {
            require(polled == Status::Paused &&
                (report.cow_checkpoint_requested || report.journal_capacity_growth_requested) &&
                !runtime.append_rebase_relocation_in_flight &&
                !runtime.candidate.publication_verified &&
                runtime.ready.applied_segment_count == injected_ready_prefix &&
                runtime.publication_serial == injected_publication,
                "journal capacity retry must retire relocation without publishing rejected work");
            overflow_retry_observed = true;
        }
        if (report.cow_checkpoint_published) {
            ++checkpoints;
            if (appended_while_busy && !recovered_without_input) {
                // PID 34164: the checkpoint publishes the old input identity.
                // Rebase must reject the unregistered tail, without changing
                // READY. The checkpoint event then disappears on NoCandidate.
                const auto old_base = runtime.wire_base_segment_count;
                const auto old_applied = runtime.ready.applied_segment_count;
                const auto remove = old_applied - 1u;
                GpuPaintPersistentHierarchyWorkingWire suffix;
                GpuPaintPersistentHierarchyWorkingWireAppendState suffix_append;
                require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(wire, append,
                    remove, facets, suffix, suffix_append, wire_report) ==
                    GpuPaintPersistentHierarchyWorkingStatus::Success, "retained tail suffix");
                require(gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(runtime, wire,
                    suffix, remove, wire_report.compacted_root_record_count, update_serial, report) ==
                    Status::InvalidArgument && runtime.wire_base_segment_count == old_base &&
                    runtime.ready.applied_segment_count == old_applied,
                    "unregistered tail bypassed checkpoint identity gate");
                for (unsigned retry = 0; retry < 2; ++retry) {
                    require(gpu_paint_persistent_hierarchy_working_poll(runtime, report) ==
                        Status::NoCandidate && !report.cow_checkpoint_published,
                        "checkpoint publication must not be required again for retry");
                    require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                        update_serial, options, report) == Status::Paused &&
                        report.checkpoint_wire_compaction_required &&
                        report.applied_segment_count == old_applied &&
                        runtime.latest_requested_update_serial == update_serial &&
                        !runtime.candidate.dispatch_pending,
                        "registered retained tail must request post-dispatch compaction");
                }
                recovered_without_input = true;
            }
            compact(false);
            // After the first rebase, let READY overtake its archived parent.
            options.archive_checkpoint_pages = checkpoints == 1 ? UINT32_MAX : 1;
        } else if (checkpoints == 1 && !deferred_parent && runtime.ready.applied_segment_count > 1 &&
                   !runtime.candidate.dispatch_pending && !runtime.candidate.work_continuation_pending) {
            compact(true);
        }
        if (runtime.ready.publication_verified && !runtime.ready.continuation_pending &&
            runtime.ready.applied_segment_count == wire.segments.size() && !runtime.candidate.dispatch_pending)
            break;
        const auto dispatched = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, update_serial, options, report);
        if (stopped_for_budget(dispatched)) return;
        check_status(dispatched, "dispatch");
        if (report.journal_checkpoint_readback_pending) {
            archive_journal_copy_observed = true;
            const auto publication = runtime.publication_serial;
            GpuPaintPersistentHierarchyWorkingRuntimeReport pending_report;
            require(dispatched == Status::Paused && report.continuation_pending &&
                report.previous_ready_preserved && runtime.ready.publication_verified &&
                gpu_paint_persistent_hierarchy_working_poll(runtime, pending_report) == Status::Paused &&
                pending_report.journal_checkpoint_readback_pending &&
                runtime.publication_serial == publication,
                "archive Journal transfer must retain READY and yield until all source tails arrive");
        }
        if (inject_relocated_journal_overflow && !overflow_injected && deferred_parent &&
            runtime.append_rebase_relocation_in_flight && runtime.candidate.dispatch_pending) {
            // Inject the PID 15004 receipt after real shader relocation, without
            // depending on a large model to exhaust a specific journal bucket.
            // The candidate is rejected; exact final Store/undo/redo checks below
            // still require the suffix to be replayed and committed correctly.
            struct Receipt {
                GpuPaintPersistentHierarchyGpuHeader header;
                GpuPaintPersistentHierarchyWorkingControlGpuRecord control;
                GpuPaintPersistentHierarchyJournalControlGpuRecord journal_control;
            } receipt;
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, runtime.completion_receipt_ssbo);
            GLint receipt_bytes = 0;
            glGetBufferParameteriv(GL_SHADER_STORAGE_BUFFER, GL_BUFFER_SIZE, &receipt_bytes);
            require(receipt_bytes == sizeof(receipt), "completion receipt injection layout");
            glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(receipt), &receipt);
            require(receipt.control.error_flags == 0u && receipt.control.overflow_flags == 0u &&
                receipt.journal_control.overflow == 0u, "injection requires completed valid relocation");
            receipt.control.error_flags = kGpuPaintPersistentHierarchyWorkingErrorJournal;
            receipt.journal_control.count = runtime.candidate.journal_capacity + 1u;
            receipt.journal_control.overflow = 1u;
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(receipt), &receipt);
            glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
            glDeleteSync(runtime.candidate.completion_fence);
            runtime.candidate.completion_fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            require(runtime.candidate.completion_fence && glGetError() == GL_NO_ERROR,
                "journal overflow receipt injection");
            overflow_injected = true;
            injected_compactions = compactions;
            injected_ready_prefix = runtime.ready.applied_segment_count;
            injected_publication = runtime.publication_serial;
        }
        if (append_during_checkpoint && !appended_while_busy && report.cow_checkpoint_requested) {
            require(gpu_paint_append_persistent_hierarchy_working_wire(tail_segment, 2, facets,
                wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                "append input during archive checkpoint");
            ++update_serial;
            ++segments;
            require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                update_serial, options, report) == Status::Busy &&
                runtime.latest_requested_update_serial == update_serial - 1u,
                "archive Busy must retain the new input on the host");
            appended_while_busy = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    require(!inject_relocated_journal_overflow || (overflow_injected && overflow_retry_observed &&
        compactions > injected_compactions && !runtime.append_rebase_relocation_in_flight),
        "relocated journal overflow must resume compaction and finish the complete suffix");
    require(!append_during_checkpoint || (appended_while_busy && recovered_without_input),
        "retained-tail checkpoint recovery coverage missing");
    require(node_budget == 0, "budget failure regression failed to exceed quota");
    require(checkpoints >= 2 && compactions == checkpoints && deferred_parent, "checkpoint continuation coverage missing");
    require(archive_journal_copy_observed, "archive checkpoint must prepare its Journal before sealing blocks");
    require(runtime.wire_base_segment_count + runtime.ready.applied_segment_count == segments, "lost or replayed prefix");
    require(gpu_paint_persistent_hierarchy_working_view(runtime).publication_verified, "final READY view missing");
    GpuPaintPersistentHierarchyWorkingJournalReadback journal;
    auto readback_status = gpu_paint_persistent_hierarchy_working_readback_latest_journal(runtime, journal, report);
    while (readback_status == Status::Pending) {
        require(std::chrono::steady_clock::now() < deadline, "private-next finalize timed out");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        readback_status = gpu_paint_persistent_hierarchy_working_readback_latest_journal(runtime, journal, report);
    }
    check_status(readback_status, "final journal readback");
    require(readback_status == Status::Success, "final journal readback must include archived prefixes");
    require(journal.update_serial == update_serial, "final journal lost the retained tail identity");
    require(!journal.records.empty() || journal.store_raw_record_count > 0, "final journal lost paint");
    if (private_next) {
        require(journal.private_next_store_ready && journal.records.empty(), "consumed prefixes did not reach private-next receipt");
        SurfacePaintHierarchySnapshot baseline, result;
        SurfacePaintSparseStructuralIdentity baseline_identity, result_identity;
        std::shared_ptr<const SurfacePaintSparseHierarchy> hierarchy;
        std::vector<SurfacePaintCellKey> touched, physical;
        GpuPaintPersistentHierarchyPrivateNextStoreReport receipt;
        GpuPaintSparseHierarchyStoreCandidate candidate;
        GpuPaintSparseHierarchyStorePrepareReport preparation;
        require(gpu_paint_persistent_hierarchy_working_take_private_next_store(runtime, journal,
            baseline, baseline_identity, result, result_identity, hierarchy, touched, physical,
            receipt, candidate, preparation), "take consumed-checkpoint final value");
        require(receipt.applied_record_count == journal.store_raw_record_count &&
            receipt.applied_block_count > 1 && hierarchy && hierarchy->explicit_node_count() > 0,
            "private-next final value omitted archived records");
        require(owner.store.hierarchy_shared()->explicit_node_count() == 0,
            "private preparation mutated live Store");
        require(candidate.ready && preparation.status == GpuPaintSparseHierarchyStoreBridgeStatus::Prepared,
            "consumed checkpoints did not prepare atomic publication");
        require(gpu_paint_publish_sparse_hierarchy_store_candidate(owner, candidate, 2) ==
            GpuPaintSparseHierarchyStoreBridgeStatus::Published, "publish consumed checkpoint result");
        require(owner.store.identity() == result_identity && owner.store.undo_depth() == 1, "published identity/history mismatch");
        if (region_cells) {
            for (const auto& cell : expected_region.cells) {
                SurfacePaintState state;
                require(owner.store.hierarchy().resolve_visible_state(cell.key, state) && uint32_t(state) == cell.target,
                    "multi-color region journal changed or lost a logical cell");
            }
            SurfacePaintState untouched;
            require(owner.store.hierarchy().resolve_visible_state(surface_paint_root_cell_key(0), untouched) &&
                untouched == SurfacePaintState::Unpainted, "region edit leaked outside selected facets");
        }
        if (append_during_checkpoint) {
            const auto tail_key = surface_paint_root_cell_key(facets - 17u);
            require(std::any_of(result.nodes.begin(), result.nodes.end(), [&](const auto& node) {
                return node.key == tail_key;
            }), "checkpoint recovery dropped the new facet from canonical Store");
        }
        require(gpu_paint_persistent_hierarchy_working_qualify_latest(runtime, update_serial, result_identity,
            journal.private_next_store_transaction_hash), "qualify consumed checkpoint render identity");
        require(gpu_paint_persistent_hierarchy_working_commit_journal_transaction(runtime, journal,
            journal.private_next_store_transaction_hash, 2), "acknowledge consumed checkpoint transaction");
        const auto view_before = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        const auto bytes_before = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
        auto stale_identity = result_identity;
        ++stale_identity.structure_hash;
        require(!gpu_paint_persistent_hierarchy_working_prepare_render_handoff(runtime, stale_identity),
            "stale Store identity must not release command inputs");
        require(gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == bytes_before,
            "rejected handoff must preserve ownership");
        require(gpu_paint_persistent_hierarchy_working_prepare_render_handoff(runtime, result_identity),
            "committed archive must admit render-only handoff");
        const auto view_after = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        require(view_after.resident && view_after.publication_verified &&
            view_before.cow_override_tbo == view_after.cow_override_tbo &&
            view_before.cow_parent_override_tbo == view_after.cow_parent_override_tbo &&
            view_before.cow_parent_page_cache == view_after.cow_parent_page_cache &&
            glIsTexture(view_after.cow_override_tbo) && glIsTexture(view_after.cow_parent_override_tbo),
            "scratch release must preserve both drawable archive layers");
        require(gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) < bytes_before,
            "completed scratch and journals must leave the GPU working budget");
        require(gpu_paint_persistent_hierarchy_working_prepare_render_handoff(runtime, result_identity),
            "repeated render handoff must be safe");
        require(owner.store.undo() == SurfacePaintSparseStructuralStoreStatus::Applied &&
            owner.store.identity() == baseline_identity, "consumed checkpoint undo");
        require(owner.store.redo() == SurfacePaintSparseStructuralStoreStatus::Applied &&
            owner.store.identity() == result_identity, "consumed checkpoint redo");
    }
    require(glGetError() == GL_NO_ERROR, "runtime GL error");
    std::cout << "Runtime facets=" << facets << " batch=" << batch << " applied=" << segments
              << " checkpoints=" << checkpoints << " compactions=" << compactions
              << " deferred-parent=passed journal=passed\n";
}
// Check production journal output against geometric error bounds, not against
// a second implementation of the new early-out. Coarse corners, both planes,
// opposite winding, a thin band through a tall triangle, and zero-area-in-Z
// roots exercise both accepting and rejecting the certificate.
SurfacePaintHierarchySnapshot height_snapshot(GLuint program, bool erase, bool repeated_interval, bool check_rearm = false, uint32_t material = 2u,
    bool incremental_index = true, bool flat_checkpoint = false)
{
    const std::vector<std::array<int32_t, 3>> roots {
        {-410, 800, 1500}, {-350, 390, 415}, {-1500, -800, 410}, {-415, -390, 350},
        {-32768, 2000, 18000}, {-402, 9000, 9000}, {-9000, -9000, 402},
        {-9000, 0, 9000}, {-800, 200, 1100}, {415, 390, -350},
        {-450, -450, -450}, {0, 0, 0}, {420, 420, 420}, {800, 900, 1500}
    };
    const uint32_t baseline_state = erase ? material : 0u, target_state = erase ? 0u : material;
    Fixture f(uint32_t(roots.size()), baseline_state);
    auto& runtime = f.runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    require(gpu_paint_persistent_hierarchy_working_begin(runtime, f.source, 1, 1, 1, 7, report) == Status::Success, "height begin");
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(uint32_t(roots.size()), true);
    options.archive_checkpoint_pages = UINT32_MAX;
    if (flat_checkpoint) options.archive_page_checkpoints = false;
    options.use_incremental_history_index = incremental_index;
    if (repeated_interval) {
        options.max_segments_per_continuation_slice = 1u;
        options.max_segments_per_catch_up_slice = 1u;
    }
    GpuPaintPersistentHierarchyWorkingSegment segment;
    segment.operation = GpuPaintWorkingOperation::HeightRange;
    auto& fp = segment.fixed_point;
    fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 3;
    fp.max_lod = 12; fp.coordinate_error_q = 14; fp.inside_proof_enabled = 1;
    fp.inside_radius_q = 386; fp.outside_radius_q = 414; fp.precision_edge_limit_q = 64;
    segment.coverage.coverage_radius_q = 400;
    for (uint32_t i = 0; i < roots.size(); ++i) {
        GpuPaintSparseFixedPointRootGpuRecord root;
        root.facet_id = i; root.az = roots[i][0]; root.bz = roots[i][1]; root.cz = roots[i][2];
        segment.roots.push_back(root);
    }
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    for (unsigned i = 0; i < (repeated_interval ? 2u : 1u); ++i) {
        if (i != 0)
            for (auto& root : segment.roots) { root.az -= 300; root.bz -= 300; root.cz -= 300; }
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment, target_state, uint32_t(roots.size()),
            wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success, "height wire");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    GLuint first_receipt_buffer = 0u;
    bool receipt_source_isolation_checked = false;
    do {
        require(std::chrono::steady_clock::now() < deadline, "height precision runtime timeout");
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1, options, report), "height dispatch");
        if (runtime.candidate.dispatch_pending) {
            require(runtime.completion_receipt_ssbo != 0u && runtime.candidate.completion_receipt_serial != 0u &&
                runtime.candidate.completion_receipt_serial == runtime.completion_receipt_serial,
                "in-flight work needs its matching private completion receipt");
            if (first_receipt_buffer == 0u) first_receipt_buffer = runtime.completion_receipt_ssbo;
            require(runtime.completion_receipt_ssbo == first_receipt_buffer,
                "small height continuation must reuse its completion readback allocation");
            if (!receipt_source_isolation_checked) {
                // Ordered after the GPU copy: reading live control instead of
                // the frozen receipt would now reject the exact candidate.
                const uint32_t poison = UINT32_MAX;
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, runtime.control_ssbo);
                glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                    offsetof(GpuPaintPersistentHierarchyWorkingControlGpuRecord, error_flags), sizeof(poison), &poison);
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
                receipt_source_isolation_checked = true;
            }
        }
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "height poll");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
             runtime.ready.applied_segment_count != wire.segments.size() || runtime.candidate.dispatch_pending);
    require(receipt_source_isolation_checked, "completion receipt isolation was not exercised");
    if (flat_checkpoint) {
        const auto saved_ready = runtime.ready.cow_override_ssbo;
        const auto saved_publication = runtime.publication_serial;
        const auto saved_checkpoints = runtime.cow_checkpoint_count;
        const auto owned_before = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
        require(runtime.ready.journal_count != 0u, "checkpoint fixture needs a journal tail");
        const uint64_t copied_bytes = uint64_t(runtime.ready.journal_count) *
            sizeof(GpuPaintPersistentHierarchyJournalGpuRecord);
        runtime.cow_checkpoint_required = true;
        require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1, options, report) ==
            Status::Paused && report.journal_checkpoint_readback_pending && report.continuation_pending &&
            !runtime.candidate.dispatch_pending && runtime.ready.cow_override_ssbo == saved_ready &&
            runtime.publication_serial == saved_publication,
            "checkpoint must queue its private copy and yield without publishing or replacing READY");
        require(gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == owned_before + copied_bytes,
            "checkpoint copy must be charged to residency while it is alive");
        require(gpu_paint_persistent_hierarchy_working_wait_latest(runtime, 0u, report) == Status::Paused &&
            report.journal_checkpoint_readback_pending && !report.ready_prefix_published,
            "LeftUp must continue checkpoint staging instead of accepting the old exact READY");
        GpuPaintPersistentHierarchyWorkingJournalReadback premature;
        require(gpu_paint_persistent_hierarchy_working_readback_latest_journal(runtime, premature, report) == Status::Pending,
            "unsealed checkpoint must not admit final journal readback");
        // Ordered AFTER the private copy. Using the live source for the host
        // transfer would now corrupt the final canonical journal comparison.
        const uint32_t invalid_word = UINT32_MAX;
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, runtime.ready.journal_ssbo);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(invalid_word), &invalid_word);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
        const auto checkpoint_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        bool published = false;
        do {
            require(std::chrono::steady_clock::now() < checkpoint_deadline, "fenced checkpoint timeout");
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1, options, report),
                "fenced checkpoint dispatch");
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "fenced checkpoint poll");
            published = report.cow_checkpoint_published;
            if (!published) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (!published);
        require(runtime.cow_checkpoint_count == saved_checkpoints + 1u &&
            !runtime.cow_checkpoint_required && report.journal_streaming_active,
            "private tail must seal before exactly one checkpoint publication");
    }
    GpuPaintPersistentHierarchyWorkingJournalReadback readback;
    require(gpu_paint_persistent_hierarchy_working_readback_latest_journal(runtime, readback, report) == Status::Success, "height journal");
    SurfacePaintRevision revision;
    revision.mesh_revision = revision.domain_revision = revision.commit_revision = 1; revision.stroke_id = 7;
    SurfacePaintHierarchyJournalV2 journal;
    GpuPaintPersistentHierarchyJournalReport applied;
    require(gpu_paint_canonicalize_persistent_hierarchy_journal_readback(readback, revision, 1, uint32_t(roots.size()),
        1000000, journal, applied) == GpuPaintPersistentHierarchyJournalStatus::Applied, "height canonical journal");
    SurfacePaintHierarchySnapshot baseline, snapshot;
    baseline.default_state = SurfacePaintState(baseline_state);
    require(gpu_paint_apply_persistent_hierarchy_journal_snapshot(baseline, journal, revision, 1000000,
        snapshot, applied) == GpuPaintPersistentHierarchyJournalStatus::Applied, "height snapshot apply");
    require(surface_paint_hierarchy_snapshot_is_valid(snapshot), "height canonical grammar");
    const auto check_region = [&](const SurfacePaintCellKey& key, SurfacePaintState state) {
        SurfacePaintDyadicTriangle tri;
        require(surface_paint_cell_dyadic_triangle(key, tri), "dyadic geometry");
        double lo = 1.e30, hi = -1.e30;
        for (const auto& vertex : tri.vertices) {
            double z = 0.;
            for (unsigned i = 0; i < 3; ++i)
                z += double(vertex.numerator[i]) * roots[key.facet_id][i] / double(uint64_t(1) << tri.level);
            lo = std::min(lo, z); hi = std::max(hi, z);
        }
        // Compare exact, unrounded geometry to the frozen epsilon plus the
        // builder's existing 2*coordinate-error reserve (92/1024 mm total).
        constexpr double epsilon = 64 + 2 * 14;
        const double upper = repeated_interval ? 700. : 400.;
        if (uint32_t(state) == target_state)
            require(lo >= -400 - epsilon && hi <= upper + epsilon, "paint/erase escaped plane tolerance");
        else {
            require(uint32_t(state) == baseline_state, "unexpected categorical state");
            require(hi <= -400 + epsilon || lo >= upper - epsilon, "missed height interior beyond plane tolerance");
        }
    };
    std::vector<bool> seen(roots.size());
    for (const auto& node : snapshot.nodes) {
        seen[node.key.facet_id] = true;
        if (node.kind == SurfacePaintHierarchyNodeKind::Uniform) check_region(node.key, node.state);
    }
    for (uint32_t i = 0; i < roots.size(); ++i)
        if (!seen[i]) check_region(surface_paint_root_cell_key(i), baseline.default_state);
    if (check_rearm) {
        SurfacePaintSparseHierarchy before_hierarchy, after_hierarchy;
        require(surface_paint_hierarchy_from_snapshot(baseline, before_hierarchy) &&
            surface_paint_hierarchy_from_snapshot(snapshot, after_hierarchy), "rearm hierarchies");
        GpuPaintSparseHierarchyStoreOwner owner;
        SurfacePaintRevision base_revision = revision;
        base_revision.stroke_id = 0;
        SurfacePaintSparseStructuralStore base_store;
        require(SurfacePaintSparseStructuralStore::build(base_revision, 1000000,
            before_hierarchy, base_store) == SurfacePaintSparseStructuralStoreStatus::Applied, "rearm baseline Store");
        owner.store = std::move(base_store); owner.initialized = true; owner.facet_count = uint32_t(roots.size());
        std::vector<SurfacePaintCellKey> touched;
        for (uint32_t i = 0; i < roots.size(); ++i) touched.push_back(surface_paint_root_cell_key(i));
        GpuPaintSparseHierarchyStoreCandidate candidate;
        GpuPaintSparseHierarchyStorePrepareReport preparation;
        require(gpu_paint_prepare_sparse_hierarchy_store_candidate(owner, before_hierarchy, after_hierarchy,
            1, 1, 1, 2, 7, uint32_t(roots.size()), touched, 1000000, candidate, preparation) ==
            GpuPaintSparseHierarchyStoreBridgeStatus::Prepared, "rearm prepare Store");
        const auto identity = candidate.transaction.after_identity;
        uint64_t journal_hash = 0;
        (void)surface_paint_hierarchy_journal_v2_identity_hash(journal, journal_hash);
        require(journal_hash != 0 && gpu_paint_persistent_hierarchy_working_qualify_latest(
            runtime, 1, identity, journal_hash), "rearm qualify READY");
        require(gpu_paint_persistent_hierarchy_working_prepare_canonical_rebase(runtime, 1,
            candidate.transaction, baseline, snapshot, touched), "rearm canonical overlay");
        require(gpu_paint_publish_sparse_hierarchy_store_candidate(owner, candidate, 2) ==
            GpuPaintSparseHierarchyStoreBridgeStatus::Published, "rearm atomic publication");
        require(gpu_paint_persistent_hierarchy_working_commit_journal_transaction(runtime, readback,
            journal_hash, 2), "rearm journal commit");
        require(gpu_paint_persistent_hierarchy_working_prepare_render_handoff(runtime, identity), "rearm scratch reclaim");
        require(gpu_paint_persistent_hierarchy_working_mark_committed(runtime, 1, 2, identity), "rearm promotion");
        const GLuint baseline_buffer = runtime.ready.cow_override_ssbo;
        const uint64_t retained_bytes = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
        auto constrained = options;
        constrained.frontier_capacity = 1048576u;
        constrained.journal_initial_capacity = constrained.journal_minimum_capacity = 65536u;
        constrained.cow_override_page_initial_capacity = constrained.cow_override_page_minimum_capacity = 65536u;
        // Real small allocations with limited headroom reproduce the large
        // Store case without pretending the implicit fixture holds 754 MB.
        constrained.total_residency_budget_bytes = f.source.owner_resident_bytes + retained_bytes + (64ull << 20);
        for (bool cancel_before_publish : {true, false}) {
            const uint64_t next_stroke = cancel_before_publish ? 8u : 9u;
            require(gpu_paint_persistent_hierarchy_working_begin_from_committed(runtime, 2, identity,
                1, 1, next_stroke, constrained, report), "rearm next stroke");
            const auto committed_revision = owner.store.revision();
            const auto cached_baseline = gpu_paint_persistent_hierarchy_working_committed_baseline_view(
                runtime, committed_revision, identity);
            require(cached_baseline.resident && cached_baseline.publication_verified &&
                cached_baseline.cow_override_ssbo == baseline_buffer && cached_baseline.logical_hash == identity.visible_hash,
                "rearmed stroke must expose its qualified committed baseline before the first delta");
            auto wrong_identity = identity;
            wrong_identity.structure_hash ^= 1u;
            require(!gpu_paint_persistent_hierarchy_working_committed_baseline_view(
                runtime, committed_revision, wrong_identity).resident,
                "matching visible hash alone must not authorize a committed color baseline");
            auto wrong_revision = committed_revision;
            ++wrong_revision.commit_revision;
            require(!gpu_paint_persistent_hierarchy_working_committed_baseline_view(
                runtime, wrong_revision, identity).resident, "stale committed revision must reject baseline borrowing");
            GpuPaintPersistentHierarchyWorkingSegment brush = segment;
            brush.operation = GpuPaintWorkingOperation::Brush;
            brush.fixed_point.relation_dimensions = 2;
            brush.roots.resize(1);
            brush.roots[0].facet_id = 0;
            brush.roots[0].ax = -900; brush.roots[0].ay = 0;
            brush.roots[0].bx = 900; brush.roots[0].by = 0;
            brush.roots[0].cx = 0; brush.roots[0].cy = 900;
            GpuPaintPersistentHierarchyWorkingWire next_wire;
            GpuPaintPersistentHierarchyWorkingWireAppendState next_append;
            require(gpu_paint_append_persistent_hierarchy_working_wire(brush, 3, uint32_t(roots.size()),
                next_wire, next_append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success, "rearm brush wire");
            auto startup_options = constrained;
            startup_options.archive_page_checkpoints = true;
            startup_options.archive_checkpoint_pages = 1u;
            require(runtime.ready.cow_override_page_count >= startup_options.archive_checkpoint_pages &&
                runtime.ready.applied_segment_count == 0u, "rearmed archive-threshold fixture");
            const auto first = gpu_paint_persistent_hierarchy_working_dispatch(runtime, next_wire, program, 1, startup_options, report);
            require(first == Status::Paused && report.continuation_pending &&
                !runtime.cow_checkpoint_required && !report.cow_checkpoint_requested &&
                runtime.ready.cow_override_ssbo == baseline_buffer && glIsBuffer(baseline_buffer),
                "archive threshold must skip committed seed and yield for startup capacity pressure");
            if (!cancel_before_publish) {
                const auto next_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
                for (uint64_t serial = 1; serial <= 2; ++serial) {
                    if (serial == 2) {
                        brush.roots[0].facet_id = 1;
                        require(gpu_paint_append_persistent_hierarchy_working_wire(brush, 3, uint32_t(roots.size()),
                            next_wire, next_append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success, "rearm append wire");
                    }
                    do {
                        require(std::chrono::steady_clock::now() < next_deadline, "rearm dispatch timeout");
                        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, next_wire, program,
                            serial, constrained, report), "rearm dispatch");
                        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "rearm poll");
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    } while (!runtime.ready.publication_verified || runtime.ready.update_serial != serial ||
                        runtime.ready.applied_segment_count != next_wire.segments.size() || runtime.candidate.dispatch_pending);
                    const auto retained_baseline = gpu_paint_persistent_hierarchy_working_committed_baseline_view(
                        runtime, committed_revision, identity);
                    require(retained_baseline.resident && retained_baseline.cow_override_ssbo == baseline_buffer &&
                        retained_baseline.cow_override_ssbo != runtime.ready.cow_override_ssbo &&
                        retained_baseline.cow_parent_override_tbo == 0u,
                        "successive deltas must capture the retained committed parent, never speculative working paint");
                    require(f.source.owner_resident_bytes +
                        gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) <= constrained.total_residency_budget_bytes,
                        "parent plus both working windows must fit after publication and append");
                }
                GpuPaintPersistentHierarchyWorkingJournalReadback next_readback;
                require(gpu_paint_persistent_hierarchy_working_readback_latest_journal(runtime, next_readback, report) ==
                    Status::Success, "rearm brush journal");
                SurfacePaintRevision next_revision = revision;
                next_revision.commit_revision = 2; next_revision.stroke_id = next_stroke;
                SurfacePaintHierarchyJournalV2 next_journal;
                require(gpu_paint_canonicalize_persistent_hierarchy_journal_readback(next_readback, next_revision, 2,
                    uint32_t(roots.size()), 1000000, next_journal, applied) == GpuPaintPersistentHierarchyJournalStatus::Applied,
                    "rearm canonical brush journal");
                SurfacePaintHierarchySnapshot next_snapshot;
                require(gpu_paint_apply_persistent_hierarchy_journal_snapshot(snapshot, next_journal, next_revision,
                    1000000, next_snapshot, applied) == GpuPaintPersistentHierarchyJournalStatus::Applied &&
                    next_snapshot != snapshot, "rearmed brush must apply against the exact committed baseline");
            }
            require(gpu_paint_persistent_hierarchy_working_restore_committed(runtime, 2, identity), "rearm cancel restore");
            require(runtime.ready.cow_override_ssbo == baseline_buffer && glIsBuffer(baseline_buffer) &&
                runtime.ready.hierarchy.logical_hash == identity.visible_hash && owner.store.identity() == identity &&
                runtime.frontier_capacity_hint == 0u, "cancel must retain authority and clear private capacity hints");
        }
        require(owner.store.undo() == SurfacePaintSparseStructuralStoreStatus::Applied &&
            owner.store.hierarchy().snapshot() == baseline, "rearm baseline Undo");
        require(owner.store.redo() == SurfacePaintSparseStructuralStoreStatus::Applied &&
            owner.store.identity() == identity, "rearm baseline Redo");
    }
    return snapshot;
}
} // namespace
void test_height_assignment_precision(GLuint program, GLuint reference)
{
    for (bool erase : {false, true}) {
        const auto old_nodes = height_snapshot(reference, erase, false).nodes.size();
        const auto new_nodes = height_snapshot(program, erase, false).nodes.size();
        require(new_nodes < old_nodes / 2, "height corner certificate did not reduce structure");
        // Multiple retained intervals must use full replay, without a one-band certificate.
        require(height_snapshot(reference, erase, true) == height_snapshot(program, erase, true),
            "multi-interval history used a single-interval shortcut");
        std::cout << "Height " << (erase ? "erase" : "paint") << " precision/grammar passed; nodes="
                  << old_nodes << " -> " << new_nodes << "\n";
    }
}
// Charge the external owner from pid=37560 without allocating its full image.
// The implicit source is intentional: this isolates startup admission plus real
// shader/journal behavior; it does not simulate the model's retained topology.
static void test_compact_journal_cold_start(GLuint program, bool erase, uint32_t material = 2u)
{
    constexpr uint32_t facets = 8461756u;
    const uint32_t baseline_state = erase ? material : 0u;
    const uint32_t target_state = erase ? 0u : material;
    Fixture f(facets, baseline_state);
    f.source.owner_resident_bytes = 900848672u;
    auto& runtime = f.runtime;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(facets, false);
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    require(gpu_paint_persistent_hierarchy_working_begin(runtime, f.source, 1, 1, 1, 7, report) ==
        Status::Success, "cold Store brush begin");
    GpuPaintPersistentHierarchyWorkingSegment brush;
    brush.operation = GpuPaintWorkingOperation::Brush;
    auto& fp = brush.fixed_point;
    fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 2;
    fp.max_lod = 6; fp.coordinate_error_q = 8; fp.inside_proof_enabled = 1;
    fp.inside_radius_q = 392; fp.outside_radius_q = 408; fp.precision_edge_limit_q = 128;
    brush.coverage.coverage_radius_q = 400;
    GpuPaintSparseFixedPointRootGpuRecord root;
    root.facet_id = facets - 1u;
    root.ax = -900; root.bx = 900; root.cy = 900;
    brush.roots.push_back(root);
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    require(gpu_paint_append_persistent_hierarchy_working_wire(brush, target_state, facets,
        wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success, "cold brush wire");
    bool yielded = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    do {
        require(std::chrono::steady_clock::now() < deadline, "cold brush startup timeout");
        const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1, options, report);
        check_status(status, "cold brush dispatch");
        yielded = yielded || status == Status::Paused;
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "cold brush poll");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
        runtime.ready.applied_segment_count != wire.segments.size() || runtime.candidate.dispatch_pending);
    require(yielded && runtime.ready.cow_root_override_capacity < root.facet_id,
        "cold startup must shrink before touching a high source facet");
    require(f.source.owner_resident_bytes + gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) <=
        options.total_residency_budget_bytes, "cold brush exceeded the unchanged residency budget");
    require(runtime.ready.dispatch_evidence_word_capacity ==
        gpu_paint_persistent_hierarchy_journal_node_index_capacity(runtime.ready.cow_root_override_capacity,
            runtime.ready.cow_override_page_capacity), "cold brush allocated a dense journal root table");
    GpuPaintPersistentHierarchyWorkingJournalReadback readback;
    require(gpu_paint_persistent_hierarchy_working_readback_latest_journal(runtime, readback, report) ==
        Status::Success, "cold brush readback");
    SurfacePaintRevision revision;
    revision.mesh_revision = revision.domain_revision = revision.commit_revision = 1; revision.stroke_id = 7;
    SurfacePaintHierarchyJournalV2 journal;
    GpuPaintPersistentHierarchyJournalReport applied;
    require(gpu_paint_canonicalize_persistent_hierarchy_journal_readback(readback, revision, 1, facets,
        1000000, journal, applied) == GpuPaintPersistentHierarchyJournalStatus::Applied, "cold brush canonical journal");
    SurfacePaintHierarchySnapshot baseline, snapshot;
    baseline.default_state = SurfacePaintState(baseline_state);
    require(gpu_paint_apply_persistent_hierarchy_journal_snapshot(baseline, journal, revision, 1000000,
        snapshot, applied) == GpuPaintPersistentHierarchyJournalStatus::Applied && snapshot != baseline &&
        surface_paint_hierarchy_snapshot_is_valid(snapshot), "cold brush lost its exact result");
    bool painted_child = false;
    for (const auto& node : snapshot.nodes) {
        require(node.key.facet_id == root.facet_id, "compact index leaked into logical facet identity");
        painted_child = painted_child || (node.key.level != 0u && node.state == SurfacePaintState(target_state));
    }
    require(painted_child && glGetError() == GL_NO_ERROR, "cold brush child mapping or GL error");
}


// Fill and gap fill both submit exact RegionCells, including several labels
// in one operation. Exercise the production shader without a Journal payload,
// terminal Page sealing, a second stroke from that receipt, and Page history.
static void test_region_page_receipts(GLuint program, GLuint publish_program,
    const SurfacePaintSparseStructuralStore& baseline_store, uint32_t facets,
    bool implicit_origin = false)
{
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        facets, true, kGpuPaintMemoryFallbackBudgetBytes, false, true, false);
    options.max_segments_per_continuation_slice = 1u;
    options.max_segments_per_catch_up_slice = 1u;
    GpuPaintPagedStoreResidencyRequest source_request;
    source_request.receipt = baseline_store.snapshot_receipt();
    source_request.revision = baseline_store.revision();
    source_request.identity = baseline_store.identity();
    source_request.root_count = facets;
    source_request.default_state = baseline_store.hierarchy().default_state();
    source_request.publish_program = publish_program;
    source_request.working_program = program;
    source_request.budget_bytes = options.total_residency_budget_bytes;
    if (implicit_origin)
        source_request.page_baseline = GpuPaintCanonicalPageBaseline::from_implicit_default(
            CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted),
            baseline_store.revision());
    auto paged = std::make_shared<GpuPaintPagedStoreResidency>();
    const auto wait_residency = [&](const auto& source) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (source->poll() == GpuPaintPagedStoreResidencyStatus::Pending) {
            require(std::chrono::steady_clock::now() < deadline, "region Page residency timeout");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(source->status() == GpuPaintPagedStoreResidencyStatus::Ready, "region Page residency rejected");
    };
    require(paged->stage(source_request), "region baseline stage");
    wait_residency(paged);
    auto owner = paged->canonical_store_owner();
    require(owner != nullptr, "region canonical owner");
    const auto original = owner->current_page_baseline();
    std::vector<GpuPaintCanonicalPageBaseline> published;
    SurfacePaintCellKey child0, child2;
    const auto mixed = surface_paint_root_cell_key(facets - 1u);
    require(surface_paint_child_cell_key(mixed, SurfacePaintChild::Corner0, child0) &&
        surface_paint_child_cell_key(mixed, SurfacePaintChild::Corner2, child2), "region Page child keys");
    Fixture fixture(facets);
    auto& runtime = fixture.runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    const auto navigate = [&](GpuPaintCanonicalStoreHistoryDirection direction,
                              const GpuPaintCanonicalPageBaseline& expected) {
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalPageBaseline target;
        GpuPaintCanonicalStoreShadowReport report;
        auto prepared = owner->prepare_page_history_transition(direction, preflight, target, report);
        if (!expected.page_authority && expected.receipt != nullptr) {
            // Imported Store projections retain the existing compatibility
            // history route when undo crosses the first Page publication.
            prepared = owner->prepare_history_transition(direction, expected.revision,
                expected.compatibility_identity, preflight, report);
            target = expected;
        }
        require(prepared == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && target.revision == expected.revision &&
            target.semantic_identity == expected.semantic_identity &&
            owner->commit_history_transition(preflight, report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
            owner->current_page_baseline().archive == expected.archive,
            "region Page undo/redo did not restore the exact immutable value");
    };
    const auto stage_baseline = [&](const GpuPaintCanonicalPageBaseline& current) {
        auto next = std::make_shared<GpuPaintPagedStoreResidency>();
        GpuPaintPagedStoreResidencyRequest next_request;
        next_request.page_baseline = current;
        next_request.revision = current.revision; next_request.root_count = facets;
        next_request.default_state = current.default_state;
        next_request.publish_program = publish_program; next_request.working_program = program;
        next_request.budget_bytes = options.total_residency_budget_bytes;
        next->inherit_canonical_store_shadow_owner(owner);
        require(next->stage(next_request), "next region Page baseline stage");
        wait_residency(next);
        paged = std::move(next);
    };
    for (uint32_t pass = 0u; pass < 4u; ++pass) {
        if (pass == 3u) {
            navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, published[0]);
            navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, original);
            navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, published[0]);
            navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, published[1]);
            navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, published[0]);
            navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, original);
            stage_baseline(original);
        }
        const auto predecessor = owner->current_page_baseline();
        const uint64_t stroke = 100u + pass;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        auto begin = [&]() {
            return gpu_paint_persistent_hierarchy_working_begin_from_paged_store(
                runtime, paged, predecessor.semantic_identity, predecessor.compatibility_identity,
                predecessor.compatibility_identity_available, predecessor.revision.mesh_revision,
                predecessor.revision.domain_revision, predecessor.revision.commit_revision,
                stroke, options, program, report);
        };
        auto begun = begin();
        while (begun == Status::Pending) {
            require(std::chrono::steady_clock::now() < deadline, "region Page begin timeout");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            begun = begin();
        }
        require(begun == Status::Success, "region Page begin rejected");
        GpuPaintRegionEdit edit;
        edit.base_revision = predecessor.revision;
        // Pass 0 is a fill over mixed and uniform roots. Pass 1 models gap
        // filling with different labels and erase in the same transaction.
        // Pass 2 repeats the exact result and must not create another revision.
        edit.cells = {{child0, pass == 0u ? 12u : 0u}, {child2, 64u},
            {surface_paint_root_cell_key(0u), pass == 0u ? 9u : 13u},
            {surface_paint_root_cell_key(1u), 0u}};
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
        require(gpu_paint_build_region_segments(edit, facets, segments, 1u), "region Page segments");
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport wire_report;
        for (const auto& segment : segments)
            require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 2u, facets,
                wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                "region Page wire");
        const auto drain = [&](bool sealing) {
            for (;;) {
                require(std::chrono::steady_clock::now() < deadline, "region Page drain timeout");
                check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "region Page poll");
                const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
                const bool complete = runtime.ready.publication_verified &&
                    !runtime.ready.continuation_pending && !runtime.candidate.dispatch_pending &&
                    runtime.ready.applied_segment_count == wire.segments.size() &&
                    runtime.ready.update_serial == 1u;
                if (complete && (!sealing || (view.cow_parent_page_cache != nullptr &&
                        view.cow_root_override_count == 0u && view.cow_override_page_count == 0u)))
                    break;
                check_status(gpu_paint_persistent_hierarchy_working_dispatch(
                    runtime, wire, program, 1u, options, report), "region Page dispatch");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        };
        drain(false);
        require(runtime.ready.journal_count == 0u && runtime.ready.journal_capacity == 1u &&
            runtime.candidate.journal_count == 0u, "Page region allocated or emitted full Journal evidence");
        runtime.cow_checkpoint_required = true;
        runtime.cow_checkpoint_page_capacity_hint = 0u;
        drain(true);
        SurfacePaintRevision target = predecessor.revision;
        ++target.commit_revision; target.stroke_id = stroke;
        require(gpu_paint_persistent_hierarchy_working_begin_page_receipt_candidate(
            runtime, target, facets, predecessor.default_state, 1u,
            GpuPaintCanonicalPageAuthorityOperation::RegionCells, owner), "region terminal candidate rejected");
        GpuPaintCanonicalPageReceiptShadowReport candidate;
        auto candidate_status = gpu_paint_persistent_hierarchy_working_page_receipt_shadow_status(runtime, candidate);
        while (candidate_status == GpuPaintCanonicalPageReceiptShadowStatus::Pending) {
            require(std::chrono::steady_clock::now() < deadline, "region Page candidate timeout");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            candidate_status = gpu_paint_persistent_hierarchy_working_page_receipt_shadow_status(runtime, candidate);
        }
        require(owner->current_page_baseline().revision == predecessor.revision,
            "region private receipt advanced authority before publication");
        if (pass == 2u) {
            require(candidate_status == GpuPaintCanonicalPageReceiptShadowStatus::NoChange &&
                candidate.target_page_receipt == nullptr && owner->history_size() == 2u,
                "repeated region Page edit must preserve revision and undo history");
            continue;
        }
        const auto receipt = candidate.target_page_receipt;
        require(candidate_status == GpuPaintCanonicalPageReceiptShadowStatus::Match &&
            receipt != nullptr && receipt->authority_eligible() &&
            receipt->authority_operation() == GpuPaintCanonicalPageAuthorityOperation::RegionCells &&
            !receipt->compatibility_identity_available(), "region Page evidence required a CPU Store");
        const auto retention = owner->preflight_page_publication(receipt, target, receipt->page_semantic_identity());
        GpuPaintCanonicalStorePublicationToken transaction;
        GpuPaintCanonicalStoreShadowReport publication;
        require(owner->publish_terminal_page_transaction(receipt, target, receipt->page_semantic_identity(),
            8u, retention, transaction, publication) == GpuPaintCanonicalStoreShadowStatus::Published &&
            owner->commit_page_publication(transaction), "region Page publication/history failed");
        const auto current = owner->current_page_baseline();
        require(current.valid() && current.page_authority && current.receipt == receipt &&
            current.revision == target, "region Page authority tuple mismatch");
        published.push_back(current);
        SurfacePaintSparseStructuralStore result;
        require(receipt->materialize_store(100000u, result), "region Page compatibility materialization");
        for (const auto& cell : edit.cells) {
            SurfacePaintState actual;
            require(result.hierarchy().resolve_visible_state(cell.key, actual) && uint32_t(actual) == cell.target,
                "region Page lost a per-cell assignment");
        }
        for (uint32_t child : {1u, 3u}) {
            SurfacePaintCellKey key;
            SurfacePaintState actual;
            require(surface_paint_child_cell_key(mixed, SurfacePaintChild(child), key) &&
                result.hierarchy().resolve_visible_state(key, actual) &&
                uint32_t(actual) == (implicit_origin ? 0u : child + 1u),
                "region Page changed an unselected sibling");
        }
        SurfacePaintState untouched;
        require(result.hierarchy().resolve_visible_state(surface_paint_root_cell_key(facets - 2u), untouched) &&
            untouched == SurfacePaintState(implicit_origin ? 0u : 64u), "region Page changed an untouched root");
        stage_baseline(current);
    }
    require(owner->history_size() == 1u && published.size() == 3u,
        "fill after Undo must replace the redo branch with one new Page transaction");
    navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, original);
    navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, published.back());
    require(glGetError() == GL_NO_ERROR, "region Page GL error");
}

// This is a production runtime regression, intentionally requiring the same
// hardware GL gate as the existing archive fixture. It is never run at startup.
void test_paged_store_runtime(GLuint program, GLuint publish_program)
{
    constexpr uint32_t facets = 1440u;
    SurfacePaintRevision revision;
    revision.mesh_revision = revision.domain_revision = revision.commit_revision = 1u;
    SurfacePaintHierarchySnapshot baseline;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    nodes.push_back({surface_paint_root_cell_key(facets - 2u),
        SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(64u)});
    // Interleaved source roots make unrelated descriptor scans observable.
    // Keep facets-2 untouched at material 64 across every comparison.
    constexpr uint32_t mixed_facets = 16u;
    for (uint32_t root = 0u; root < mixed_facets; ++root) {
        const auto mixed_root = surface_paint_root_cell_key(facets - 1u - root * 2u);
        nodes.push_back({mixed_root, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
        for (uint32_t child = 0u; child != 4u; ++child) {
            SurfacePaintCellKey key;
            require(surface_paint_child_cell_key(mixed_root, SurfacePaintChild(child), key), "paged child key");
            nodes.push_back({key, SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(child + 1u)});
        }
    }
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    baseline.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(baseline, receipt), "paged baseline receipt");
    SurfacePaintSparseStructuralStore store;
    require(SurfacePaintSparseStructuralStore::build_shared_verified(revision, 100000u,
        receipt.hierarchy_shared(), receipt.identity(), store) == SurfacePaintSparseStructuralStoreStatus::Applied,
        "paged Store initialization");
    const auto identity = store.identity();
    test_region_page_receipts(program, publish_program, store, facets);
    test_region_page_receipts(program, publish_program, store, facets, true);
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(facets, false);
    GpuPaintPagedStoreResidencyRequest request;
    request.receipt = store.snapshot_receipt();
    request.revision = store.revision(); request.identity = identity;
    request.root_count = facets; request.default_state = baseline.default_state;
    request.publish_program = publish_program; request.working_program = program;
    request.budget_bytes = options.total_residency_budget_bytes;
    auto paged = std::make_shared<GpuPaintPagedStoreResidency>();
    require(paged->stage(request) && paged->status() == GpuPaintPagedStoreResidencyStatus::Pending &&
        !paged->view().resident && paged->receipt() && paged->receipt()->identity() == identity,
        "unverified paged metadata must stay private while exact receipt is available");
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (paged->poll() == GpuPaintPagedStoreResidencyStatus::Pending) {
        require(std::chrono::steady_clock::now() < deadline, "paged source publication timeout");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    require(paged->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
        paged->matches(revision, identity), "paged source qualification");
    const auto page_baseline = paged->page_baseline();
    const auto canonical_owner = paged->canonical_store_owner();
    const auto owner_baseline = canonical_owner->current_page_baseline();
    require(page_baseline.valid() && owner_baseline.valid() &&
        page_baseline.receipt == owner_baseline.receipt &&
        page_baseline.archive == owner_baseline.archive &&
        page_baseline.canonical_source == owner_baseline.canonical_source &&
        page_baseline.revision == owner_baseline.revision &&
        page_baseline.semantic_identity == owner_baseline.semantic_identity &&
        page_baseline.cpu_store_fallback_available && !page_baseline.page_authority,
        "restored Store residency must share the exact Page baseline with its canonical owner");
    {
        // Re-entry HeightRange uses PageSemantic lineage even though the
        // restored display header still carries the Store compatibility hash.
        Fixture height_fixture(facets);
        auto height_options = gpu_paint_persistent_hierarchy_working_options_for_source(
            facets, true, request.budget_bytes, true, true);
        GpuPaintPersistentHierarchyWorkingRuntimeReport height_report;
        auto begin_height = [&]() {
            return gpu_paint_persistent_hierarchy_working_begin_from_paged_store(
                height_fixture.runtime, paged, page_baseline.semantic_identity, identity, true,
                1u, 1u, 1u, 6u, height_options, program, height_report);
        };
        auto height_status = begin_height();
        while (height_status == Status::Pending) {
            require(std::chrono::steady_clock::now() < deadline, "restored height seed timeout");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            height_status = begin_height();
        }
        require(height_status == Status::Success &&
            height_fixture.runtime.ready.hierarchy.logical_hash == page_baseline.semantic_identity.visible_hash &&
            height_fixture.runtime.ready.journal_count == 0u,
            "restored Store must seed Page-native height without changing its semantic lineage");
    }
    const auto base = paged->base_view();
    const auto display = paged->view();
    require(base.resident && base.implicit_default_roots && base.page_capacity == 1u &&
        display.resident && display.cow_parent_page_cache && display.logical_hash == identity.visible_hash &&
        display.cow_parent_page_cache->archive->host_bytes == 0u &&
        !display.cow_parent_page_cache->archive->blocks.empty() &&
        !display.cow_parent_page_cache->archive->blocks.front(),
        "paged baseline eagerly uploaded or materialized canonical pages");
    GLint64 root_bytes = 0;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, base.root_ssbo);
    glGetBufferParameteri64v(GL_SHADER_STORAGE_BUFFER, GL_BUFFER_SIZE, &root_bytes);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    require(root_bytes == sizeof(GpuPaintPersistentHierarchyRoot), "paged baseline expanded full root image");

    Fixture fixture(facets);
    auto& runtime = fixture.runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    require(gpu_paint_persistent_hierarchy_working_begin(runtime, fixture.source, 1u, 1u, 1u, 7u, report) ==
        Status::Success, "old runtime before private seed");
    const auto old_header = runtime.source.header_ssbo;
    auto begin = [&](uint64_t stroke) {
        return gpu_paint_persistent_hierarchy_working_begin_from_paged_store(runtime, paged, identity,
            1u, 1u, 1u, stroke, options, program, report);
    };
    glUseProgram(publish_program);
    require(begin(8u) == Status::Pending && runtime.source.header_ssbo == old_header && runtime.stroke_id == 7u,
        "private metadata stage replaced previous runtime too early");
    GLint caller_program = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &caller_program);
    require(GLuint(caller_program) == publish_program, "paged seed leaked compute program into caller draw");
    require(gpu_paint_persistent_hierarchy_working_cancel_paged_store_begin(runtime) &&
        runtime.source.header_ssbo == old_header && runtime.stroke_id == 7u && glIsBuffer(base.header_ssbo),
        "cancelled metadata seed retired existing source");
    auto await_begin = [&](uint64_t stroke) {
        auto status = begin(stroke);
        require(status == Status::Pending, "new stroke must verify its own private metadata fence");
        do {
            require(std::chrono::steady_clock::now() < deadline, "paged working seed timeout");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            status = begin(stroke);
        } while (status == Status::Pending);
        require(status == Status::Success && runtime.source.header_ssbo == base.header_ssbo &&
            runtime.stroke_id == stroke && runtime.base_commit_revision == 1u &&
            runtime.ready.hierarchy.logical_hash == identity.visible_hash && runtime.ready.journal_count == 0u,
            "paged seed lost canonical Store identity or inherited a prior journal");
    };
    await_begin(8u);
    auto wrong_identity = identity;
    wrong_identity.structure_hash ^= 1u;
    const auto seeded_header = runtime.ready.hierarchy.header_ssbo;
    require(gpu_paint_persistent_hierarchy_working_begin_from_paged_store(runtime, paged, wrong_identity,
        1u, 1u, 1u, 9u, options, program, report) == Status::SourceNotReady &&
        runtime.ready.hierarchy.header_ssbo == seeded_header && runtime.stroke_id == 8u,
        "mismatched canonical identity replaced a verified baseline");

    // Compare the old incremental scan with facet-indexed traversal, root
    // batching and forced cursor continuation on identical canonical subtrees.
    // Each epoch cancels its private predecessor; Store/history stay unchanged.
    SurfacePaintHierarchySnapshot reference;
    uint64_t reference_cell_tests = 0u;
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        const uint32_t target = pass < 4u ? 22u : 0u;
        const uint32_t variant = pass % 4u;
        options = gpu_paint_persistent_hierarchy_working_options_for_source(
            facets, false, request.budget_bytes, variant >= 2u);
        options.use_incremental_history_index = variant != 0u;
        if (variant >= 2u) {
            // Force several prefix advances on this small fixture.
            options.max_single_root_segments_per_slice = 64u;
            options.max_single_root_segments_per_catch_up_slice = 128u;
        }
        if (variant == 3u) {
            options.max_segment_cell_tests = 128u;
            options.continuation_max_segment_cell_tests = 128u;
        }
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        if (pass != 0u) await_begin(8u + pass);
        const auto brush_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        uint64_t cell_tests = 0u;
        uint32_t cursor_pauses = 0u;
        GpuPaintPersistentHierarchyWorkingSegment brush;
        brush.operation = GpuPaintWorkingOperation::Brush;
        auto& fp = brush.fixed_point;
        fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 2;
        fp.max_lod = 6; fp.coordinate_error_q = 8; fp.inside_proof_enabled = 1;
        fp.inside_radius_q = 392; fp.outside_radius_q = 408; fp.precision_edge_limit_q = 128;
        brush.coverage.coverage_radius_q = 400;
        GpuPaintSparseFixedPointRootGpuRecord root;
        root.facet_id = facets - 1u; root.ax = -900; root.bx = 900; root.cy = 900;
        brush.roots.push_back(root);
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport wire_report;
        for (uint32_t sample = 0u; sample < 257u; ++sample) {
            // Each root gets overlapping samples, separated by other roots.
            brush.roots.front().facet_id = facets - 1u - (sample % mixed_facets) * 2u;
            brush.roots.front().ax = -900 + int32_t(sample);
            brush.roots.front().bx = 900 + int32_t(sample);
            brush.roots.front().cx = int32_t(sample);
            require(gpu_paint_append_persistent_hierarchy_working_wire(brush, target, facets,
                wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success, "paged brush input");
        }
        do {
            require(std::chrono::steady_clock::now() < brush_deadline, "paged brush timeout");
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1u, options, report),
                "paged brush dispatch");
            const auto polled = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
            check_status(polled, "paged brush poll");
            if (polled == Status::Success || polled == Status::Paused) {
                cell_tests += report.segment_cell_test_count;
                if (report.work_cursor_continuation) {
                    ++cursor_pauses;
                    require(runtime.candidate.continuation_history_mode == 2u,
                        "suspended indexed suffix lost its history cursor mode");
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
            runtime.ready.applied_segment_count != wire.segments.size() || runtime.candidate.dispatch_pending);
        const auto ready = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        require(ready.resident && ready.cow_parent_page_cache &&
            ready.cow_parent_page_cache != display.cow_parent_page_cache,
            "working stroke borrowed mutable renderer cache ownership");
        GpuPaintPersistentHierarchyWorkingJournalReadback readback;
        Status status;
        do {
            require(std::chrono::steady_clock::now() < deadline, "paged journal timeout");
            status = gpu_paint_persistent_hierarchy_working_readback_latest_journal(runtime, readback, report);
            check_status(status, "paged journal");
            if (status != Status::Success) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (status != Status::Success);
        auto stroke_revision = revision;
        stroke_revision.stroke_id = runtime.stroke_id;
        SurfacePaintHierarchyJournalV2 journal;
        GpuPaintPersistentHierarchyJournalReport applied;
        require(gpu_paint_canonicalize_persistent_hierarchy_journal_readback(readback, stroke_revision, 1u,
            facets, 100000u, journal, applied) == GpuPaintPersistentHierarchyJournalStatus::Applied,
            "paged journal canonicalization");
        SurfacePaintHierarchySnapshot result;
        require(gpu_paint_apply_persistent_hierarchy_journal_snapshot(baseline, journal, stroke_revision,
            100000u, result, applied) == GpuPaintPersistentHierarchyJournalStatus::Applied &&
            result != baseline && surface_paint_hierarchy_snapshot_is_valid(result),
            "paged brush before-values did not match exact canonical Store");
        const auto untouched = std::find_if(result.nodes.begin(), result.nodes.end(), [&](const auto& node) {
            return node.key == surface_paint_root_cell_key(facets - 2u);
        });
        require(untouched != result.nodes.end() && untouched->state == SurfacePaintState(64u) &&
            store.identity() == identity && store.undo_depth() == 0u,
            "paged stroke damaged untouched paint or published private work");
        if (variant == 0u) {
            reference = result;
            reference_cell_tests = cell_tests;
        } else {
            require(result == reference,
                "indexed suffix/batching/continuation changed exact paint or erase output");
            if (variant == 1u)
                require(cell_tests < reference_cell_tests,
                    "indexed incremental traversal did not remove unrelated source-root checks");
            if (variant == 3u)
                require(cursor_pauses != 0u, "indexed incremental cursor resume coverage missing");
        }
    }
    std::weak_ptr<GpuPaintPagedStoreResidency> owner = paged;
    paged->invalidate_renderer();
    require(!paged->view().resident && !paged->matches(revision, identity) && !paged->receipt() &&
        paged->base_view().resident, "history invalidation must retain borrowed physical buffers");
    paged.reset();
    require(!owner.expired() && glIsBuffer(base.header_ssbo), "runtime did not retain its physical source owner");
    gpu_paint_persistent_hierarchy_working_release(runtime);
    require(owner.expired() && !glIsBuffer(base.header_ssbo) && glGetError() == GL_NO_ERROR,
        "last GL owner release leaked the paged facade");
    std::cout << "Canonical paged Store: metadata, cancellation, next stroke, paint/erase and owner release passed\n";
}

// Exercise the actual receipt validation -> private maintenance publication
// boundary. Inject only the CPU admission lookahead (the 145/118 log case),
// never a forged GPU receipt or a relaxed validation result.
static GpuPaintPageSemanticIdentityV2 test_private_pin_pressure(GLuint program,
    bool inject_host_pressure = false, bool cancel_when_waiting = false)
{
    struct RestoreHostLimit {
        uint64_t bytes = surface_paint_host_memory().stats().limit_bytes;
        ~RestoreHostLimit() { surface_paint_host_memory().set_limit(bytes); }
    } restore_limit;
    GpuPaintPageSemanticIdentityV2 identity;
    for (uint32_t required : {118u, 145u}) {
        Fixture fixture(16u);
        auto& runtime = fixture.runtime;
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        require(gpu_paint_persistent_hierarchy_working_begin(runtime, fixture.source,
            1, 1, 1, 7, report) == Status::Success, "pin-pressure begin");
        auto options = gpu_paint_persistent_hierarchy_working_options_for_source(16u, true);
        options.page_native_fast_path = options.page_native_height_fast_path = true;
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 1u;
        options.archive_checkpoint_pages = UINT32_MAX;
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport wire_report;
        for (uint32_t i = 0u; i < 3u; ++i) {
            GpuPaintPersistentHierarchyWorkingSegment segment;
            segment.operation = GpuPaintWorkingOperation::HeightRange;
            auto& fp = segment.fixed_point;
            fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 3;
            fp.max_lod = 6; fp.coordinate_error_q = 8; fp.inside_proof_enabled = 1;
            fp.inside_radius_q = 392; fp.outside_radius_q = 408; fp.precision_edge_limit_q = 128;
            segment.coverage.coverage_radius_q = 400;
            GpuPaintSparseFixedPointRootGpuRecord root;
            root.facet_id = i; root.az = root.cz = -2048; root.bz = 2048;
            segment.roots.push_back(root);
            require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 2u, 16u,
                wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success, "pin-pressure wire");
        }
        require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1u,
            options, report) == Status::Success && runtime.candidate.dispatch_pending &&
            runtime.candidate.applied_segment_count == 1u, "pin-pressure initial slice");
        require(gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire), "pin-pressure freeze");
        runtime.candidate.page_cache_next_unit_required_blocks = required;
        runtime.candidate.page_cache_pin_limit_blocks = 118u;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (runtime.candidate.dispatch_pending) {
            require(std::chrono::steady_clock::now() < deadline, "pin-pressure receipt timeout");
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "pin-pressure poll");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(runtime.ready.publication_verified && runtime.ready.applied_segment_count == 1u &&
            runtime.ready.continuation_pending && runtime.ready.cow_root_override_count != 0u,
            "validated private candidate must become the exact maintenance seed");
        require(runtime.cow_checkpoint_required == (required > 118u),
            "pin capacity equality must fit; pressure must checkpoint even with an initially empty READY");
        if (required > 118u)
            require(report.cow_checkpoint_requested && runtime.checkpoint_admission_reason ==
                GpuPaintPersistentHierarchyWorkingAdmissionReason::PageCachePins,
                "pin pressure must retain its distinct recovery reason");
        if (required > 118u) {
            const auto ready_buffer = runtime.ready.cow_override_ssbo;
            const auto ready_update = runtime.ready.update_serial;
            const auto publication = runtime.publication_serial;
            const auto checkpoint_count = runtime.cow_checkpoint_count;
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                1u, options, report), "host-pressure queue checkpoint");
            require(report.cow_checkpoint_requested &&
                gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::GpuFence,
                "fixture must queue a fenced Page checkpoint before refusing host allocation");
            // This is test-only admission fault injection AFTER the production
            // boundary refresh. Never force real OS exhaustion or bypass a
            // production budget. The guard restores the quota on all exits.
            if (inject_host_pressure) surface_paint_host_memory().set_limit(0u);
            bool observed_wait = false;
            const auto host_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            for (;;) {
                require(std::chrono::steady_clock::now() < host_deadline, "host-pressure checkpoint timeout");
                const auto old_rejections = surface_paint_host_memory_thread_rejections();
                const auto status = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
                check_status(status, "host-pressure checkpoint poll");
                if (inject_host_pressure && !observed_wait &&
                    gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::CpuWorker) {
                    observed_wait = true;
                    require(status == Status::Pending && report.cow_checkpoint_requested &&
                        report.continuation_pending && report.previous_ready_preserved &&
                        runtime.ready.cow_override_ssbo == ready_buffer && runtime.ready.update_serial == ready_update &&
                        runtime.publication_serial == publication && runtime.cow_checkpoint_count == checkpoint_count &&
                        surface_paint_host_memory_thread_rejections() == old_rejections,
                        "handled host refusal must retain exact READY without publishing or leaking its TLS failure marker");
                    if (cancel_when_waiting) {
                        require(gpu_paint_persistent_hierarchy_working_release(runtime) &&
                            glIsBuffer(fixture.source.header_ssbo) && !glIsBuffer(ready_buffer),
                            "cancel during host wait must release private work and keep the borrowed source");
                        return {};
                    }
                    // Recovery still waits for its timer and resamples actual
                    // system headroom; restoration is not an unlimited grant.
                    surface_paint_host_memory().set_limit(restore_limit.bytes);
                }
                if (report.cow_checkpoint_published) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            require(!inject_host_pressure || observed_wait, "host refusal recovery coverage missing");
            require(runtime.cow_checkpoint_count == checkpoint_count + 1u &&
                runtime.publication_serial == publication + 1u,
                "retry must publish exactly one checkpoint");
            auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
            require(view.cow_parent_page_cache && view.cow_parent_page_cache->archive &&
                view.cow_parent_page_cache->archive->page_semantic_tree,
                "checkpoint must retain validated archive semantics");
            auto& cache = *view.cow_parent_page_cache;
            identity = cache.archive->page_semantic_tree->identity;
            require(identity.valid() && identity.logical_node_count > 16u, "fixture must contain painted split roots");
            require(cache.pin_roots({0u}) && cache.plan_draw(0u) != 0u, "optional cache reclaim fixture");
            const auto archive_owner = cache.archive;
            const auto cache_buffer = cache.buffer;
            const auto pinned = cache.pinned_block_count();
            const auto uploads = cache.uploaded_bytes;
            (void)cache.release_optional_host_memory();
            require(cache.archive == archive_owner && cache.buffer == cache_buffer && glIsBuffer(cache_buffer) &&
                cache.pinned_block_count() == pinned && cache.upload_staging_bytes() == 0u && cache.prepare_active() &&
                cache.uploaded_bytes == uploads && cache.plan_draw(0u) != 0u &&
                cache.archive->page_semantic_tree->identity == identity,
                "optional host reclamation must preserve archive, pins, GPU residency and rebuildable plans");
        }
        require(glGetError() == GL_NO_ERROR, "pin-pressure GL error");
    }
    return identity;
}

static void test_page_evidence_prewarm()
{
    Fixture fixture(1440u);
    auto& runtime = fixture.runtime;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        fixture.source.root_count, false, kGpuPaintMemoryFallbackBudgetBytes, true, true);
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    require(gpu_paint_persistent_hierarchy_working_prewarm(runtime, fixture.source.root_count,
        options, report, fixture.source.owner_resident_bytes) == Status::Success, "Page prewarm");
    require(report.journal_record_bytes == sizeof(GpuPaintPersistentHierarchyJournalGpuRecord) &&
        report.journal_index_word_capacity == 0u && report.journal_index_bytes == 0u &&
        report.page_dirty_bitmap_bytes != 0u, "Page prewarm must account only Journal placeholder and dirty bitmap");
    for (const auto* set : {&runtime.ready, &runtime.candidate}) {
        require(set->journal_capacity == 1u &&
            set->dispatch_evidence_layout == GpuPaintDispatchEvidenceLayout::PageDirtyBitmap,
            "Page prewarm must never inherit small-model full Journal capacity");
        std::vector<uint32_t> bitmap(set->dispatch_evidence_word_capacity, UINT32_MAX);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, set->dispatch_evidence_ssbo);
        glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
            GLsizeiptr(bitmap.size() * sizeof(uint32_t)), bitmap.data());
        require(std::all_of(bitmap.begin(), bitmap.end(), [](uint32_t word) { return word == 0u; }),
            "Page dirty bitmap must start clear, not with Journal's invalid-ordinal sentinel");
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // A still-unbound runtime may be prewarmed again without Page authority.
    options.page_native_fast_path = false;
    options.defer_journal_allocation = true;
    require(gpu_paint_persistent_hierarchy_working_prewarm(runtime, fixture.source.root_count,
        options, report, fixture.source.owner_resident_bytes) == Status::Success,
        "changing unused prewarm policy must retire its old evidence allocations");
    for (const auto* set : {&runtime.ready, &runtime.candidate})
        require(set->cow_override_ssbo != 0u && set->journal_ssbo == 0u &&
            set->journal_control_ssbo == 0u && set->dispatch_evidence_ssbo == 0u,
            "deferred prewarm must release old placeholder and bitmap while retaining COW");
    require(report.journal_record_bytes == 0u && report.journal_control_bytes == 0u &&
        report.journal_index_bytes == 0u && report.page_dirty_bitmap_bytes == 0u &&
        glGetError() == GL_NO_ERROR, "deferred prewarm statistics and GL state");
}

void test_working_archive_runtime(GLuint program)
{
    test_page_evidence_prewarm();
    // The existing end-to-end Journal/Store checks below prove lazy allocation
    // still produces the exact hierarchy and supports checkpoint/Undo/Redo.
    run(program, 1440u, 8u, 0u, true, false, false, false, true);
    const auto checkpoint_reference = test_private_pin_pressure(program);
    require(test_private_pin_pressure(program, true) == checkpoint_reference,
        "host-pressure recovery must match the unpressured checkpoint's complete Page semantics");
    (void)test_private_pin_pressure(program, true, true);
    test_compact_journal_cold_start(program, false);
    test_compact_journal_cold_start(program, true);
    (void)height_snapshot(program, false, false, true);
    for (bool erase : {false, true}) {
        (void)height_snapshot(program, erase, false, false, 64u);
        const auto flat_height = height_snapshot(program, erase, true, false, 22u, true, true);
        const auto indexed_height = height_snapshot(program, erase, true, false, 22u, true);
        require(flat_height == indexed_height, "fenced checkpoint must preserve exact paint/erase journal results");
        const auto reference_height = height_snapshot(program, erase, true, false, 22u, false);
        require(indexed_height == reference_height,
            "indexed incremental height paint/erase changed exact interval output");
        test_compact_journal_cold_start(program, erase, 64u);
    }
    {
        GpuPaintPersistentHierarchyWorkingRuntime runtime;
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        const auto options = gpu_paint_persistent_hierarchy_working_options_for_source(8461756u, false);
        // Admission-only fixture: external bytes model the existing GL owner;
        // rejection must happen before any preferred warmup allocation.
        require(gpu_paint_persistent_hierarchy_working_prewarm(runtime, 8461756u,
            options, report, 806476832u) == Status::AdmissionRejected,
            "prewarm must include the recorded single-image owner");
        require(report.residency_budget_exceeded &&
            gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == 0u,
            "rejected preferred warmup must not leave allocations for the first stroke");
        gpu_paint_persistent_hierarchy_working_release(runtime);
    }
    run(program, 1440, 16);
    run(program, 8461756, 8);
    run(program, 1440, 4, 128);
    run(program, 1440, 8, 0, true);
    run(program, 1440, 8, 0, true, true);
    run(program, 1440, 8, 0, true, false, true);
    run(program, 1440, 8, 0, true, false, false, true); // region COW/checkpoints/Store/Undo/Redo
    run(program, 8461756, 8, 0, true);
}

// Optional real-mesh integration, invoked explicitly with an STL path and band
// position fraction. Uses production height input, work shader, archive,
// private-next preparation and Store/history publication, without UI automation.
static void test_height_mesh_runtime_impl(GLuint program, const char* stl, double fraction)
{
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    uint32_t facets = 0;
    {
        TriangleMesh mesh;
        require(mesh.ReadSTLFile(stl), "load real STL");
        facets = uint32_t(mesh.its.indices.size());
        MeshChunkTree tree;
        tree.build_from_mesh(mesh, PaintChunkBuildParams{});
        const auto bounds = tree.mesh_bbox();
        GpuPaintStrokeBrushSample sample;
        sample.cursor_type = TriangleSelector::HEIGHT_RANGE;
        sample.radius = 8.f; sample.state_value = 3;
        sample.p0 = Vec3f(0, 0, float(bounds.min.z() + fraction * (bounds.max.z() - bounds.min.z())));
        auto metric = make_surface_paint_transform_metric(Transform3d::Identity());
        GpuPaintPersistentHierarchyWorkingSegment segment;
        GpuPaintPersistentHierarchySegmentBuildReport input_report;
        require(gpu_paint_build_height_range_segment(mesh, tree, metric, sample,
            surface_paint_default_precision_contract(), segment, input_report) ==
            GpuPaintPersistentHierarchySegmentBuildStatus::Success, "real height input");
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
        GpuPaintHeightRangeBatchReport batch_report;
        require(gpu_paint_partition_height_range_segment(std::move(segment), batches,
            kGpuPaintHeightRangeRootsPerBatch, kGpuPaintHeightRangeWorkPerBatch, &batch_report), "real height partition");
        GpuPaintPersistentHierarchyWorkingReport wire_report;
        for (const auto& batch : batches)
            require(gpu_paint_append_persistent_hierarchy_working_wire(batch, sample.state_value, facets,
                wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success, "real height wire");
        std::cout << "Real mesh facets=" << facets << " height=8 lower=" << sample.p0.z()
            << " roots=" << batch_report.root_count << " batches=" << batches.size() << '\n';
    }
    const auto started = std::chrono::steady_clock::now();
    auto last_progress = started;
    Fixture fixture(facets);
    auto& runtime = fixture.runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    require(gpu_paint_persistent_hierarchy_working_begin(runtime, fixture.source, 1, 1, 1, 7, report) == Status::Success, "real begin");
    const auto& budget = gpu_paint_host_resource_budget();
    gpu_paint_refresh_host_memory_budget("manual_archive_fixture", runtime.stroke_id);
    GpuPaintSparseHierarchyStoreOwner owner;
    SurfacePaintRevision revision;
    revision.mesh_revision = revision.domain_revision = revision.commit_revision = 1;
    SurfacePaintSparseStructuralStore baseline_store;
    require(SurfacePaintSparseStructuralStore::build(revision, budget.hierarchy_nodes,
        SurfacePaintSparseHierarchy{}, baseline_store) == SurfacePaintSparseStructuralStoreStatus::Applied, "real baseline");
    owner.store = std::move(baseline_store); owner.initialized = true; owner.facet_count = facets;
    revision.stroke_id = 7;
    require(gpu_paint_persistent_hierarchy_working_begin_private_next_store(runtime, owner.store.hierarchy_shared(),
        revision, facets, budget.hierarchy_nodes, owner), "real private-next begin");
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(facets, true);
    const auto total_segments = wire.segments.size();
    const auto deadline = started + std::chrono::minutes(15);
    uint32_t checkpoints = 0;
    for (;;) {
        require(std::chrono::steady_clock::now() < deadline, "real height timeout");
        auto status = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
        if (report.admission_reason != GpuPaintPersistentHierarchyWorkingAdmissionReason::None)
            std::cout << "Real admission=" << gpu_paint_persistent_hierarchy_working_admission_reason_name(report.admission_reason) << '\n';
        check_status(status, "real poll");
        if (report.cow_checkpoint_published) {
            ++checkpoints;
            const auto remove = runtime.ready.applied_segment_count > 1 ? runtime.ready.applied_segment_count - 1 : 0;
            if (remove) {
                GpuPaintPersistentHierarchyWorkingWire suffix;
                GpuPaintPersistentHierarchyWorkingWireAppendState suffix_append;
                GpuPaintPersistentHierarchyWorkingReport compact_report;
                require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(wire, append, remove, facets,
                    suffix, suffix_append, compact_report) == GpuPaintPersistentHierarchyWorkingStatus::Success, "real compact wire");
                require(gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(runtime, wire, suffix, remove,
                    compact_report.compacted_root_record_count, 1, report) == Status::Success, "real rebase wire");
                wire = std::move(suffix); append = std::move(suffix_append);
            }
        }
        if (runtime.ready.publication_verified && !runtime.ready.continuation_pending &&
            runtime.ready.applied_segment_count == wire.segments.size() && !runtime.candidate.dispatch_pending) break;
        status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1, options, report);
        if (report.admission_reason != GpuPaintPersistentHierarchyWorkingAdmissionReason::None)
            std::cout << "Real admission=" << gpu_paint_persistent_hierarchy_working_admission_reason_name(report.admission_reason) << '\n';
        check_status(status, "real dispatch");
        const auto now = std::chrono::steady_clock::now();
        if (now - last_progress > std::chrono::seconds(10)) {
            const auto memory = surface_paint_host_memory().stats();
            std::cout << "Real progress=" << runtime.wire_base_segment_count + runtime.ready.applied_segment_count
                << '/' << total_segments << " checkpoints=" << checkpoints << " host=" << memory.used_bytes
                << " peak=" << memory.peak_bytes << " budget=" << memory.limit_bytes << '\n';
            last_progress = now;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    GpuPaintPersistentHierarchyWorkingJournalReadback journal;
    for (;;) {
        require(std::chrono::steady_clock::now() < deadline, "real finalization timeout");
        const auto status = gpu_paint_persistent_hierarchy_working_readback_latest_journal(runtime, journal, report);
        check_status(status, "real finalization");
        if (status == Status::Success) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    require(journal.private_next_store_ready, "real height fell back to full raw replay");
    SurfacePaintHierarchySnapshot before, after;
    SurfacePaintSparseStructuralIdentity before_id, after_id;
    std::shared_ptr<const SurfacePaintSparseHierarchy> hierarchy;
    std::vector<SurfacePaintCellKey> touched, physical;
    GpuPaintPersistentHierarchyPrivateNextStoreReport receipt;
    GpuPaintSparseHierarchyStoreCandidate candidate;
    GpuPaintSparseHierarchyStorePrepareReport preparation;
    require(gpu_paint_persistent_hierarchy_working_take_private_next_store(runtime, journal,
        before, before_id, after, after_id, hierarchy, touched, physical, receipt, candidate, preparation), "real take");
    require(candidate.ready, "real publication not prepared");
    require(gpu_paint_publish_sparse_hierarchy_store_candidate(owner, candidate, 2) ==
        GpuPaintSparseHierarchyStoreBridgeStatus::Published && owner.store.identity() == after_id, "real atomic publication");
    require(gpu_paint_persistent_hierarchy_working_qualify_latest(runtime, 1, after_id,
        journal.private_next_store_transaction_hash), "real qualify");
    require(gpu_paint_persistent_hierarchy_working_commit_journal_transaction(runtime, journal,
        journal.private_next_store_transaction_hash, 2), "real commit journal receipt");
    require(owner.store.undo() == SurfacePaintSparseStructuralStoreStatus::Applied && owner.store.identity() == before_id, "real undo");
    require(owner.store.redo() == SurfacePaintSparseStructuralStoreStatus::Applied && owner.store.identity() == after_id, "real redo");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    std::cout << "Real height commit/undo/redo passed nodes=" << after.nodes.size() << " records=" << receipt.applied_record_count
        << " checkpoints=" << checkpoints << " elapsed_ms=" << elapsed << " peak_bytes=" << surface_paint_host_memory().stats().peak_bytes << '\n';
}

void test_height_mesh_runtime(GLuint program, const char* stl, double fraction)
{
    const auto before = surface_paint_host_memory().stats().used_bytes;
    test_height_mesh_runtime_impl(program, stl, fraction);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (surface_paint_host_memory().stats().used_bytes > before && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const auto after = surface_paint_host_memory().stats().used_bytes;
    require(after <= before, "real runtime/Store/history destruction retained counted host allocations");
    std::cout << "Real host release passed before=" << before << " after=" << after << '\n';
}
