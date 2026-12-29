#include "slic3r/GUI/GpuSurfacePaint/Integration/StrokeQueue.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/FinalizationPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/PageRecoveryPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintGeometry.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintCoverage.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PendingPreviewBounds.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/FrameCacheDepthPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PendingTrianglePreview.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/QueueFailure.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/PaintDisplayFeedback.hpp"
#include <limits>
#include <random>
#include <iostream>
#include <stdexcept>
using namespace Slic3r;
using namespace Slic3r::GUI;
static void require(bool value, const char* text) { if (!value) throw std::runtime_error(text); }
static GpuPaintQueuedStroke stroke(uint32_t target) {
    GpuPaintQueuedStroke s; s.target = target; s.object_id = 10; s.volume_id = 11; s.mesh_idx = 0; s.mesh_revision = 1; return s;
}
static GpuPaintStrokeBrushSample sample(uint32_t target) {
    GpuPaintStrokeBrushSample s; s.cursor_type = TriangleSelector::CIRCLE; s.state_value = target; s.radius = 1.f; s.dir = Vec3f::UnitZ(); return s;
}
static void check_clear_all_recovery_wait()
{
    auto archive = CanonicalPageSource::create_default(4u, SurfacePaintState::Inherited);
    const SurfacePaintRevision revision{1u, 2u, 3u, 4u};
    const auto predecessor = GpuPaintCanonicalPageBaseline::from_implicit_default(archive, revision);
    auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(predecessor.valid() && GpuPaintCanonicalPageReceipt::prepare_clear_all(
        {1u, 2u, 4u, 5u}, predecessor.semantic_identity, *receipt) ==
            GpuPaintTerminalPageCandidateStatus::Prepared, "prepare Clear recovery predecessor");
    GpuPaintStrokeQueue queue;
    auto clear = std::make_shared<GpuPaintQueuedStroke>(stroke(0u));
    clear->operation = GpuPaintOperationKind::ClearAll;
    clear->clear_all_receipt = receipt;
    clear->clear_all_cold_waiting = true;
    clear->sealed = true;
    queue.pending.push_back(clear);
    const auto valid = [&](const GpuPaintCanonicalPageBaseline& installed,
                           const GpuPaintCanonicalPageBaseline& current,
                           bool recovered = true, bool ready = true,
                           bool fault = false, bool broken = false,
                           const GpuPaintClearAllPrivateResidencyWait& preparation = {}) {
        return gpu_paint_clear_all_recovery_wait_valid(queue, 0, installed, current,
            1u, 2u, 4u, recovered, ready, true, fault, broken, preparation);
    };
    require(valid(predecessor, predecessor), "healthy exact Clear cold wait is provisional, not a failed preview");
    require(!valid(predecessor, predecessor, false) && !valid(predecessor, predecessor, true, false) &&
            !valid(predecessor, predecessor, true, true, true) &&
            !valid(predecessor, predecessor, true, true, false, true),
        "failed recovery, residency, lookup or authority cannot suppress a warning");
    auto changed = predecessor;
    ++changed.revision.commit_revision;
    require(!valid(changed, changed) && !valid(predecessor, changed), "a Clear receipt cannot certify another predecessor revision");
    changed = GpuPaintCanonicalPageBaseline::from_implicit_default(
        CanonicalPageSource::create_default(4u, SurfacePaintState::Inherited), revision);
    require(changed.valid() && !valid(changed, predecessor),
        "equal semantic values cannot prove the installed owner/backing");
    require(!gpu_paint_clear_all_recovery_wait_valid(queue, 0, predecessor, predecessor,
        1u, 2u, 4u, true, true, false, false, false), "inactive authority cannot use the wait exemption");
    for (const auto operation : {GpuPaintOperationKind::Brush,
            GpuPaintOperationKind::Fill, GpuPaintOperationKind::GapFill}) {
        clear->operation = operation;
        require(!valid(predecessor, predecessor), "unrelated pending operations cannot use the Clear wait exemption");
    }
    clear->operation = GpuPaintOperationKind::ClearAll;
    clear->clear_all_cold_waiting = false;
    require(!valid(predecessor, predecessor), "ordinary queued Clear is not a cold-history wait");
    // The actual ordinary Clear path keeps its exact predecessor installed
    // while an independently owned target facade verifies metadata. It does
    // not start a cold-history worker or grant a complete-frame receipt.
    GpuPaintClearAllPrivateResidencyWait preparation;
    preparation.staged = GpuPaintCanonicalPageBaseline::from_receipt(receipt, receipt->revision());
    preparation.prepared_or_pending = preparation.same_current_owner = true;
    const auto preparing = [&](const GpuPaintClearAllPrivateResidencyWait& state) {
        return valid(predecessor, predecessor, true, true, false, false, state);
    };
    require(preparation.staged.valid() && preparing(preparation),
        "ordinary queued Clear may display only its exact healthy predecessor during real metadata preparation");
    auto wrong_preparation = preparation;
    wrong_preparation.prepared_or_pending = false;
    require(!preparing(wrong_preparation), "missing/rejected private metadata cannot hide a real display failure");
    wrong_preparation = preparation; wrong_preparation.same_current_owner = false;
    require(!preparing(wrong_preparation), "another canonical owner cannot qualify an ordinary Clear wait");
    wrong_preparation = preparation; wrong_preparation.staged = {};
    require(!preparing(wrong_preparation), "missing private baseline is not residency preparation");
    for (const auto member : {&SurfacePaintRevision::mesh_revision, &SurfacePaintRevision::domain_revision,
            &SurfacePaintRevision::commit_revision, &SurfacePaintRevision::stroke_id}) {
        wrong_preparation = preparation; ++(wrong_preparation.staged.revision.*member);
        require(!preparing(wrong_preparation), "every private Clear revision field is bound to its receipt");
    }
    for (const auto member : {&GpuPaintPageSemanticIdentityV2::visible_hash,
            &GpuPaintPageSemanticIdentityV2::structure_hash, &GpuPaintPageSemanticIdentityV2::logical_node_count}) {
        wrong_preparation = preparation; ++(wrong_preparation.staged.semantic_identity.*member);
        require(!preparing(wrong_preparation), "every private Clear semantic field is bound to its receipt");
    }
    wrong_preparation = preparation; ++wrong_preparation.staged.root_count;
    require(!preparing(wrong_preparation), "private candidate root count mismatch");
    wrong_preparation = preparation; wrong_preparation.staged.default_state = SurfacePaintState::Inherited;
    require(!preparing(wrong_preparation), "private candidate default mismatch");
    wrong_preparation = preparation; ++wrong_preparation.staged.version;
    require(!preparing(wrong_preparation), "private candidate version mismatch");
    wrong_preparation = preparation; wrong_preparation.staged.receipt.reset();
    require(!preparing(wrong_preparation), "private candidate receipt is mandatory");
    auto foreign_receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_clear_all(receipt->revision(), predecessor.semantic_identity,
        *foreign_receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "foreign equivalent Clear fixture");
    wrong_preparation = preparation;
    wrong_preparation.staged = GpuPaintCanonicalPageBaseline::from_receipt(foreign_receipt, foreign_receipt->revision());
    require(wrong_preparation.staged.valid() && !preparing(wrong_preparation),
        "an equivalent private Clear under another immutable receipt is not this queued transaction");
    wrong_preparation = preparation; wrong_preparation.staged.archive.reset();
    require(!preparing(wrong_preparation), "private candidate archive is mandatory");
    wrong_preparation = preparation; wrong_preparation.staged.canonical_source.reset();
    require(!preparing(wrong_preparation), "private candidate canonical source is mandatory");
    require(!valid(predecessor, predecessor, false, true, false, false, preparation) &&
        !valid(predecessor, predecessor, true, false, false, false, preparation) &&
        !valid(predecessor, predecessor, true, true, true, false, preparation) &&
        !valid(predecessor, predecessor, true, true, false, true, preparation),
        "exact candidate cannot excuse failed recovery, old residency, lookup faults or broken authority");
    clear->sealed = false; require(!preparing(preparation), "unsealed Clear input cannot qualify"); clear->sealed = true;
    clear->cpu_only = true; require(!preparing(preparation), "CPU input cannot qualify a GPU Clear wait"); clear->cpu_only = false;
    queue.capturing = 999u; require(!preparing(preparation), "active queued pointer input cannot qualify"); queue.capturing = 0u;
    queue.executing = 999u; require(!preparing(preparation), "another queue executor cannot qualify"); queue.executing = 0u;
    clear->operation = GpuPaintOperationKind::Brush;
    require(!preparing(preparation), "a private Clear target cannot qualify another queued operation");
    clear->operation = GpuPaintOperationKind::ClearAll;
    clear->authority_committed = true;
    require(!preparing(preparation), "published target cannot keep displaying its old predecessor as a wait");
    clear->authority_committed = false;
    require(!valid(changed, predecessor, true, true, false, false, preparation),
        "real candidate cannot qualify a stale or foreign installed predecessor");
    std::cout << "PASS clear_all_private_metadata_wait_exact_predecessor negative_tuple_owner_fault_checks=1\n";
    clear->clear_all_cold_waiting = true;
    clear->authority_committed = true;
    require(!valid(predecessor, predecessor), "published Clear must recover its target instead of exempting its predecessor");
    clear->authority_committed = false;
    queue.failed = true;
    require(!valid(predecessor, predecessor), "failed queue retains the real warning path");
    queue.failed = false;
    clear->mesh_idx = 1;
    require(!valid(predecessor, predecessor), "healthy sibling mesh cannot hide the affected preview warning");
}
static void check_region_recovery_wait()
{
    const auto predecessor = GpuPaintCanonicalPageBaseline::from_implicit_default(
        CanonicalPageSource::create_default(4u, SurfacePaintState::Material1), {1u, 2u, 3u, 4u});
    auto edit = std::make_shared<GpuPaintRegionEdit>();
    edit->base_revision = predecessor.revision;
    edit->validated_source_facets = 4u;
    GpuPaintRegionCell cell; cell.key.facet_id = 0u; cell.target = 3u;
    edit->cells.push_back(cell);
    const auto result = gpu_paint_prepare_page_region_edit(predecessor, *edit, {1u, 2u, 4u, 9u}, {});
    require(result.status == GpuPaintTerminalPageCandidateStatus::Prepared && result.receipt,
        "production Fill must prepare a private receipt");
    GpuPaintRegionPrivateResidencyWait preparation;
    preparation.staged = GpuPaintCanonicalPageBaseline::from_receipt(result.receipt, result.receipt->revision());
    preparation.prepared_receipt = result.receipt;
    preparation.prepared_or_pending = preparation.same_current_owner = true;
    GpuPaintStrokeSession session;
    session.active = true; session.mesh_idx = 0; session.stroke_id = 9u;
    session.mesh_revision = 1u; session.domain_revision = 2u; session.base_commit_revision = 3u;
    session.working_operation = GpuPaintWorkingOperation::RegionCells;
    session.persistent_hierarchy_page_native_fast_path = true;
    session.authority_page_baseline = predecessor;
    GpuPaintStrokeQueue queue;
    auto fill = std::make_shared<GpuPaintQueuedStroke>(stroke(3u));
    fill->id = 11u; fill->preview_owner_stroke_id = 9u;
    fill->operation = GpuPaintOperationKind::Fill;
    fill->sealed = fill->region_progress_enabled = true; fill->region_members = edit;
    queue.pending.push_back(fill); queue.executing = 11u;
    const auto valid = [&](const GpuPaintRegionPrivateResidencyWait& candidate) {
        return gpu_paint_region_recovery_wait_valid(queue, session, 9u, predecessor, predecessor, candidate);
    };
    require(valid(preparation), "exact private Fill wait supports distinct queue and stroke IDs");
    fill->operation = GpuPaintOperationKind::GapFill;
    require(!valid(preparation), "Gap Fill does not enter the private Page Region job");
    fill->operation = GpuPaintOperationKind::Fill;
    auto wrong = preparation; wrong.prepared_or_pending = false;
    require(!valid(wrong), "rejected residency is not a private wait");
    wrong = preparation; wrong.same_current_owner = false;
    require(!valid(wrong), "foreign owner cannot qualify");
    wrong = preparation; wrong.prepared_receipt.reset();
    require(!valid(wrong), "unfinished or rejected worker cannot qualify");
    wrong = preparation; wrong.staged.receipt.reset();
    require(!valid(wrong), "private candidate must retain the exact receipt");
    for (const auto member : {&SurfacePaintRevision::mesh_revision, &SurfacePaintRevision::domain_revision,
            &SurfacePaintRevision::commit_revision, &SurfacePaintRevision::stroke_id}) {
        wrong = preparation; ++(wrong.staged.revision.*member);
        require(!valid(wrong), "private Fill target binds every revision field");
    }
    wrong = preparation; ++wrong.staged.semantic_identity.structure_hash;
    require(!valid(wrong), "private Fill semantic identity must match its receipt");
    auto foreign = predecessor;
    foreign = GpuPaintCanonicalPageBaseline::from_implicit_default(
        CanonicalPageSource::create_default(4u, SurfacePaintState::Material1), predecessor.revision);
    require(!gpu_paint_region_recovery_wait_valid(queue, session, 9u, foreign, predecessor, preparation),
        "equivalent but foreign installed Page cannot qualify");
    session.authority_page_baseline = foreign;
    require(!valid(preparation), "session must retain this exact predecessor");
    session.authority_page_baseline = predecessor;
    require(!gpu_paint_region_recovery_wait_valid(queue, session, 11u, predecessor, predecessor, preparation),
        "finalization is bound to stroke ID, not queue ID");
    fill->preview_owner_stroke_id = 10u; require(!valid(preparation), "wrong preview owner"); fill->preview_owner_stroke_id = 9u;
    fill->mesh_idx = 1; require(!valid(preparation), "sibling mesh cannot qualify"); fill->mesh_idx = 0;
    fill->sealed = false; require(!valid(preparation), "unsealed input cannot qualify"); fill->sealed = true;
    fill->cpu_only = true; require(!valid(preparation), "CPU input cannot qualify"); fill->cpu_only = false;
    fill->authority_committed = true; require(!valid(preparation), "published target must replace its predecessor"); fill->authority_committed = false;
    fill->operation = GpuPaintOperationKind::Brush; require(!valid(preparation), "other tools cannot qualify"); fill->operation = GpuPaintOperationKind::Fill;
    queue.executing = 12u; require(!valid(preparation), "foreign executor cannot qualify"); queue.executing = 11u;
    queue.capturing = 12u; require(!valid(preparation), "ongoing capture cannot qualify"); queue.capturing = 0u;
    queue.failed = true; require(!valid(preparation), "failed queue cannot qualify"); queue.failed = false;
    session.persistent_hierarchy_working_failed = true;
    require(!valid(preparation), "failed Working cannot qualify");
    std::cout << "PASS region_private_metadata_wait_exact_predecessor negative_tuple_owner_checks=1\n";
}
static void check_committed_display_preparation()
{
    for (const auto state : {GpuPaintFinalizationState::Idle,
            GpuPaintFinalizationState::Draining, GpuPaintFinalizationState::CommitQueued,
            GpuPaintFinalizationState::PreparingCommittedDisplay,
            GpuPaintFinalizationState::ModelUpdateQueued,
            GpuPaintFinalizationState::ModelUpdateDispatchQueued}) {
        require(gpu_paint_finalization_can_tick(state) ==
                (state == GpuPaintFinalizationState::Draining ||
                 state == GpuPaintFinalizationState::PreparingCommittedDisplay),
            "cleaned-up display preparation needs its own coordinator without polling retired Working");
        require(gpu_paint_finalization_accepts_complete_frame(state) ==
                (state == GpuPaintFinalizationState::ModelUpdateQueued),
            "an early complete/provisional display must not publish Model or Undo during preparation");
        const bool waiting_for_display = state == GpuPaintFinalizationState::PreparingCommittedDisplay ||
            state == GpuPaintFinalizationState::ModelUpdateQueued;
        require(gpu_paint_finalization_undo_waits_for_display(state) == waiting_for_display &&
            gpu_paint_finalization_needs_durable_history(state) ==
                (waiting_for_display || state == GpuPaintFinalizationState::ModelUpdateDispatchQueued),
            "published preparation must retain Undo and participate in forced-close durability");
        if (state == GpuPaintFinalizationState::Draining || state == GpuPaintFinalizationState::CommitQueued)
            require(gpu_paint_finalization_undo_waits_for_display(state, true, false) &&
                    gpu_paint_finalization_needs_durable_history(state, true, false),
                "atomic Page prepublication must retain Undo before the cleanup callback changes enum state");
    }

    SurfacePaintRevision revision;
    revision.mesh_revision = 1u; revision.domain_revision = 2u;
    revision.commit_revision = 13u; revision.stroke_id = 13u;
    GpuPaintPageSemanticIdentityV2 identity;
    identity.version = kGpuPaintPageSemanticIdentityVersion;
    identity.root_count = 100u; identity.default_state = 0u;
    identity.chunk_roots = kGpuPaintPageSemanticChunkRoots;
    identity.visible_hash = 123u; identity.structure_hash = 456u;
    identity.logical_node_count = 100u;
    const auto matches = [&](const SurfacePaintRevision& current,
                             const GpuPaintPageSemanticIdentityV2& value, uint64_t receipt_serial) {
        return gpu_paint_committed_display_target_matches(revision, identity, 89u,
            current, value, receipt_serial);
    };
    require(matches(revision, identity, 89u), "published target must survive Working cleanup as scalar proof");
    for (const auto member : {&SurfacePaintRevision::mesh_revision,
            &SurfacePaintRevision::domain_revision, &SurfacePaintRevision::commit_revision,
            &SurfacePaintRevision::stroke_id}) {
        auto changed = revision; ++(changed.*member);
        require(!matches(changed, identity, 89u), "another mesh/domain/commit/stroke must reject the preparation target");
    }
    for (const auto member : {&GpuPaintPageSemanticIdentityV2::visible_hash,
            &GpuPaintPageSemanticIdentityV2::structure_hash, &GpuPaintPageSemanticIdentityV2::logical_node_count}) {
        auto changed = identity; ++(changed.*member);
        require(!matches(revision, changed, 89u), "equal revisions cannot certify a different Page value");
    }
    require(!matches(revision, identity, 88u) && !matches(revision, identity, 90u) &&
        !gpu_paint_committed_display_target_matches(revision, identity, 0u, revision, identity, 0u) &&
        !gpu_paint_committed_display_target_matches(revision, {}, 89u, revision, {}, 89u),
        "missing/stale receipts must terminate preparation rather than acknowledge or wait forever");

    GpuPaintStrokeQueue queue;
    require(queue.begin(stroke(4u), sample(4u)), "initial brush acceptance"); queue.seal();
    const auto committed = queue.pending.front(); queue.executing = committed->id;
    require(queue.begin(stroke(0u), sample(0u)), "queued erase acceptance"); queue.seal();
    const auto packed_revision = queue.revision;
    require(queue.mark_authority_committed(committed->id) && queue.revision != packed_revision &&
        !committed->needs_input_preview() && queue.pending.back()->needs_input_preview(),
        "cleanup must invalidate only the published footprint before compact preparation");
    require(queue.begin(stroke(3u), sample(3u)) && queue.append(sample(3u)),
        "accepted successor input must remain appendable during display preparation"); queue.seal();
    require(queue.authority_pending_count() == 2u && queue.pending.size() == 3u &&
        queue.pending[1]->target == 0u && queue.pending.back()->target == 3u,
        "provisional composition must retain erase then later paint in accepted order");
    require(queue.undo_waiting() && queue.redo_waiting() &&
        !committed->needs_input_preview() && queue.pending.back()->needs_input_preview(),
        "waiting Undo/Redo must preserve successor input without resurrecting committed input");
    require(queue.complete(committed->id) && queue.pending.front()->target == 0u &&
        queue.pending.back()->samples.size() == 2u,
        "complete-frame publication may retire its queue owner only, preserving all later input");

    GpuPaintStrokeQueue single;
    require(single.begin(stroke(4u), sample(4u)), "seed single published Undo target"); single.seal();
    const auto target = single.pending.front(); single.executing = target->id;
    require(single.mark_authority_committed(target->id) && !single.undo_waiting(),
        "published executor cannot be cancelled as waiting input");
    single.published_undo_pending = true;
    const auto retained_revision = single.revision;
    require(!single.begin(stroke(0u), sample(0u)) && !single.undo_waiting() && !single.redo_waiting() &&
            single.pending.size() == 1u && single.pending.front() == target &&
            target->authority_committed && single.revision == retained_revision,
        "one delayed Undo must retain its published target without accepting or replaying later input");
    require(single.complete(target->id) && single.pending.empty() && single.published_undo_pending &&
            !single.begin(stroke(0u), sample(0u)),
        "snapshot completion must retain the input gate until ordinary Undo resumes on the next GUI callback");
    single.published_undo_pending = false;
    require(single.begin(stroke(3u), sample(3u)), "input resumes after the deferred history request");
    single.published_undo_pending = true; single.clear();
    require(!single.published_undo_pending && single.begin(stroke(0u), sample(0u)),
        "forced reset must cancel the delayed history request and its input gate");
}

static void check_page_resource_admission()
{
    const auto authority = resolve_gpu_paint_path(gpu_paint_authority_path_config(), true, true);
    const auto page_only = apply_gpu_paint_stroke_resource_admission(authority, false, true);
    require(gpu_paint_path_uses_page_authority(page_only) && !page_only.downgraded,
        "Page admission must not require an unused legacy Shadow pool");
    const auto legacy_only = apply_gpu_paint_stroke_resource_admission(authority, true, false);
    require(legacy_only.downgraded && !gpu_paint_uses_working_commit_evidence(legacy_only),
        "legacy resources cannot qualify a Page session after a mode change");
    auto legacy_sparse = gpu_paint_legacy_resolved_path();
    legacy_sparse.render = RenderBackend::SparsePreview;
    require(apply_gpu_paint_stroke_resource_admission(legacy_sparse, false, true).downgraded,
        "Page resources cannot qualify the separate legacy sparse display layout");
    require(!apply_gpu_paint_stroke_resource_admission(legacy_sparse, true, false).downgraded,
        "legacy sparse admission must still use its own real allocation");

    GpuPaintMemoryBudget budget;
    budget.selected = true;
    budget.telemetry.compute_supported = true;
    budget.budget_bytes = 1024u;
    require(gpu_paint_page_resource_admission_supported(true, budget), "valid Page device and budget");
    require(!gpu_paint_page_resource_admission_supported(false, budget),
        "memory headroom must not override missing required GL capabilities");
    budget.selected = false;
    require(!gpu_paint_page_resource_admission_supported(true, budget), "unselected budget cannot admit Page input");
    budget.selected = true; budget.budget_bytes = 0u;
    require(!gpu_paint_page_resource_admission_supported(true, budget), "zero budget is real memory pressure");
    budget.budget_bytes = 1024u; budget.telemetry.compute_supported = false;
    require(!gpu_paint_page_resource_admission_supported(true, budget), "unsupported device cannot borrow a grant");

    GpuPaintMeshResources owner;
    owner.initialized = owner.page_native_resources = true;
    owner.mesh_idx = 0; owner.mesh_revision = 2u; owner.domain_revision = 3u;
    owner.source_facet_count = 7u;
    owner.source_position_buffer = 11u; owner.source_facet_index_buffer = 12u;
    owner.source_facet_normal_ssbo = 13u;
    owner.source_position_tbo_texture = 21u; owner.source_facet_index_tbo_texture = 22u;
    owner.source_facet_normal_tbo_texture = 23u;
    GpuPaintStrokeMeshResources borrowed;
    borrowed.page_native_resources = true; borrowed.owns_static_mesh_buffers = false;
    borrowed.mesh_idx = owner.mesh_idx; borrowed.mesh_revision = owner.mesh_revision;
    borrowed.domain_revision = owner.domain_revision; borrowed.source_facet_count = owner.source_facet_count;
    borrowed.render_mesh_resources = &owner;
    borrowed.sparse_domain = gpu_paint_sparse_borrow_view(owner.sparse_domain);
    borrowed.mesh_vertex_ssbo = owner.source_position_buffer;
    borrowed.mesh_facet_index_ssbo = owner.source_facet_index_buffer;
    borrowed.mesh_facet_normal_ssbo = owner.source_facet_normal_ssbo;
    require(gpu_paint_page_borrowed_geometry_matches(borrowed, owner),
        "Page geometry identity needs no Shadow allocation or dense preview");
    ++owner.mesh_revision;
    require(!gpu_paint_page_borrowed_geometry_matches(borrowed, owner), "rebuilt mesh rejects stale borrowed geometry");
    --owner.mesh_revision; ++owner.source_facet_count;
    require(!gpu_paint_page_borrowed_geometry_matches(borrowed, owner), "partial source root count cannot qualify");
    --owner.source_facet_count; ++owner.source_position_buffer;
    require(!gpu_paint_page_borrowed_geometry_matches(borrowed, owner), "changed GL allocation invalidates borrowed names");
    --owner.source_position_buffer; borrowed.sparse_domain.owner = nullptr;
    require(!gpu_paint_page_borrowed_geometry_matches(borrowed, owner), "missing source owner cannot prove Page seed identity");
    borrowed.sparse_domain = gpu_paint_sparse_borrow_view(owner.sparse_domain);
    owner.page_native_resources = false;
    require(!gpu_paint_page_borrowed_geometry_matches(borrowed, owner), "layout mismatch requires a resource rebuild");
}
static void check_exact_height_sample_reuse()
{
    auto first = sample(4u);
    first.cursor_type = TriangleSelector::HEIGHT_RANGE;
    first.p0 = Vec3f(0.f, 0.f, 2.f);
    auto metric = make_surface_paint_transform_metric(Transform3d::Identity());
    auto same = first;
    same.p0.x() = 30.f;
    same.dir = Vec3f::UnitX();
    same.facet_hint = 99;
    require(gpu_paint_height_samples_equivalent(first, same, metric),
        "height reuse must depend on the exact frozen affine predicate, not hit or camera");
    same.p0.z() = std::nextafter(first.p0.z(), 3.f);
    require(!gpu_paint_height_samples_equivalent(first, same, metric),
        "a sub-micrometre plane change must retain its distinct exact input");
    same = first;
    same.radius = std::nextafter(first.radius, 2.f);
    require(!gpu_paint_height_samples_equivalent(first, same, metric), "changed height cannot be reused");
    same = first; same.state_value = 0u;
    require(!gpu_paint_height_samples_equivalent(first, same, metric), "erase cannot reuse a paint predicate");
    same = first; same.cursor_type = TriangleSelector::CIRCLE;
    require(!gpu_paint_height_samples_equivalent(first, same, metric), "brush input is never height reuse");
    same = first; same.p0.z() = std::numeric_limits<float>::quiet_NaN();
    require(!gpu_paint_height_samples_equivalent(first, same, metric), "non-finite input must still be rejected");
    same = first; metric.valid = false;
    require(!gpu_paint_height_samples_equivalent(first, same, metric), "invalid transform cannot prove reuse");
    Transform3d tilted = Transform3d::Identity();
    tilted.linear()(2, 0) = 0.5;
    metric = make_surface_paint_transform_metric(tilted);
    same = first; same.p0.x() = 4.f;
    require(!gpu_paint_height_samples_equivalent(first, same, metric), "world height must include tilted local axes");
    same.p0.z() = 0.f;
    require(gpu_paint_height_samples_equivalent(first, same, metric), "equal affine centres preserve the integer predicate");
    GpuPaintStrokeSession session;
    session.height_reused_sample_count = 3u;
    session.reset();
    require(session.height_reused_sample_count == 0u, "height reuse state cannot cross a stroke or history branch");
}
static void check_pending_color_prefix()
{
    using Words = std::vector<std::array<float, 4>>;
    const auto words = [](size_t samples) {
        Words result;
        for (size_t first = 0; first < samples; first += 8u) {
            const size_t count = std::min<size_t>(8u, samples-first);
            for (size_t i = first; i < first+count; ++i) {
                const size_t base = result.size(); result.resize(base+kGpuPaintPendingRecordTexels);
                result[base] = {float(i),0,0,1};
                result[base+1u][3] = float(i%3u); // includes erase
            }
            const size_t header = result.size(); result.resize(header+kGpuPaintPendingRecordTexels);
            result[header][3] = float(count); result[header+1u][0] = float(first+count);
            result[header+2u][3] = 3.f;
        }
        return result;
    };
    const size_t invalid = std::numeric_limits<size_t>::max();
    for (size_t count = 1; count <= 160u; ++count) {
        const auto previous = words(count);
        require(gpu_paint_pending_repaint_begin(previous, previous) == previous.size()/kGpuPaintPendingRecordTexels,
            "identical accepted input needs only cached color, no history repaint");
        for (size_t appended : {1u,2u,9u,20u}) {
            const auto current = words(count+appended);
            const size_t first = gpu_paint_pending_repaint_begin(previous, current);
            require(first == ((count-1u)/8u)*9u,
                "appending input must repaint the old tail group across every group boundary");
            require(first < current.size()/kGpuPaintPendingRecordTexels && first <= previous.size()/kGpuPaintPendingRecordTexels,
                "suffix start is outside accepted input");
        }
        auto changed = words(count+1u);
        for (size_t field : {0u,1u,3u,4u,7u}) {
            auto mutation = changed; mutation[field][0] += 1.f;
            require(gpu_paint_pending_repaint_begin(previous, mutation) == invalid,
                "changed position/material/clipping/transform must discard the cached prefix");
        }
        changed[1][3] = 64.f;
        require(gpu_paint_pending_repaint_begin(previous, changed) == invalid,
            "changing an accepted paint/erase label cannot reuse old color");
        require(gpu_paint_pending_repaint_begin(previous, words(count-1u)) == invalid,
            "undo or retirement must not leave stale painted pixels");
    }
    require(gpu_paint_pending_repaint_begin({}, words(1u)) == invalid,
        "empty cache cannot qualify a prefix");
    auto incomplete = words(3u); incomplete.resize(incomplete.size()-kGpuPaintPendingRecordTexels);
    require(gpu_paint_pending_repaint_begin(incomplete, words(4u)) == invalid,
        "ungrouped input cannot define a conservative repaint tail");
}

static void check_pending_triangle_keys()
{
    // Large root/path ids must survive the GL_RGBA32F transport exactly;
    // a single numeric float would silently select a neighbouring Page leaf.
    std::mt19937 random(917u);
    for (uint32_t depth = 0; depth <= 31; ++depth) {
        for (uint32_t target : {0u, 1u, 64u}) for (int i = 0; i != 100; ++i) {
            const std::array<uint32_t, 4> key{uint32_t(random()), uint32_t(random()), uint32_t(random()), depth};
            const std::array<uint32_t,3> trail{uint32_t(random()),uint32_t(random()),uint32_t(random())};
            const auto words = gpu_paint_pending_triangle(key,trail,target);
            const auto decode = [](float lo, float hi) {return uint32_t(lo) | (uint32_t(hi) << 16u);};
            require(decode(words[0][0], words[0][1]) == key[0] &&
                decode(words[0][2], words[0][3]) == key[1] &&
                decode(words[1][0], words[1][1]) == key[2] && uint32_t(words[1][2]) == depth,
                "pending Triangle lost source/path/depth precision in float transport");
            require(decode(words[3][0],words[3][1])==trail[0] && decode(words[3][2],words[3][3])==trail[1] &&
                decode(words[4][0],words[4][1])==trail[2],"pending Triangle lost ancestor descriptors");
            require(words[1][3] == float(target) && words[2][3] == 4.f,
                "pending Triangle changed the paint/erase material or record kind");
        }
    }
}

static void check_pending_cache_and_range_budgets()
{
    GpuPaintMeshResources cache;
    cache.hover_frame_cache_valid = cache.hover_frame_cache_source_surface_depth = true;
    require(!cache.paged_store_residency && cache.committed_frame_cache_is_input_independent(),
        "initial/retained committed caches must survive Pending changes without a paged owner");
    for (bool* dependent : {&cache.hover_frame_cache_legacy_baseline,
            &cache.hover_frame_cache_transient_body, &cache.hover_frame_cache_height_composite}) {
        *dependent = true;
        require(!cache.committed_frame_cache_is_input_independent(),
            "legacy/body/height snapshots must not be retained as committed Pending-independent color");
        *dependent = false;
    }
    cache.hover_frame_cache_source_surface_depth = false;
    require(cache.committed_frame_cache_is_input_independent(),
        "committed baseline retention must not depend on its depth role");
    require(!gpu_paint_frame_cache_depth_role_matches(
            cache.hover_frame_cache_source_surface_depth, true),
        "biased depth cannot match a complete-source draw mode");
    require(!gpu_paint_frame_cache_restores_source_depth(true, true,
            cache.hover_frame_cache_source_surface_depth),
        "biased depth cannot qualify a complete-source cache");
    require(gpu_paint_frame_cache_depth_role_matches(false, false) &&
            gpu_paint_frame_cache_depth_role_matches(true, true) &&
            !gpu_paint_frame_cache_depth_role_matches(true, false),
        "cache depth roles must agree in both directions");
    require(gpu_paint_frame_cache_restores_source_depth(true, true, true) &&
            !gpu_paint_frame_cache_restores_source_depth(false, true, true) &&
            !gpu_paint_frame_cache_restores_source_depth(true, false, true),
        "source-depth proof requires a successful cache and depth restore");
    cache.hover_frame_cache_source_surface_depth = true;
    cache.hover_frame_cache_valid = false;
    require(!cache.committed_frame_cache_is_input_independent(), "an invalid cache must never become valid by retention");

    std::vector<std::pair<int,int>> ranges{{0,3},{6,9},{100,103},{115,118},{200,203}};
    require(gpu_paint_bound_source_ranges(ranges, 3u) == 15u &&
        ranges == std::vector<std::pair<int,int>>{{0,9},{100,118},{200,203}},
        "range pressure must bridge the cheapest gaps and preserve separated footprints");
    ranges.clear();
    for (int i = 0; i < 4200; ++i) ranges.emplace_back(i*6, i*6+3);
    require(gpu_paint_bound_source_ranges(ranges, 4096u) == 312u && ranges.size() == 4096u,
        "crossing the draw-range budget must coalesce conservatively instead of disabling culling");
    size_t range = 0;
    for (int i = 0; i < 4200; ++i) {
        while (range < ranges.size() && ranges[range].second <= i*6) ++range;
        require(range < ranges.size() && ranges[range].first <= i*6 && ranges[range].second >= i*6+3,
            "coalescing must retain every complete source triangle");
    }
    gpu_paint_bound_source_ranges(ranges, 0u);
    require(ranges == std::vector<std::pair<int,int>>{{0,4199*6+3}}, "zero range limit must retain one complete superset");
}

static void check_automatic_failure_discard()
{
    for (bool committed : {false, true}) {
        GpuPaintStrokeQueue queue;
        for (uint32_t target : {1u, 2u, 3u}) {
            require(queue.begin(stroke(target), sample(target)), "create recovery input");
            queue.seal();
        }
        auto owner = queue.pending.front();
        queue.executing = owner->id;
        require(queue.undo_waiting(), "retain old redo input before failure");
        if (committed) require(queue.mark_authority_committed(owner->id), "publish recovery prefix");
        queue.failed = true;
        const auto revision = queue.revision;
        require(queue.discard_uncommitted(committed), "discard failed input without allocating undo history");
        require(queue.failed && !queue.capturing && !queue.published_undo_pending && queue.undone.empty() &&
                queue.revision > revision, "discard cannot prematurely release the recovery barrier");
        require(queue.pending.size() == (committed ? 1u : 0u), "only published prefix may survive recovery");
        if (committed) {
            require(queue.executing == owner->id && queue.pending.front() == owner && owner->authority_committed,
                "successful owner must retain its display/history completion");
            require(queue.complete(owner->id), "successful prefix completes normally after recovery");
        } else require(!queue.executing, "failed executor must be released");
        require(queue.discard_uncommitted(false) && queue.pending.empty(), "duplicate cleanup must be idempotent");
        queue.failed = false;
        require(queue.begin(stroke(4), sample(4)), "recovered queue accepts another stroke");
    }
    GpuPaintStrokeQueue corrupt;
    require(corrupt.begin(stroke(1), sample(1)), "create invalid queue"); corrupt.seal();
    corrupt.pending.front()->authority_committed = true;
    require(!corrupt.discard_uncommitted(false) && corrupt.pending.size() == 1u,
        "never erase a committed owner when executor ownership is inconsistent");
}

static void check_visibility_feedback()
{
    using Kind = GpuPaintQueueFailureKind;
    GpuPaintQueueFailure failure;
    failure.capture("visibility_occluded");
    require(failure.kind() == Kind::VisibilityOccluded, "confirmed occlusion must have its own feedback");
    failure.capture("exact_commit_failed", "visibility_occluded");
    require(failure.kind() == Kind::VisibilityOccluded, "preserve the explicit occlusion detail");
    failure.memory_snapshot_valid = true;
    require(failure.kind() == Kind::HostBudget, "real memory failures must not be hidden by visibility feedback");
    for (const auto reason : {"visibility_occluded_unconfirmed", "visibility_unavailable", "unknown"}) {
        failure.capture(reason);
        require(failure.kind() == Kind::Unknown, "never infer hidden geometry from missing visibility data");
    }

    float px = -1.f, py = -1.f;
    const auto project = [&](double x, double y, double z, double w) {
        return gpu_paint_visibility_screen_point(x, y, z, w, 640.f, 480.f, px, py);
    };
    require(project(0., 0., 0., 1.) && px == 320.f && py == 240.f, "center marker");
    require(project(-1., 1., 1., 2.) && px == 160.f && py == 120.f, "perspective divide and invert Y");
    require(!project(1.1, 0., 0., 1.) && !project(0., -1.1, 0., 1.) && !project(0., 0., -1.1, 1.) &&
            !project(0., 0., 0., 0.) && !project(0., 0., 0., -1.) &&
            !project(std::numeric_limits<double>::quiet_NaN(), 0., 0., 1.) &&
            !project(0., 0., 0., std::numeric_limits<double>::infinity()),
            "markers outside the view or with invalid coordinates must be suppressed");
}

static void check_runtime_failure_notification()
{
    using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
    using Admission = GpuPaintPersistentHierarchyWorkingAdmissionReason;
    using Kind = GpuPaintQueueFailureKind;
    GpuPaintQueueFailure failure;
    for (const auto& [admission, expected] : std::vector<std::pair<Admission, Kind>>{
            {Admission::ResidencyBudget, Kind::MemoryBudget},
            {Admission::ScratchBudget, Kind::MemoryBudget},
            {Admission::HostByteBudget, Kind::MemoryBudget},
            {Admission::HostNodeBudget, Kind::Capacity},
            {Admission::CowCapacity, Kind::Capacity},
            {Admission::DeviceLimit, Kind::Capacity},
            {Admission::PageCachePins, Kind::Capacity},
            {Admission::HeightHistoryLimit, Kind::Capacity},
            {Admission::None, Kind::Unknown},
            {Admission::ScratchLayout, Kind::Unknown},
            {Admission::CheckpointAuthority, Kind::Unknown}}) {
        const auto reason = gpu_paint_hierarchy_runtime_failure_reason(Status::AdmissionRejected, admission);
        failure.capture("exact_commit_failed", gpu_paint_hierarchy_failure_reason_name(reason));
        require(failure.kind() == expected,
            "runtime admission cause must survive the bridge and queue notification capture");
    }
    for (const auto status : {Status::Success, Status::Pending, Status::Paused, Status::Busy, Status::NoCandidate})
        require(gpu_paint_hierarchy_runtime_failure_reason(status, Admission::ResidencyBudget) ==
                GpuPaintHierarchyFailureReason::None,
            "a retryable budget boundary must not become a failed stroke");
    failure.capture("exact_commit_failed", gpu_paint_hierarchy_failure_reason_name(
        gpu_paint_hierarchy_runtime_failure_reason(Status::PublicationRejected, Admission::None)));
    require(failure.kind() == Kind::InvalidData, "validation failure must not be called memory exhaustion");
    failure.capture("exact_commit_failed", gpu_paint_hierarchy_failure_reason_name(
        gpu_paint_hierarchy_runtime_failure_reason(Status::BufferCreateFailed, Admission::None)));
    require(failure.kind() == Kind::GpuExecution, "an unspecified driver allocation error is not proof of OOM");
    failure.memory_snapshot_valid = true;
    require(failure.kind() == Kind::HostBudget, "explicit host rejection retains its memory classification");
    failure.capture("exact_commit_failed", "runtime_admission");
    require(!failure.memory_snapshot_valid && failure.kind() == Kind::Unknown,
        "a later unknown failure must not inherit a previous memory cause");
    failure.capture("exact_commit_failed", "GPU scratch budget exceeded");
    require(failure.kind() == Kind::GpuBudget, "GPU scratch pressure must not advise freeing system RAM");
    failure.capture("exact_commit_failed", "scratch capacity");
    require(failure.kind() == Kind::Capacity, "unspecified scratch capacity is not evidence of low RAM");
    failure.capture("exact_commit_failed", "gpu_allocation_failed");
    require(failure.kind() == Kind::GpuExecution, "an unspecified GPU allocation failure is not evidence of low RAM");
}

int main() try {
    check_visibility_feedback();
    check_runtime_failure_notification();
    {
        using State = PaintDisplayFeedback::State;
        PaintDisplayFeedback display;
        require(display.present(1, 0, true, false) == State::Waiting, "first staging frame is silent");
        require(display.present(1, 950, false, false) == State::Clear, "fast display never warns");
        display.present(1, 1000, true, false);
        require(display.present(1, 2000, true, false) == State::Updating, "persistent base-only frame explains temporary colors");
        require(display.present(1, 2200, true, true) == State::Limited, "confirmed display limit replaces progress");
        require(display.present(1, 2300, true, false) == State::Limited, "partial recovery does not flicker");
        require(display.present(2, 2400, true, false) == State::Waiting, "new project does not inherit a warning");
        require(display.present(2, 2500, false, true) == State::Limited, "CPU display denial is independent of Page staging");
        require(display.present(2, 2600, false, false) == State::Clear, "clear after complete presentation");
        display.present(2, 2700, true, false);
        require(display.present(2, 12700, true, false) == State::Delayed, "do not label long staging as out of memory");
    }
    check_automatic_failure_discard();
    GpuPaintQueueFailure failure;
    failure.capture("exact_commit_failed", "runtime_memory_budget");
    require(failure.kind() != GpuPaintQueueFailureKind::Unknown &&
            failure.kind() != GpuPaintQueueFailureKind::Capacity,
        "confirmed memory budget exhaustion must not become an unknown error or a processing limit");
    for (const auto& item : std::vector<std::pair<const char*, GpuPaintQueueFailureKind>>{
        {"runtime_cow_root_capacity", GpuPaintQueueFailureKind::Capacity},
        {"Page fill joint Host ownership/cap", GpuPaintQueueFailureKind::HostBudget},
        {"bad allocation", GpuPaintQueueFailureKind::Allocation},
        {"Page fill gesture deadline", GpuPaintQueueFailureKind::Timeout},
        {"invalid reciprocal neighbor", GpuPaintQueueFailureKind::Adjacency},
        {"invalid node index", GpuPaintQueueFailureKind::InvalidData},
        {"runtime_admission", GpuPaintQueueFailureKind::Unknown}}) {
        failure.capture("page_fill_rejected", item.first);
        require(failure.kind() == item.second, "notification must classify actual cause, not the generic caller");
    }
    std::string long_detail(1024u, 'x'); failure.capture("sample_rejected", long_detail.c_str());
    require(failure.detail.back() == 0 && failure.detail[510] == 'x', "diagnostic storage is bounded and terminated");
    check_clear_all_recovery_wait();
    check_region_recovery_wait();
    check_committed_display_preparation();
    check_page_resource_admission();
    check_exact_height_sample_reuse();
    check_pending_color_prefix();
    check_pending_triangle_keys();
    check_pending_cache_and_range_budgets();
    // Packed group bounds must retain covered points after shear, mirror and
    // non-uniform scale; an unusable inverse disables candidate culling.
    const BoundingBoxf3 local_mesh(Vec3d(-1e4,-200,-300), Vec3d(1e4,200,300));
    for (double scale : {-4., .01, 1., 12.}) {
        Matrix3d frame;
        frame << scale, .2, 0., 0., 2., -.3, .1, 0., 1.;
        frame = frame.cast<float>().cast<double>().eval();
        const Vec3d lo(-5.,-8.,-9.), hi(6.,7.,11.);
        const auto local = gpu_pending_group_local_bounds(lo, hi, frame, local_mesh);
        require(local.defined, "usable packed group should have a local bound");
        for (int corner = 0; corner < 8; ++corner) {
            const Vec3d p = frame.inverse() * Vec3d((corner&1)?hi.x():lo.x(),
                (corner&2)?hi.y():lo.y(), (corner&4)?hi.z():lo.z());
            require((p.array() >= local.min.array()).all() && (p.array() <= local.max.array()).all(),
                "inverse group bound excluded an eligible corner");
            const BoundingBoxf3 chunk(p-Vec3d::Constant(.01), p+Vec3d::Constant(.01));
            require(gpu_pending_group_intersects_chunk(chunk, frame, lo, hi),
                "oriented group rejected a chunk containing an eligible point");
        }
    }
    require(!gpu_pending_group_local_bounds(Vec3d::Zero(), Vec3d::Ones(),
        Matrix3d::Zero(), local_mesh).defined, "singular transforms must disable culling");
    const Eigen::Matrix4d identity = Eigen::Matrix4d::Identity();
    // A projected brush can be long along the view direction but narrow on
    // screen. Converting it through a local AABB would lose that property.
    Matrix3d brush_frame = Eigen::AngleAxisd(.7, Vec3d::UnitY()).toRotationMatrix();
    std::array<Vec3d, 8> brush_corners;
    gpu_pending_group_local_bounds(Vec3d(-.1,-.1,-100), Vec3d(.1,.1,100),
        brush_frame, local_mesh, &brush_corners);
    Eigen::Matrix4d brush_view = identity, brush_projection = identity;
    brush_view.block<3,3>(0,0) = brush_frame;
    brush_projection(2,2) = .005;
    const auto brush_rect = gpu_paint_projected_corners(brush_corners,
        brush_view, brush_projection, 640,480);
    require(brush_rect[2]-brush_rect[0] < 220 && brush_rect[3]-brush_rect[1] < 170,
        "oblique projected brush must retain a local screen footprint");
    require(!gpu_pending_group_intersects_chunk(
        BoundingBoxf3(Vec3d(10,10,10), Vec3d(11,11,11)), Matrix3d::Identity(),
        Vec3d(-1,-1,-1), Vec3d(1,1,1)), "disjoint chunk must be culled");
    const std::array<int, 4> full{0,0,640,480};
    require(gpu_paint_projected_bounds(BoundingBoxf3(Vec3d(-.1,-.1,-2.), Vec3d(.1,.1,0.)),
        identity, identity, 640,480) == full, "near-plane crossings must retain all candidates");
    const auto outside = gpu_paint_projected_bounds(
        BoundingBoxf3(Vec3d(2.,-.1,0.), Vec3d(3.,.1,.2)), identity, identity, 640,480);
    require(outside[0] == outside[2], "fully offscreen bounds should be empty");
    for (double offset : {0., 1e3, 1e6}) {
        Eigen::Matrix4d mv = identity;
        mv(0,3) = -offset;
        const BoundingBoxf3 box(Vec3d(offset-.2,-.3,-.1), Vec3d(offset+.2,.3,.1));
        const auto rect = gpu_paint_projected_bounds(box, mv, identity, 640,480);
        for (int i = 0; i <= 100; ++i) {
            const Eigen::Vector4f p(float(box.min.x() + (box.max.x()-box.min.x())*i/100.),
                float(-.3+.6*i/100.), 0.f, 1.f);
            const Eigen::Vector4f clip = mv.cast<float>() * p;
            const double x = (clip.x()/clip.w()+1.)*320., y = (clip.y()/clip.w()+1.)*240.;
            require(x >= rect[0] && x <= rect[2] && y >= rect[1] && y <= rect[3],
                "projected bound missed float arithmetic with large camera translation");
        }
    }
    std::vector<std::pair<int,int>> ranges{{30,36},{0,6},{3,9},{12,18},{9,12},{30,36}};
    gpu_paint_merge_source_ranges(ranges);
    require(ranges == std::vector<std::pair<int,int>>{{0,18},{30,36}},
        "chunk range union must preserve gaps without duplicate source draws");
    // A bound must retain every eligible point, including caps, oblique
    // projected strokes, reversed endpoints and directions near a box axis.
    std::mt19937 rng(12345);
    std::uniform_real_distribution<double> unit(-1., 1.);
    const BoundingBoxf3 mesh(Vec3d(-100.,-80.,-60.), Vec3d(120.,90.,70.));
    for (bool projected : {false, true}) for (int trial = 0; trial < 300; ++trial) {
        const Vec3d a(30.*unit(rng), 30.*unit(rng), 30.*unit(rng));
        const Vec3d b(30.*unit(rng), 30.*unit(rng), 30.*unit(rng));
        const Vec3d direction = trial % 3 == 0 ? Vec3d::UnitZ().eval() : Vec3d(unit(rng),unit(rng),unit(rng)).normalized().eval();
        const double radius = 0.2 + 8.*std::abs(unit(rng));
        const auto bounds = gpu_pending_capsule_bounds(a, b, direction, radius, projected, mesh);
        for (int probe = 0; probe < 100; ++probe) {
            Vec3d radial(unit(rng), unit(rng), unit(rng));
            if (projected) radial -= direction * radial.dot(direction);
            radial *= radius * std::abs(unit(rng)) / std::max(radial.norm(), 1e-12);
            const double blend = 0.5 + 0.5 * unit(rng);
            const Vec3d point = a + blend * (b-a) + radial + (projected ? 250.*unit(rng) : 0.) * direction;
            if ((point.array() >= mesh.min.array()).all() && (point.array() <= mesh.max.array()).all())
                require((point.array() >= bounds.min.array()-1e-9).all() && (point.array() <= bounds.max.array()+1e-9).all(),
                    "preview bounds must never reject an eligible capsule point");
        }
    }
    // A short vertical drag lies beside a long cylinder edge. Clamping the
    // second segment parameter before adjusting the first used to miss it.
    for (auto primitive : {PaintBrushPrimitive::Capsule, PaintBrushPrimitive::ProjectedCapsule}) {
        PaintBrushFootprint footprint;
        footprint.primitive = primitive; footprint.radius_world = 3.f;
        footprint.start_world = {{0.f, 0.f, 23.f}};
        footprint.end_world = {{0.f, 0.f, 22.f}};
        footprint.normal_world = {{0.f, 1.f, 0.f}};
        for (int reverse = 0; reverse != 2; ++reverse) {
            require(paint_shared_edge_intersects_footprint(footprint, Vec3f(1.f,0.f,0.f), Vec3f(1.f,0.f,50.f), {}), "parallel capsule must reach adjacent cylinder facets");
            require(paint_shared_edge_intersects_footprint(footprint, Vec3f(1.f,0.f,50.f), Vec3f(1.f,0.f,0.f), {}), "edge direction must not change capsule reachability");
            require(!paint_shared_edge_intersects_footprint(footprint, Vec3f(4.f,0.f,0.f), Vec3f(4.f,0.f,50.f), {}), "parallel edge outside radius must stay rejected");
            std::swap(footprint.start_world, footprint.end_world);
        }
    }
    GpuPaintStrokeQueue queue;
    for (uint32_t target : {4u, 0u, 3u}) {
        require(queue.begin(stroke(target), sample(target)), "paint/erase must share acceptance"); queue.seal();
    }
    require(queue.pending.size() == 3 && queue.pending[1]->target == 0, "ordered erase missing");
    auto prefix = queue.pending.front(); queue.executing = prefix->id;
    require(!queue.complete(queue.pending.back()->id), "later operation cannot retire before prefix");
    require(queue.undo_waiting() && queue.pending.size() == 2, "undo latest waiting operation");
    require(queue.redo_waiting() && queue.pending.back()->target == 3, "redo must preserve target and order");
    const auto preview_revision = queue.revision;
    require(!queue.mark_authority_committed(queue.pending.back()->id) && queue.revision == preview_revision,
        "successor must not hide its preview before publication");
    require(queue.mark_authority_committed(prefix->id) && queue.revision != preview_revision &&
        !prefix->needs_input_preview() && queue.pending.size() == 3u && queue.executing == prefix->id &&
        queue.pending[1]->needs_input_preview() && queue.pending.back()->needs_input_preview(),
        "Page publication must retire only the completed preview, retaining owner and successors");
    const auto published_revision = queue.revision;
    require(queue.mark_authority_committed(prefix->id) && queue.revision == published_revision,
        "repeated publication must not repeatedly invalidate preview");
    require(queue.authority_pending_count() == 2u && queue.undo_waiting() &&
        queue.redo_waiting() && queue.pending.back()->needs_input_preview() && !prefix->needs_input_preview(),
        "pending undo/redo must not resurrect the published prefix preview");
    require(queue.complete(prefix->id) && queue.pending.front()->target == 0 && queue.pending.back()->target == 3, "prefix publication must retain successor previews");
    require(prefix->samples.front().state_value == 4, "in-flight owner must survive retirement");
    require(queue.undo_waiting(), "undo last paint");
    require(queue.begin(stroke(2), sample(2)) && queue.undone.empty(), "new input must branch redo history");
    const auto accepted = queue.pending.back()->samples.size();
    require(!queue.append(sample(0)) && queue.pending.back()->samples.size() == accepted, "mid-gesture target changes cannot corrupt accepted trace");
    queue.budget = queue.bytes();
    require(!queue.append(sample(2)) && queue.pending.back()->samples.size() == accepted, "budget exhaustion must preserve accepted prefix");
    queue.seal(); queue.failed = true;
    require(!queue.begin(stroke(4), sample(4)), "failed predecessor must stop successors");
    GpuPaintStrokeQueue branch;
    require(branch.begin(stroke(4), sample(4)), "seed redo budget test"); branch.seal();
    branch.budget = branch.bytes();
    require(branch.undo_waiting(), "retain undo within budget");
    require(branch.begin(stroke(2), sample(2)) && branch.undone.empty(), "discarded redo must not block replacement input");
    const auto old_revision = queue.revision; queue.clear();
    require(queue.pending.empty() && queue.undone.empty() && !queue.executing && !queue.capturing && queue.revision != old_revision, "reset must invalidate all transient input");
    std::cout << "PASS ordered paint/erase queue, prefix publication, undo/redo, branch, target and memory admission\n";
} catch(const std::exception& e) { std::cerr << "FAIL: " << e.what() << '\n'; return 1; }
