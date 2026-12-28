#include "slic3r/GUI/GpuSurfacePaint/Operations/RegionSchedule.hpp"
// Uses the production runtime and work shader in the hidden GL test context.
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchyWorkingRuntime.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/WorkingCacheGrowthPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Diagnostics/MemoryDiagnostics.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/SparseHierarchyStoreBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Operations/HeightRange.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactDisplayTransfer.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactSceneHandoffPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactGroupDedup.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/PageFillSession.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/StrokeQueue.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/StrokePipeline.hpp"
#include "libslic3r/SurfacePaint/PaintBVH.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "PageContourBuffersReplay.hpp"
#include "height_uniform_root_bound.hpp"
#include "height_k4_work_input.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <initializer_list>
#include <map>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <string>
#include <vector>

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
            runtime.completion_receipt_stroke_id == 0u,
            "runtime release must retire completion storage and its source identity");
        glDeleteTextures(3, textures); glDeleteBuffers(4, buffers);
    }
};
static void wait_page_source(const std::shared_ptr<GpuPaintPagedStoreResidency>& source,
    std::chrono::steady_clock::time_point caller_deadline = std::chrono::steady_clock::time_point::max())
{
    const auto deadline = std::min(caller_deadline,
        std::chrono::steady_clock::now() + std::chrono::seconds(30));
    require(std::chrono::steady_clock::now() < deadline, "Page source entry timeout");
    while (source->poll() == GpuPaintPagedStoreResidencyStatus::Pending) {
        require(std::chrono::steady_clock::now() < deadline, "Page source timeout");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    require(source->status() == GpuPaintPagedStoreResidencyStatus::Ready, "Page source rejected");
}
static std::shared_ptr<GpuPaintPagedStoreResidency> default_page_source(
    GLuint program, GLuint publish, uint32_t facets, uint32_t state,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options)
{
    SurfacePaintRevision revision;
    revision.mesh_revision = revision.domain_revision = revision.commit_revision = 1u;
    GpuPaintPagedStoreResidencyRequest request;
    request.page_baseline = GpuPaintCanonicalPageBaseline::from_implicit_default(
        CanonicalPageSource::create_default(facets, SurfacePaintState(state)), revision);
    request.revision = revision; request.root_count = facets;
    request.default_state = SurfacePaintState(state);
    request.publish_program = publish; request.working_program = program;
    request.budget_bytes = options.total_residency_budget_bytes;
    auto owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
    GpuPaintCanonicalStoreShadowReport seed_report;
    require(owner->seed_page_baseline(request.page_baseline, 8u, seed_report) ==
        GpuPaintCanonicalStoreShadowStatus::Seeded, "implicit Page owner seed");
    auto source = std::make_shared<GpuPaintPagedStoreResidency>();
    source->inherit_canonical_store_shadow_owner(owner);
    require(source->stage(request), "implicit Page stage");
    wait_page_source(source);
    return source;
}
static void begin_page_runtime(GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const std::shared_ptr<GpuPaintPagedStoreResidency>& source, uint64_t stroke,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options, GLuint program,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report,
    std::chrono::steady_clock::time_point caller_deadline = std::chrono::steady_clock::time_point::max())
{
    const auto baseline = source->page_baseline();
    const auto deadline = std::min(caller_deadline,
        std::chrono::steady_clock::now() + std::chrono::seconds(30));
    require(std::chrono::steady_clock::now() < deadline, "Page begin entry timeout");
    Status status;
    do {
        require(std::chrono::steady_clock::now() < deadline, "Page begin timeout");
        status = gpu_paint_persistent_hierarchy_working_begin_from_paged_store(runtime, source,
            baseline.semantic_identity, baseline.compatibility_identity, baseline.compatibility_identity_available,
            baseline.revision.mesh_revision, baseline.revision.domain_revision,
            baseline.revision.commit_revision, stroke, options, program, report);
        if (status == Status::Pending) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (status == Status::Pending);
    require(status == Status::Success, "Page begin rejected");
}
static std::shared_ptr<const GpuPaintCanonicalPageReceipt> seal_page_result(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire, GLuint program,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    GpuPaintCanonicalPageAuthorityOperation operation, uint64_t serial = 1u,
    std::chrono::steady_clock::time_point caller_deadline = std::chrono::steady_clock::time_point::max())
{
    const auto before = owner->current_page_baseline();
    const auto deadline = std::min(caller_deadline,
        std::chrono::steady_clock::now() + std::chrono::seconds(90));
    require(std::chrono::steady_clock::now() < deadline, "Page terminal entry timeout");
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    // The terminal checkpoint archives every live COW page before receipt sealing.
    runtime.cow_checkpoint_required = true;
    runtime.cow_checkpoint_page_capacity_hint = 0u;
    for (;;) {
        require(std::chrono::steady_clock::now() < deadline, "Page terminal checkpoint timeout");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Page terminal poll");
        const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        if (!runtime.cow_checkpoint_required && !runtime.candidate.dispatch_pending &&
            runtime.ready.publication_verified && !runtime.ready.continuation_pending &&
            runtime.ready.update_serial == serial && runtime.ready.applied_segment_count == wire.segments.size() &&
            view.cow_parent_page_cache && view.cow_root_override_count == 0u && view.cow_override_page_count == 0u)
            break;
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
            serial, options, report), "Page terminal dispatch");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    auto revision = before.revision;
    ++revision.commit_revision; revision.stroke_id = runtime.stroke_id;
    require(gpu_paint_persistent_hierarchy_working_begin_page_receipt_candidate(runtime,
        revision, before.root_count, before.default_state, serial, operation, owner), "Page terminal candidate");
    GpuPaintCanonicalPageReceiptShadowReport candidate;
    auto status = gpu_paint_persistent_hierarchy_working_page_receipt_shadow_status(runtime, candidate);
    while (status == GpuPaintCanonicalPageReceiptShadowStatus::Pending) {
        require(std::chrono::steady_clock::now() < deadline, "Page receipt timeout");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        status = gpu_paint_persistent_hierarchy_working_page_receipt_shadow_status(runtime, candidate);
    }
    if (status != GpuPaintCanonicalPageReceiptShadowStatus::Match || !candidate.target_page_receipt)
        std::cerr << "PageSealFailure status=" << unsigned(status) << " receipt=" << bool(candidate.target_page_receipt)
            << " target_nodes=" << candidate.target_page_identity.logical_node_count
            << " target_visible=" << candidate.target_page_identity.visible_hash << '\n';
    require(status == GpuPaintCanonicalPageReceiptShadowStatus::Match && candidate.target_page_receipt &&
        candidate.target_page_receipt->authority_eligible() &&
        candidate.target_page_receipt->authority_operation() == operation &&
        owner->current_page_baseline().revision == before.revision,
        "private Page receipt must prove the complete result without publishing authority");
    return candidate.target_page_receipt;
}
static void publish_page_result(const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt)
{
    const auto revision = receipt->revision();
    const auto retention = owner->preflight_page_publication(receipt, revision, receipt->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken token;
    GpuPaintCanonicalStoreShadowReport report;
    require(owner->publish_terminal_page_transaction(receipt, revision, receipt->page_semantic_identity(),
        8u, retention, token, report) == GpuPaintCanonicalStoreShadowStatus::Published &&
        owner->commit_page_publication(token), "Page publication/history");
}
static SurfacePaintHierarchySnapshot page_snapshot(const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt)
{
    SurfacePaintSparseStructuralStore store;
    require(receipt->materialize_store(1000000u, store), "exact Page compatibility projection");
    return store.snapshot_receipt().snapshot();
}
static std::shared_ptr<GpuPaintPagedStoreResidency> stage_current_page(
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner, GLuint program, GLuint publish,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options)
{
    const auto current = owner->current_page_baseline();
    GpuPaintPagedStoreResidencyRequest request;
    request.page_baseline = current; request.revision = current.revision;
    request.root_count = current.root_count; request.default_state = current.default_state;
    request.working_program = program; request.publish_program = publish;
    request.budget_bytes = options.total_residency_budget_bytes;
    auto source = std::make_shared<GpuPaintPagedStoreResidency>();
    source->inherit_canonical_store_shadow_owner(owner);
    require(source->stage(request), "restage committed Page");
    wait_page_source(source);
    return source;
}

// Limited real-WORK check for the test-only conditional integer bound.
// All inputs are frozen before the first private runtime; no asset or new producer.
using Sc28Deadline = std::chrono::steady_clock::time_point;
static bool sc28_deadline_reached(void* context) noexcept
{
    return std::chrono::steady_clock::now() >= *static_cast<Sc28Deadline*>(context);
}

static GpuPaintPersistentHierarchyWorkingSegment sc28_real_height(
    const std::array<float, 3>& z, uint16_t max_lod = 8u, uint32_t target = 2u)
{
    indexed_triangle_set its;
    its.vertices = {Vec3f(0, 0, z[0]), Vec3f(1, 0, z[1]), Vec3f(0, 1, z[2])};
    its.indices.emplace_back(0, 1, 2);
    const TriangleMesh mesh(its);
    MeshChunkTree tree;
    PaintChunkBuildParams params;
    params.target_facets_per_chunk = 1u;
    tree.build_from_mesh(mesh, params);
    const auto metric = make_surface_paint_transform_metric(Transform3d::Identity());
    GpuPaintStrokeBrushSample sample;
    sample.cursor_type = TriangleSelector::HEIGHT_RANGE;
    sample.p0 = Vec3f(0, 0, -.28f);
    sample.radius = .56f;
    sample.state_value = target;
    auto precision = surface_paint_default_precision_contract();
    precision.max_lod = max_lod;
    GpuPaintPersistentHierarchyWorkingSegment segment;
    GpuPaintPersistentHierarchySegmentBuildReport build;
    require(gpu_paint_build_height_range_segment(mesh, tree, metric, sample, precision, segment, build) ==
        GpuPaintPersistentHierarchySegmentBuildStatus::Success && segment.height_roots.size() == 1u &&
        segment.height_roots.front().facet_id == 0u && segment.roots.empty(), "SC28 actual Height builder");
    return segment; // no caller-written root/Q/E/R/coverage, no mutation after this return
}

static SurfacePaintCellKey sc28_key(std::initializer_list<unsigned> path)
{
    auto key = surface_paint_root_cell_key(0u);
    for (const unsigned child : path) {
        SurfacePaintCellKey next;
        require(child < 4u && surface_paint_child_cell_key(key, SurfacePaintChild(child), next),
            "SC28 root-first witness key");
        key = next;
    }
    return key;
}

static SurfacePaintSparseStructuralSnapshotReceipt sc28_uniform_baseline()
{
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.default_state = SurfacePaintState::Material1; // parsed categorical B=1, T=2
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, receipt), "SC28 actual validated B");
    return receipt;
}

static std::shared_ptr<GpuPaintPagedStoreResidency> sc28_stage_baseline(
    const SurfacePaintSparseStructuralSnapshotReceipt& baseline, GLuint program, GLuint publish,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options, Sc28Deadline deadline)
{
    SurfacePaintRevision revision;
    revision.mesh_revision = revision.domain_revision = revision.commit_revision = 1u;
    SurfacePaintSparseStructuralStore store;
    require(SurfacePaintSparseStructuralStore::build_shared_verified(revision, 8u,
        baseline.hierarchy_shared(), baseline.identity(), store) == SurfacePaintSparseStructuralStoreStatus::Applied,
        "SC28 same validated B Store");
    GpuPaintPagedStoreResidencyRequest request;
    request.receipt = store.snapshot_receipt();
    request.revision = revision;
    request.identity = store.identity();
    request.root_count = 1u;
    request.default_state = baseline.snapshot().default_state;
    request.working_program = program;
    request.publish_program = publish;
    request.budget_bytes = options.total_residency_budget_bytes;
    auto source = std::make_shared<GpuPaintPagedStoreResidency>();
    require(source->stage(request), "SC28 same receipt actual Page stage");
    wait_page_source(source, deadline);
    const auto* staged = source->receipt();
    require(staged && staged->valid() && staged->identity() == baseline.identity() &&
        staged->snapshot() == baseline.snapshot(), "SC28 actual GPU facade exposes this validated baseline value");
    const auto owner = source->canonical_store_owner();
    require(owner != nullptr, "SC28 actual baseline owner");
    const auto before = owner->current_page_baseline();
    require(before.valid() && before.root_count == 1u &&
        before.default_state == SurfacePaintState::Material1, "SC28 actual categorical B Page baseline");
    return source;
}

static SurfacePaintSparseStructuralSnapshotReceipt sc28_run_work(
    GLuint program, GLuint publish, const SurfacePaintSparseStructuralSnapshotReceipt& baseline,
    const GpuPaintPersistentHierarchyWorkingWire& wire, bool force_work_yield, Sc28Deadline deadline)
{
    require(wire.segments.size() == 1u && wire.roots.size() == 1u && wire.target_state == 2u &&
        wire.segments.front().max_lod <= 8u, "SC28 same prebuilt const admitted singleton");
    uint64_t frozen_hash = 0u;
    require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire, 1u, frozen_hash), "SC28 input hash");
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        1u, true, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    options.archive_checkpoint_pages = UINT32_MAX;
    if (force_work_yield) {
        options.max_cell_visits = options.continuation_max_cell_visits = 1u;
        options.max_segment_cell_tests = options.continuation_max_segment_cell_tests = 1u;
    }
    auto source = sc28_stage_baseline(baseline, program, publish, options, deadline);
    const auto owner = source->canonical_store_owner();
    const auto before = owner->current_page_baseline();
    GpuPaintPersistentHierarchyWorkingRuntime runtime;
    struct Release {
        GpuPaintPersistentHierarchyWorkingRuntime& value;
        ~Release() { gpu_paint_persistent_hierarchy_working_release(value); }
    } release {runtime};
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime, source, 701u, options, program, report, deadline);
    bool saw_fence_confirmed_work_yield = false;
    do {
        require(std::chrono::steady_clock::now() < deadline, "SC28 bounded tiny WORK timeout");
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1u, options, report),
            "SC28 actual dispatch");
        require(gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire), "SC28 complete singleton freeze");
        const auto polled = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
        check_status(polled, "SC28 actual poll");
        saw_fence_confirmed_work_yield |= polled == Status::Paused &&
            (report.work_cursor_continuation ||
                (!runtime.candidate.dispatch_pending && runtime.candidate.work_continuation_pending));
        require(owner->current_page_baseline().revision == before.revision &&
            owner->current_page_baseline().receipt == before.receipt &&
            owner->current_page_baseline().semantic_identity == before.semantic_identity,
            "SC28 private WORK/yield cannot publish authority");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
        runtime.ready.update_serial != 1u || runtime.ready.applied_segment_count != 1u || runtime.candidate.dispatch_pending);
    require(!force_work_yield || saw_fence_confirmed_work_yield, "SC28 forced public quantum must actually yield");
    uint64_t after_hash = 0u;
    require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire, 1u, after_hash) && after_hash == frozen_hash,
        "SC28 accepted singleton unchanged across WORK");
    const auto receipt = seal_page_result(runtime, wire, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange, 1u, deadline);
    // 1 root, absolute maxLOD8: at most (4^9-1)/3 = 87381 logical nodes.
    // This explicit tiny projection is test-only, never a production consumer certificate.
    SurfacePaintSparseStructuralStore result;
    require(receipt->materialize_store(87381u, result, nullptr, 87381u),
        "SC28 validated terminal Page materialization and root scratch bound");
    require(std::chrono::steady_clock::now() < deadline, "SC28 aggregate deadline after tiny projection");
    const auto validated = result.snapshot_receipt();
    require(validated.valid() && surface_paint_hierarchy_snapshot_is_valid(validated.snapshot()),
        "SC28 final canonical grammar after actual checkpoint/fold");
    gpu_paint_persistent_hierarchy_working_release(runtime);
    require(gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == 0u &&
        source->release() && source->resident_bytes() == 0u, "SC28 private runtime/source release");
    return validated;
}

static uint64_t sc28_mixed(const SurfacePaintSparseStructuralSnapshotReceipt& value)
{
    uint64_t mixed = 0u;
    for (const auto& node : value.snapshot().nodes) {
        require(node.key.facet_id == 0u, "SC28 tiny source facet binding");
        mixed += node.kind == SurfacePaintHierarchyNodeKind::Mixed;
    }
    return mixed; // canonical logical prefixes, never allocation/page-slot count
}

static void sc28_require_visible(const SurfacePaintSparseStructuralSnapshotReceipt& value,
    const SurfacePaintCellKey& key, SurfacePaintState expected)
{
    SurfacePaintState actual = SurfacePaintState::Invalid;
    require(value.hierarchy_shared()->resolve_visible_state(key, actual) && actual == expected,
        "SC28 whole witness region reaches the expected resolved business state");
}

static void test_height_bound_real_work_soundness(GLuint program, GLuint publish,
    const SurfacePaintSparseStructuralSnapshotReceipt& baseline,
    const GpuPaintPersistentHierarchyWorkingSegment& segment,
    const GpuPaintPersistentHierarchyWorkingWire& wire, Sc28Deadline deadline)
{
    const auto lower = gpu_paint_height_uniform_root_mixed_lower_bound(baseline, 1u,
        segment.height_roots.front(), segment.fixed_point, segment.coverage, wire.target_state,
        GpuPaintHeightBoundHistory::SingleRetainedHeightFromThisBaseline,
        {100000u, sc28_deadline_reached, &deadline});
    require(lower.status == GpuPaintHeightBoundStatus::Complete && lower.mixed_lower_bound > 0u &&
        !lower.accepted_input_verified && !lower.production_work_soundness_verified, "SC28 non-vacuous conditional CPU premise");
    const auto actual = sc28_run_work(program, publish, baseline, wire, false, deadline);
    require(sc28_mixed(actual) >= lower.mixed_lower_bound, "SC28 real WORK violates conservative Mixed lower bound");
    sc28_require_visible(actual, sc28_key({0u, 0u}), SurfacePaintState::Material1);
    sc28_require_visible(actual, sc28_key({0u, 1u, 1u}), SurfacePaintState::Material2);
    for (const auto prefix : {sc28_key({}), sc28_key({0u})}) {
        bool found = false;
        for (const auto& node : actual.snapshot().nodes)
            found |= node.key == prefix && node.kind == SurfacePaintHierarchyNodeKind::Mixed;
        require(found, "SC28 opposite reachable witnesses survive Uniform folding at common prefixes");
    }
    std::cout << "Sc28HeightBoundWorkCase case=positive result=passed lower=" << lower.mixed_lower_bound
        << " actual=" << sc28_mixed(actual) << " witnesses=2 private_gpu_released=1\n";
    const auto yielded = sc28_run_work(program, publish, baseline, wire, true, deadline);
    require(yielded.snapshot() == actual.snapshot() && sc28_mixed(yielded) >= lower.mixed_lower_bound,
        "SC28 actual WORK yield/history/checkpoint changes the same singleton result");
    std::cout << "Sc28HeightBoundWorkCase case=same_wire_yield result=passed actual_work_yield=1"
        << " lower=" << lower.mixed_lower_bound << " actual=" << sc28_mixed(yielded)
        << " private_gpu_released=1\n";
}

static std::array<uint32_t, 4> sc28_actual_root_bytes(GLuint buffer)
{
    GLint prior = 0;
    glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &prior);
    std::array<uint32_t, 4> bytes {};
    glBindBuffer(GL_COPY_READ_BUFFER, buffer);
    glGetBufferSubData(GL_COPY_READ_BUFFER, 0, sizeof(bytes), bytes.data());
    glBindBuffer(GL_COPY_READ_BUFFER, GLuint(prior));
    require(glGetError() == GL_NO_ERROR, "SC28 actual immutable GPU root read");
    return bytes;
}

static void test_height_bound_real_work_precision_reject(GLuint program, GLuint publish,
    const SurfacePaintSparseStructuralSnapshotReceipt& baseline,
    const GpuPaintPersistentHierarchyWorkingSegment& segment,
    const GpuPaintPersistentHierarchyWorkingWire& wire, Sc28Deadline deadline)
{
    // Frozen separate negative input, built with a legal low LOD. Do not edit
    // an admitted descriptor or a successful production contract after admission.
    require(segment.fixed_point.max_lod == 1u && wire.segments.size() == 1u &&
        wire.target_state == 2u && wire.segments.front().max_lod == 1u, "SC28 prebuilt low-LOD singleton");
    const auto lower = gpu_paint_height_uniform_root_mixed_lower_bound(baseline, 1u,
        segment.height_roots.front(), segment.fixed_point, segment.coverage, wire.target_state,
        GpuPaintHeightBoundHistory::SingleRetainedHeightFromThisBaseline,
        {100000u, sc28_deadline_reached, &deadline});
    require(lower.status == GpuPaintHeightBoundStatus::Complete && lower.mixed_lower_bound == 0u &&
        lower.unresolved_terminals != 0u && !lower.accepted_input_verified &&
        !lower.production_work_soundness_verified, "SC28 unresolved low LOD remains conditional");
    const auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        1u, true, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    auto source = sc28_stage_baseline(baseline, program, publish, options, deadline);
    const auto owner = source->canonical_store_owner();
    const auto before = owner->current_page_baseline();
    const auto old_root = sc28_actual_root_bytes(source->view().root_ssbo);
    GpuPaintPersistentHierarchyWorkingRuntime runtime;
    struct Release {
        GpuPaintPersistentHierarchyWorkingRuntime& value;
        ~Release() { gpu_paint_persistent_hierarchy_working_release(value); }
    } release {runtime};
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime, source, 702u, options, program, report, deadline);
    const auto old_publication = runtime.publication_serial;
    const auto old_ready_serial = runtime.ready.update_serial;
    bool rejected = false;
    for (unsigned attempts = 0u; attempts < 4096u && !rejected; ++attempts) {
        require(std::chrono::steady_clock::now() < deadline, "SC28 bounded precision rejection timeout");
        const auto dispatched = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1u, options, report);
        check_status(dispatched, "SC28 precision dispatch must reach real WORK, not host invalid-input failure");
        require(gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire), "SC28 negative singleton freeze");
        const auto polled = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
        rejected = polled == Status::PublicationRejected;
        if (!rejected) check_status(polled, "SC28 precision poll");
        require(owner->current_page_baseline().revision == before.revision &&
            owner->current_page_baseline().receipt == before.receipt &&
            owner->current_page_baseline().semantic_identity == before.semantic_identity &&
            runtime.publication_serial == old_publication && runtime.ready.update_serial == old_ready_serial &&
            !report.ready_prefix_published && !report.cow_checkpoint_published,
            "SC28 failed precision may not publish READY/checkpoint/authority");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    constexpr uint32_t shader_error_precision = 1u << 3u; // actual WORK ABI, not an injected success/failure flag
    require(rejected && report.error_flags == shader_error_precision &&
        sc28_actual_root_bytes(source->view().root_ssbo) == old_root, "SC28 actual ERROR_PRECISION preserves source bytes");
    auto revision = before.revision;
    ++revision.commit_revision;
    revision.stroke_id = runtime.stroke_id;
    require(!gpu_paint_persistent_hierarchy_working_begin_page_receipt_candidate(runtime, revision,
        1u, before.default_state, 1u, GpuPaintCanonicalPageAuthorityOperation::HeightRange, owner),
        "SC28 error path cannot seal a successful terminal receipt");
    GpuPaintCanonicalPageReceiptShadowReport shadow;
    const auto status = gpu_paint_persistent_hierarchy_working_page_receipt_shadow_status(runtime, shadow);
    require(status != GpuPaintCanonicalPageReceiptShadowStatus::Match && !shadow.target_page_receipt &&
        owner->current_page_baseline().revision == before.revision, "SC28 no failure receipt or authority publication");
    gpu_paint_persistent_hierarchy_working_release(runtime);
    require(gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == 0u &&
        source->release() && source->resident_bytes() == 0u, "SC28 rejected runtime/source release");
    std::cout << "Sc28HeightBoundWorkCase case=precision_reject result=passed error_flags="
        << report.error_flags << " source_bytes_preserved=1 authority_preserved=1 private_gpu_released=1\n";
}

#include "test_height_k4_work_adapter.ipp"

void sc28_three_cases(GLuint program, GLuint publish)
{
    // All different business inputs are built/admitted once before the first
    // GPU runtime. Positive and yielded runs share this exact const wire.
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::seconds(30);
    const auto strict_k4 = StrictHeightK4WorkRun::load_requested(deadline);
    const auto baseline = sc28_uniform_baseline();
    const auto positive = sc28_real_height({-1.f, 1.f, 1.f}, 8u);
    const auto low_lod = sc28_real_height({-1.f, 1.f, 1.f}, 1u);
    const auto admit = [](const GpuPaintPersistentHierarchyWorkingSegment& segment) {
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingReport report;
        require(gpu_paint_build_persistent_hierarchy_working_wire({segment}, 2u, wire, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success && wire.segments.size() == 1u &&
            wire.roots.size() == 1u && wire.target_state == 2u, "SC28 fixed real admitted inputs");
        return wire;
    };
    const auto positive_wire = admit(positive);
    const auto low_lod_wire = admit(low_lod);
    require(std::chrono::steady_clock::now() < deadline, "SC28 aggregate setup deadline");
    test_height_bound_real_work_soundness(program, publish, baseline, positive, positive_wire, deadline);
    test_height_bound_real_work_precision_reject(program, publish, baseline, low_lod, low_lod_wire, deadline);
    if (strict_k4) StrictHeightK4WorkRun::run(*strict_k4, program, publish, deadline);
    require(std::chrono::steady_clock::now() < deadline, "SC28 all three cases share one deadline");
    std::cout << "Sc28HeightBoundRealWork result=passed cases=3 shared_deadline_ms=30000 elapsed_ms="
        << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()
        << " accepted_input_verified=0 production_work_soundness_verified=0 scale_qualified=0 acceptance_complete=0\n";
}

struct AdaptivePaintCounts {
    size_t logical = 0, live_pages = 0;
    uint32_t reserved_pages = 0;
    GLint64 reserved_cow_bytes = 0;
};

static void measure_adaptive_arena(const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
                                   AdaptivePaintCounts& result)
{
    result.reserved_pages = runtime.ready.cow_override_page_capacity;
    GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
    glBindBuffer(GL_COPY_READ_BUFFER, runtime.ready.cow_override_ssbo);
    glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &result.reserved_cow_bytes);
    glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
    require(glGetError() == GL_NO_ERROR && result.reserved_cow_bytes > 0, "actual reserved COW arena");
}

static void measure_adaptive_tree(const GpuPaintWorkingPageArchive& archive, uint32_t facets,
    const SurfacePaintHierarchySnapshot& snapshot, AdaptivePaintCounts& result)
{
    result.logical = snapshot.nodes.size();
    std::set<uint32_t> pages;
    const auto walk = [&](const auto& self, const GpuPaintArchiveNode& node) -> void {
        if ((node[1] & 7u) != 3u || !pages.insert(node[2]).second) return;
        GpuPaintArchivePage page;
        const auto split = gpu_paint_sparse_subdivision(node[1]);
        require(archive.read_page(node[2], page) && page[17] == node[3] &&
            gpu_paint_archive_padding_valid(page,split), "sealed physical Page/padding");
        for (unsigned i=0; i<surface_paint_subdivision_child_count(split); ++i)
            self(self,GpuPaintArchiveNode{page[4*i],page[4*i+1],page[4*i+2],page[4*i+3]});
    };
    for (uint32_t facet=0; facet<facets; ++facet)
        if (const auto* root = archive.root(facet)) walk(walk,root->node);
    result.live_pages = pages.size();
}

// Check Page receipt output against geometric error bounds, not against
// a second implementation of the new early-out. Coarse corners, both planes,
// opposite winding, a thin band through a tall triangle, and zero-area-in-Z
// roots exercise both accepting and rejecting the certificate.
SurfacePaintHierarchySnapshot height_snapshot(GLuint program, GLuint publish_program, bool erase, bool repeated_interval, bool check_rearm = false, uint32_t material = 2u,
    bool incremental_index = true, AdaptivePaintCounts* counts = nullptr)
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
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(roots.size(), true,
        kGpuPaintMemoryFallbackBudgetBytes, false, true);
    auto page_source = default_page_source(program, publish_program, uint32_t(roots.size()), baseline_state, options);
    auto owner = page_source->canonical_store_owner();
    begin_page_runtime(runtime, page_source, 7u, options, program, report);
    options.archive_checkpoint_pages = UINT32_MAX;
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
        if (counts) { root.bx = 12; root.cy = 8; } // Non-degenerate slender triangles.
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
        require(gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire), "height input freeze");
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
                // Test-only oracle: finish the frozen copy, then corrupt live scratch.
                // This extra readback is not part of the application or SLA measurement.
                GpuPaintPersistentHierarchyWorkingControlGpuRecord expected_control;
                static_assert(sizeof(GpuPaintPersistentHierarchyGpuHeader) %
                    alignof(GpuPaintPersistentHierarchyWorkingControlGpuRecord) == 0u);
                GLint previous_read_buffer = 0;
                glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous_read_buffer);
                glBindBuffer(GL_COPY_READ_BUFFER, runtime.completion_receipt_ssbo);
                glGetBufferSubData(GL_COPY_READ_BUFFER, sizeof(GpuPaintPersistentHierarchyGpuHeader),
                    sizeof(expected_control), &expected_control);
                glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous_read_buffer));
                require(glGetError() == GL_NO_ERROR, "frozen receipt counter oracle failed");
                const uint32_t poison = UINT32_MAX;
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, runtime.control_ssbo);
                glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                    offsetof(GpuPaintPersistentHierarchyWorkingControlGpuRecord, error_flags), sizeof(poison), &poison);
                // Diagnostic counters must also come from the frozen receipt,
                // even when live scratch is overwritten before the owner poll.
                const uint32_t poisoned_counters[]{poison, poison};
                glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                    offsetof(GpuPaintPersistentHierarchyWorkingControlGpuRecord, allocation_count),
                    sizeof(poisoned_counters), poisoned_counters);
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_test_frozen_receipt_counters"
                        << " runtime_id=" << reinterpret_cast<uintptr_t>(&runtime)
                        << " runtime_incarnation=" << runtime.observation_incarnation
                        << " source_header=" << runtime.source.header_ssbo
                        << " allocator_epoch_lo=" << static_cast<uint32_t>(runtime.source.allocator_epoch)
                        << " allocator_epoch_hi=" << static_cast<uint32_t>(runtime.source.allocator_epoch >> 32u)
                        << " stroke_id=" << runtime.stroke_id
                        << " receipt_serial=" << runtime.candidate.completion_receipt_serial
                        << " expected_dispatch_allocation_count=" << expected_control.allocation_count
                        << " expected_reuse_events=" << expected_control.reused_page_count;
                });
                receipt_source_isolation_checked = true;
            }
        }
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "height poll");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
             runtime.ready.applied_segment_count != wire.segments.size() || runtime.candidate.dispatch_pending);
    require(receipt_source_isolation_checked, "completion receipt isolation was not exercised");
    if (counts) measure_adaptive_arena(runtime, *counts);
    const auto receipt = seal_page_result(runtime, wire, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange);
    SurfacePaintHierarchySnapshot baseline;
    baseline.default_state = SurfacePaintState(baseline_state);
    const auto snapshot = page_snapshot(receipt);
    if (counts) measure_adaptive_tree(*receipt->archive(), uint32_t(roots.size()), snapshot, *counts);
    require(surface_paint_hierarchy_snapshot_is_valid(snapshot), "height canonical grammar");
    SurfacePaintSparseHierarchy hierarchy;
    require(surface_paint_hierarchy_from_canonical_snapshot(snapshot, hierarchy), "height snapshot hierarchy");
    const auto check_region = [&](const SurfacePaintCellKey& key, SurfacePaintState state) {
        SurfacePaintDyadicTriangle tri;
        require(hierarchy.cell_dyadic_triangle(key, tri), "height geometry at captured revision");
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
        publish_page_result(owner, receipt);
        const auto committed = owner->current_page_baseline();
        page_source = stage_current_page(owner, program, publish_program, options);
        const auto brush_options = gpu_paint_persistent_hierarchy_working_options_for_source(roots.size(), false,
            options.total_residency_budget_bytes, false, true);
        // Cancelling a new seed and accepting a later brush both retain the exact
        // committed Page. No temporary CPU Store becomes a second authority.
        for (bool cancel : {true, false}) {
            begin_page_runtime(runtime, page_source, cancel ? 8u : 9u, brush_options, program, report);
            require(runtime.ready.hierarchy.logical_hash == committed.semantic_identity.visible_hash,
                "next stroke lost the height Page semantic baseline");
            if (cancel) {
                gpu_paint_persistent_hierarchy_working_release(runtime);
                require(owner->current_page_baseline().receipt == receipt && page_source->view().resident,
                    "cancelled private seed changed committed Page authority");
                continue;
            }
            auto brush = segment;
            brush.operation = GpuPaintWorkingOperation::Brush;
            brush.fixed_point.relation_dimensions = 2;
            brush.roots.resize(1);
            brush.roots[0].ax = -900; brush.roots[0].ay = 0;
            brush.roots[0].bx = 900; brush.roots[0].by = 0;
            brush.roots[0].cx = 0; brush.roots[0].cy = 900;
            GpuPaintPersistentHierarchyWorkingWire next_wire;
            GpuPaintPersistentHierarchyWorkingWireAppendState next_append;
            for (uint64_t serial = 1u; serial <= 2u; ++serial) {
                brush.roots[0].facet_id = uint32_t(serial - 1u);
                require(gpu_paint_append_persistent_hierarchy_working_wire(brush, 3u, uint32_t(roots.size()),
                    next_wire, next_append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                    "next Page brush append");
                const auto next_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                do {
                    require(std::chrono::steady_clock::now() < next_deadline, "next Page brush timeout");
                    check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, next_wire, program,
                        serial, brush_options, report), "next Page brush dispatch");
                    check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "next Page brush poll");
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
                    runtime.ready.update_serial != serial || runtime.candidate.dispatch_pending ||
                    runtime.ready.applied_segment_count != next_wire.segments.size());
                require(owner->current_page_baseline().receipt == receipt,
                    "uncommitted appended brush changed height authority");
            }
            const auto next_receipt = seal_page_result(runtime, next_wire, program, brush_options, owner,
                GpuPaintCanonicalPageAuthorityOperation::Brush, 2u);
            require(page_snapshot(next_receipt) != snapshot, "brush after height lost accepted input");
        }
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalPageBaseline target;
        GpuPaintCanonicalStoreShadowReport history;
        require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
            preflight, target, history) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            owner->commit_history_transition(preflight, history) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
            "height Page Undo");
        require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
            preflight, target, history) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            owner->commit_history_transition(preflight, history) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
            owner->current_page_baseline().receipt == receipt, "height Page Redo");
        require(!owner->current()->cpu_backed() &&
            owner->poll_cpu_projection(history) == GpuPaintCanonicalStoreProjectionStatus::Empty,
            "Page publication and Undo/Redo must not eagerly materialize a CPU tree");
        const auto projected = owner->require_cpu_store_projection(30000u, history);
        require(projected && projected->snapshot_receipt().snapshot() == snapshot &&
            owner->current_page_baseline().receipt == receipt && owner->history_size() == 1u,
            "explicit compatibility projection must preserve exact Page output and history");
    }
    return snapshot;
}
} // namespace

void test_height_bound_real_work_three_cases(GLuint program, GLuint publish)
{
    sc28_three_cases(program, publish);
}
// Two boundary facets exercise WORK; an interior facet guarantees a nonempty receipt.
static void test_height_work_schedule_case(GLuint program, GLuint publish_program, bool erase, bool repeated_interval,
    bool proof_transition = false, bool repeat_interior = false, bool slice_cap_differential = false)
{
    const uint32_t facets = proof_transition ? 4u : 3u;
    const uint32_t baseline_state = erase ? 2u : 0u, target_state = erase ? 0u : 2u;
    Fixture fixture(facets, baseline_state);
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        facets, true, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    // Preserve the first generic prefix through the ordinary archive boundary before it can be replayed.
    options.archive_checkpoint_pages = proof_transition ? 1u : UINT32_MAX;
    options.frontier_capacity = 64u;
    options.cow_override_page_initial_capacity = options.cow_override_page_minimum_capacity = 64u;
    options.cow_override_page_max_capacity = 1024u;
    // Repeated intervals enter one full GPU slice, proving singleton denial under complete history.
    options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = repeated_interval ? 2u : 1u;
    const auto source = default_page_source(program, publish_program, facets, baseline_state, options);
    const auto owner = source->canonical_store_owner();
    const auto initial = owner->current_page_baseline();
    const auto source_view = source->base_view();
    const std::array<GLuint,4> source_buffers{{source_view.header_ssbo, source_view.root_ssbo,
        source_view.child_block_ssbo, source_view.pool_slot_ssbo}};
    const auto source_bytes = [&]() {
        std::array<std::vector<unsigned char>,4> bytes;
        GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
        for (size_t i = 0; i < source_buffers.size(); ++i) {
            require(source_buffers[i] && glIsBuffer(source_buffers[i]), "Height schedule immutable source buffer");
            glBindBuffer(GL_COPY_READ_BUFFER, source_buffers[i]);
            GLint64 size = 0; glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &size);
            require(size > 0 && size <= 4096, "Height schedule default source stays bounded");
            bytes[i].resize(size_t(size));
            glGetBufferSubData(GL_COPY_READ_BUFFER, 0, GLsizeiptr(size), bytes[i].data());
        }
        glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
        require(glGetError() == GL_NO_ERROR, "Height schedule immutable source readback");
        return bytes;
    };
    const auto immutable_bytes = source_bytes();
    GpuPaintPersistentHierarchyWorkingSegment segment;
    segment.operation = GpuPaintWorkingOperation::HeightRange;
    auto& fp = segment.fixed_point;
    fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 3u;
    fp.max_lod = 12u; fp.coordinate_error_q = 14u; fp.inside_proof_enabled = 1u;
    fp.inside_radius_q = 386u; fp.outside_radius_q = 414u; fp.precision_edge_limit_q = 64u;
    segment.coverage.coverage_radius_q = 400u;
    for (uint32_t i = 0; i < 3u; ++i) {
        GpuPaintSparseFixedPointRootGpuRecord root;
        root.facet_id = i;
        root.ax = int32_t(i * 2048u); root.ay = 0; root.az = i < 2u ? 350 : 0;
        root.bx = root.ax + 1024; root.by = 0; root.bz = i < 2u ? 450 : 0;
        root.cx = root.ax; root.cy = 1024; root.cz = i < 2u ? 450 : 0;
        segment.roots.emplace_back(root);
    }
    GpuPaintPersistentHierarchyWorkingWire built;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> accepted_segments;
    for (unsigned interval = 0u; interval < ((repeated_interval || proof_transition) ? 2u : 1u); ++interval) {
        if (interval && proof_transition) {
            auto root = segment.roots.back();
            if (!repeat_interior) {
                root.facet_id = 3u;
                root.ax = root.cx = 6144; root.bx = 7168;
                root.az = 1000; root.bz = root.cz = 1100;
            } // Otherwise repeat the exact interior facet2; boundary facets0/1 remain singleton histories.
            segment.roots.assign(1u, root);
        } else if (interval) for (auto& root : segment.roots) {
            root.az -= 814; root.bz -= 814; root.cz -= 814;
        }
        if (proof_transition) accepted_segments.push_back(segment);
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment, target_state, facets,
            built, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
            "Height schedule complete typed frozen wire");
    }
    const auto wire = std::move(built);
    uint64_t full_hash = 0u;
    require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire,
        uint32_t(wire.segments.size()), full_hash), "Height schedule complete wire hash");
    GpuPaintPersistentHierarchyWorkingWire rejected_replacement;
    uint64_t replacement_hash = 0u;
    if (proof_transition) {
        require(gpu_paint_build_persistent_hierarchy_working_wire(accepted_segments, 3u,
            rejected_replacement, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success &&
            gpu_paint_persistent_hierarchy_working_wire_prefix_hash(rejected_replacement,
                uint32_t(rejected_replacement.segments.size()), replacement_hash) && replacement_hash != full_hash,
            "Height replacement must be a different complete valid typed wire");
    }
    const GLint proof_location = proof_transition ? glGetUniformLocation(program, "u_height_history_complete") : -1;
    require(!proof_transition || proof_location >= 0, "Height transition production history-proof uniform");
    std::array<SurfacePaintHierarchySnapshot,2> snapshots;
    std::array<GpuPaintPageSemanticIdentityV2,2> identities;
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        gpu_paint_persistent_hierarchy_working_release(fixture.runtime);
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice =
            slice_cap_differential ? (pass ? 1u : 2u) : (repeated_interval ? 2u : 1u);
        options.max_segment_cell_tests = options.continuation_max_segment_cell_tests =
            slice_cap_differential ? 1u : (pass ? 1u : 2'000'000u);
        auto& runtime = fixture.runtime;
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        begin_page_runtime(runtime, source, 71u + pass, options, program, report);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        bool work_observed = false, boundary_cursor_observed = false;
        bool first_submission_seen = false, later_proof_observed = false, full_submission_seen = false;
        do {
            require(std::chrono::steady_clock::now() < deadline, "Height schedule finite WORK drain");
            uint64_t checked_hash = 0u;
            require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire,
                uint32_t(wire.segments.size()), checked_hash) && checked_hash == full_hash,
                "Height schedule cannot change any complete accepted wire input");
            const auto previous_receipt_serial = runtime.candidate.completion_receipt_serial;
            const bool resuming_work = runtime.candidate.work_continuation_pending;
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1u, options, report),
                "Height schedule dispatch");
            if (proof_transition && runtime.candidate.dispatch_pending &&
                runtime.candidate.completion_receipt_serial != previous_receipt_serial) {
                GLuint complete = 2u;
                glGetUniformuiv(program, proof_location, &complete);
                require(glGetError() == GL_NO_ERROR, "Height transition read actual submitted uniform");
                require(complete <= 1u, "Height transition submitted history proof must be boolean");
                if (!full_submission_seen && runtime.candidate.applied_segment_count == wire.segments.size()) {
                    full_submission_seen = true;
                    std::cout << "HeightProofTransition pass=" << pass << " repeat_interior=" << repeat_interior
                        << " stage=full_submission complete=" << complete << " input_frozen=" << runtime.height_fast_drain_input_frozen
                        << " gpu_prefix=" << runtime.candidate.applied_segment_count << " retained=" << wire.segments.size()
                        << " full_wire_hash=" << full_hash << '\n';
                }
                if (!first_submission_seen) {
                    const uint32_t first_prefix = slice_cap_differential && !pass ? 2u : 1u;
                    require(runtime.candidate.applied_segment_count == first_prefix && wire.segments.size() == 2u,
                        "Height transition fixture must submit its requested initial slice of the same complete wire");
                    const auto pending_header = runtime.candidate.hierarchy.header_ssbo;
                    const auto pending_receipt = runtime.candidate.completion_receipt_serial;
                    const auto ready_header = runtime.ready.hierarchy.header_ssbo;
                    const auto publication = runtime.publication_serial;
                    const auto incarnation = runtime.observation_incarnation;
                    const bool was_frozen = runtime.height_fast_drain_input_frozen;
                    GpuPaintPersistentHierarchyWorkingRuntimeReport rejected_report;
                    require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, rejected_replacement,
                        program, 1u, options, rejected_report) == Status::InvalidArgument,
                        "Height same-serial different complete wire must reject before pending work or proof is changed");
                    require(runtime.latest_requested_update_serial == 1u && runtime.latest_requested_wire_hash == full_hash &&
                        runtime.candidate.dispatch_pending && runtime.candidate.hierarchy.header_ssbo == pending_header &&
                        runtime.candidate.completion_receipt_serial == pending_receipt &&
                        runtime.ready.hierarchy.header_ssbo == ready_header && runtime.publication_serial == publication &&
                        runtime.observation_incarnation == incarnation && runtime.height_fast_drain_input_frozen == was_frozen &&
                        source_bytes() == immutable_bytes && owner->current_page_baseline().receipt == initial.receipt &&
                        owner->current_page_baseline().semantic_identity == initial.semantic_identity && owner->history_size() == 0u,
                        "Height rejected replacement must preserve accepted identity, pending receipt, READY, source and authority");
                    std::cout << "HeightAcceptedReplacementRejected pass=" << pass << " accepted_full_wire_hash=" << full_hash
                        << " rejected_full_wire_hash=" << replacement_hash << " pending_receipt=" << pending_receipt
                        << " unchanged_source=1 unchanged_authority=1\n";
                    first_submission_seen = true;
                    std::cout << "HeightProofTransition pass=" << pass << " stage=first_submission complete=" << complete
                        << " input_frozen=" << runtime.height_fast_drain_input_frozen
                        << " gpu_prefix=" << runtime.candidate.applied_segment_count
                        << " retained=2 full_wire_hash=" << full_hash << '\n';
                } else if (!later_proof_observed) {
                    require(runtime.height_fast_drain_input_frozen, "Height transition later submission follows public input seal");
                    later_proof_observed = true;
                    std::cout << "HeightProofTransition pass=" << pass << " stage=after_seal complete=" << complete
                        << " gpu_prefix=" << runtime.candidate.applied_segment_count << " retained=2"
                        << " resuming_work=" << resuming_work << " full_wire_hash=" << full_hash << '\n';
                }
            }
            require(gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire), "Height schedule input freeze");
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height schedule poll");
            if ((pass || slice_cap_differential) && runtime.candidate.work_continuation_pending && !runtime.candidate.dispatch_pending &&
                (proof_transition || runtime.candidate.applied_segment_count == wire.segments.size()) && !boundary_cursor_observed) {
                const auto count = runtime.candidate.continuation_frontier_count;
                require(count > 0u && count <= options.frontier_capacity, "Height schedule bounded retained WORK frontier");
                std::vector<GpuPaintPersistentHierarchyWorkingFrontierGpuRecord> retained(count);
                const GLuint buffer = runtime.candidate.continuation_frontier_is_a ?
                    runtime.frontier_a_ssbo : runtime.frontier_b_ssbo;
                GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
                glBindBuffer(GL_COPY_READ_BUFFER, buffer);
                glGetBufferSubData(GL_COPY_READ_BUFFER, 0, GLsizeiptr(retained.size() * sizeof(retained.front())), retained.data());
                glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
                require(glGetError() == GL_NO_ERROR, "Height schedule actual retained cursor readback");
                for (const auto& frontier : retained)
                    if (frontier.facet_id < 2u &&
                        (frontier.reserved & kGpuPaintPersistentHierarchyWorkingFrontierContinuation) != 0u) {
                        boundary_cursor_observed = true;
                        std::cout << "HeightScheduleBoundaryCursor facet=" << frontier.facet_id
                            << " level=" << frontier.level << " frontier_count=" << count
                            << " history_cursor=" << frontier.history_cursor << " consumed_samples=" << frontier.sample_count
                            << " accumulator_flags=" << frontier.accumulation_flags << " full_wire_hash=" << full_hash << '\n';
                    }
            }
            work_observed |= runtime.candidate.work_continuation_pending || report.work_cursor_continuation ||
                runtime.continuation_pause_count != 0u;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
            runtime.ready.applied_segment_count != wire.segments.size() || runtime.candidate.dispatch_pending);
        const auto receipt = seal_page_result(runtime, wire, program, options, owner,
            GpuPaintCanonicalPageAuthorityOperation::HeightRange);
        identities[pass] = receipt->page_semantic_identity();
        snapshots[pass] = page_snapshot(receipt);
        require(std::any_of(snapshots[pass].nodes.begin(), snapshots[pass].nodes.end(), [=](const auto& node) {
            return node.key.facet_id == 2u && node.kind == SurfacePaintHierarchyNodeKind::Uniform &&
                uint32_t(node.state) == target_state;
        }), "Height schedule interior facet must provide a real changed terminal value");
        const auto unchanged = owner->current_page_baseline();
        require(source_bytes() == immutable_bytes && unchanged.revision == initial.revision &&
            unchanged.semantic_identity == initial.semantic_identity && unchanged.receipt == initial.receipt &&
            unchanged.canonical_source == initial.canonical_source && unchanged.archive == initial.archive &&
            owner->history_size() == 0u, "Height schedule must retain the exact immutable source and authority");
        require(!proof_transition || (first_submission_seen && later_proof_observed),
            "Height transition must observe actual first and sealed later GPU submissions");
        require(!repeat_interior || full_submission_seen,
            "Height repeated-interior fixture must actually submit the complete retained history");
        if (proof_transition && pass == 0u) {
            SurfacePaintSparseHierarchy reference;
            require(surface_paint_hierarchy_from_canonical_snapshot(snapshots[pass], reference), "Height transition reference tree");
            std::cout << "HeightProofTransitionReference logical_nodes=" << identities[pass].logical_node_count
                << " canonical_nodes=" << snapshots[pass].nodes.size() << " source_nondegenerate=1\n";
            for (uint32_t facet = 0u; facet < 2u; ++facet)
                for (uint32_t child = 0u; child < 4u; ++child) {
                    SurfacePaintCellKey key;
                    SurfacePaintState state;
                    require(surface_paint_child_cell_key(surface_paint_root_cell_key(facet), SurfacePaintChild(child), key),
                        "Height transition diagnostic dyadic key");
                    const bool uniform = reference.resolve_visible_state(key, state);
                    std::cout << "HeightProofTransitionReferenceCell facet=" << facet << " child=" << child
                        << " uniform=" << uniform << " state=" << (uniform ? unsigned(state) : UINT32_MAX) << '\n';
                }
        }
        require((!pass && !slice_cap_differential) || (work_observed && boundary_cursor_observed),
            "Height schedule pressure must suspend a real boundary interval, not only defer an untouched frontier");
        std::cout << "HeightSchedule erase=" << erase << " repeated_interval=" << repeated_interval
            << " proof_transition=" << proof_transition << " repeat_interior=" << repeat_interior
            << " slice_cap_differential=" << slice_cap_differential
            << " slice_cap=" << options.max_segments_per_continuation_slice
            << " pass=" << pass << " full_wire_hash=" << full_hash
            << " same_source=1 source_bytes_unchanged=1 source_visible=" << initial.semantic_identity.visible_hash
            << " descriptors=" << wire.segments.size() << " roots=" << wire.roots.size()
            << " max_tests=" << options.max_segment_cell_tests << " work_observed=" << work_observed
            << " boundary_cursor_observed=" << boundary_cursor_observed
            << " archive_checkpoints=" << runtime.cow_checkpoint_count
            << " logical_nodes=" << identities[pass].logical_node_count << " visible=" << identities[pass].visible_hash
            << " structure=" << identities[pass].structure_hash << " canonical_nodes=" << snapshots[pass].nodes.size() << '\n';
    }
    if (repeated_interval) {
        bool target_seen = false, baseline_seen = false;
        for (const auto& node : snapshots[0].nodes) if (node.key.facet_id < 2u &&
            node.kind == SurfacePaintHierarchyNodeKind::Uniform) {
            target_seen |= uint32_t(node.state) == target_state;
            baseline_seen |= uint32_t(node.state) == baseline_state;
        }
        require(target_seen && baseline_seen,
            "Height repeated-interval reference must retain both categorical states on its boundary facets");
    }
    const bool canonical_equal = snapshots[0] == snapshots[1], identity_equal = identities[0] == identities[1];
    std::cout << "HeightScheduleComparison canonical_equal=" << canonical_equal << " identity_equal=" << identity_equal << '\n';
    if (!canonical_equal && proof_transition) {
        SurfacePaintSparseHierarchy pressured;
        require(surface_paint_hierarchy_from_canonical_snapshot(snapshots[1], pressured), "Height transition pressured tree");
        for (const auto& node : snapshots[0].nodes) if (node.key.facet_id < 2u &&
            node.kind == SurfacePaintHierarchyNodeKind::Uniform) {
            SurfacePaintState state;
            if (pressured.resolve_visible_state(node.key, state) && state != node.state) {
                SurfacePaintDyadicTriangle cell;
                require(surface_paint_cell_dyadic_triangle(node.key, cell), "Height transition mismatch whole-leaf geometry");
                std::cout << "HeightProofTransitionLeafMismatch facet=" << node.key.facet_id
                    << " level=" << node.key.level << " path=" << node.key.child_path
                    << " reference_state=" << unsigned(node.state) << " work_state=" << unsigned(state)
                    << " whole_leaf_differs=1 source_nondegenerate=1 vertex_barycentric_denominator=" << (uint64_t(1) << cell.level);
                for (const auto& vertex : cell.vertices)
                    std::cout << " barycentric_num=" << vertex.numerator[0] << ',' << vertex.numerator[1] << ',' << vertex.numerator[2];
                std::cout << '\n';
                break;
            }
        }
    }
    if (!canonical_equal) {
        const bool reference_uniform = std::all_of(snapshots[0].nodes.begin(), snapshots[0].nodes.end(), [=](const auto& node) {
            return node.key.facet_id >= 2u ||
                (node.kind == SurfacePaintHierarchyNodeKind::Uniform && uint32_t(node.state) == baseline_state);
        }) && uint32_t(snapshots[0].default_state) == baseline_state;
        const auto mismatch = std::find_if(snapshots[1].nodes.begin(), snapshots[1].nodes.end(), [=](const auto& node) {
            return node.key.facet_id < 2u && node.kind == SurfacePaintHierarchyNodeKind::Uniform &&
                uint32_t(node.state) == target_state;
        });
        if (reference_uniform && mismatch != snapshots[1].nodes.end()) {
            SurfacePaintDyadicTriangle cell;
            require(surface_paint_cell_dyadic_triangle(mismatch->key, cell), "Height schedule mismatch exact dyadic geometry");
            const auto& root = wire.roots.at(mismatch->key.facet_id);
            const int32_t xyz[3][3]{{root.ax,root.ay,root.az},{root.bx,root.by,root.bz},{root.cx,root.cy,root.cz}};
            std::cout << "HeightScheduleLeafMismatch facet=" << mismatch->key.facet_id << " level=" << cell.level
                << " path=" << mismatch->key.child_path << " reference_state=" << baseline_state << " work_state=" << target_state
                << " whole_leaf_differs=1 source_nondegenerate=1 q_world=1/1024 vertex_denominator=" << (uint64_t(1) << cell.level);
            for (const auto& vertex : cell.vertices) {
                std::cout << " vertex_num=";
                for (unsigned axis = 0u; axis < 3u; ++axis) {
                    int64_t coordinate = 0;
                    for (unsigned corner = 0u; corner < 3u; ++corner)
                        coordinate += int64_t(vertex.numerator[corner]) * xyz[corner][axis];
                    std::cout << coordinate << ',';
                }
            }
            std::cout << '\n';
        }
    }
    require(canonical_equal && identity_equal,
        "HEIGHT_WORK_SCHEDULE_RED: same full frozen Height wire and immutable Page must preserve the exact complete categorical result across WORK budgets and slice caps");
}

// Compare one complete accepted Height wire across an exact-suffix coordinate rebase.
// Both passes publish the same prefix before physical Up; only pass 1 retires its first descriptor.
static void test_height_compaction_proof_invariance(GLuint program, GLuint publish_program)
{
    constexpr uint32_t facets = 5u;
    Fixture fixture(facets);
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        facets, true, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    options.archive_checkpoint_pages = UINT32_MAX;
    options.frontier_capacity = 64u;
    options.cow_override_page_initial_capacity = options.cow_override_page_minimum_capacity = 64u;
    options.cow_override_page_max_capacity = 1024u;
    options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 2u;
    options.max_segment_cell_tests = options.continuation_max_segment_cell_tests = 2'000'000u;
    const auto source = default_page_source(program, publish_program, facets, 0u, options);
    const auto owner = source->canonical_store_owner();
    const auto initial = owner->current_page_baseline();
    const auto view = source->base_view();
    const std::array<GLuint,4> buffers{{view.header_ssbo, view.root_ssbo, view.child_block_ssbo, view.pool_slot_ssbo}};
    const auto source_bytes = [&]() {
        std::array<std::vector<unsigned char>,4> bytes;
        GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
        for (size_t i = 0u; i < buffers.size(); ++i) {
            require(buffers[i] && glIsBuffer(buffers[i]), "Height compaction immutable source buffer");
            glBindBuffer(GL_COPY_READ_BUFFER, buffers[i]);
            GLint64 size = 0; glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &size);
            require(size > 0 && size <= 4096, "Height compaction bounded source readback");
            bytes[i].resize(size_t(size));
            glGetBufferSubData(GL_COPY_READ_BUFFER, 0, GLsizeiptr(size), bytes[i].data());
        }
        glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
        require(glGetError() == GL_NO_ERROR, "Height compaction source readback");
        return bytes;
    };
    const auto immutable = source_bytes();
    GpuPaintPersistentHierarchyWorkingWire original;
    GpuPaintPersistentHierarchyWorkingWireAppendState original_append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    for (uint32_t descriptor = 0u; descriptor < 3u; ++descriptor) {
        GpuPaintPersistentHierarchyWorkingSegment segment;
        segment.operation = GpuPaintWorkingOperation::HeightRange;
        auto& fp = segment.fixed_point;
        fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 3u;
        fp.max_lod = 12u; fp.coordinate_error_q = 14u; fp.inside_proof_enabled = 1u;
        fp.inside_radius_q = 386u; fp.outside_radius_q = 414u; fp.precision_edge_limit_q = 64u;
        segment.coverage.coverage_radius_q = 400u;
        const uint32_t first = descriptor == 0u ? 0u : (descriptor == 1u ? 2u : 3u);
        const uint32_t count = descriptor == 1u ? 1u : 2u;
        for (uint32_t i = 0u; i < count; ++i) {
            GpuPaintSparseFixedPointRootGpuRecord root;
            root.facet_id = first + i;
            root.ax = root.cx = int32_t(root.facet_id * 2048u); root.bx = root.ax + 1024;
            root.by = root.ay = 0; root.cy = 1024;
            root.az = descriptor == 1u ? 1000 : (i == 0u ? 350 : 0);
            root.bz = root.cz = descriptor == 1u ? 1100 : (i == 0u ? 450 : 0);
            segment.roots.emplace_back(root);
        }
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 2u, facets,
            original, original_append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
            "Height compaction complete disjoint accepted input");
    }
    uint64_t original_hash = 0u;
    require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(original, 3u, original_hash),
        "Height compaction original accepted identity");
    const GLint proof_location = glGetUniformLocation(program, "u_height_history_complete");
    require(proof_location >= 0, "Height compaction actual proof uniform");
    std::array<SurfacePaintHierarchySnapshot,2> snapshots;
    std::array<GpuPaintPageSemanticIdentityV2,2> identities;
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        gpu_paint_persistent_hierarchy_working_release(fixture.runtime);
        auto& runtime = fixture.runtime;
        auto wire = original;
        auto append = original_append;
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        begin_page_runtime(runtime, source, 81u + pass, options, program, report);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        bool prefix_proof_seen = false;
        GLuint prefix_proof = 2u;
        while (!runtime.ready.publication_verified || runtime.ready.applied_segment_count != 2u ||
               runtime.candidate.dispatch_pending) {
            require(std::chrono::steady_clock::now() < deadline, "Height compaction prefix timeout");
            const auto previous = runtime.candidate.completion_receipt_serial;
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1u, options, report),
                "Height compaction prefix dispatch");
            if (runtime.candidate.dispatch_pending && runtime.candidate.completion_receipt_serial != previous) {
                GLuint complete = 2u; glGetUniformuiv(program, proof_location, &complete);
                require(glGetError() == GL_NO_ERROR && complete <= 1u,
                    "Height compaction actual prefix history proof must be boolean");
                prefix_proof = complete;
                prefix_proof_seen = true;
            }
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height compaction prefix poll");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(prefix_proof_seen && runtime.ready.continuation_pending && runtime.ready.cow_root_override_count != 0u,
            "Height compaction needs a real painted READY prefix and an untouched suffix");
        // The initial two-descriptor slice publishes before physical Up. This
        // avoids creating an older shared parent and isolates coordinate rebase
        // from checkpoint scheduling and from classification-proof qualification.
        if (pass) {
            GpuPaintPersistentHierarchyWorkingWire suffix;
            GpuPaintPersistentHierarchyWorkingWireAppendState suffix_append;
            require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(wire, append, 1u, facets,
                suffix, suffix_append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                "Height compaction exact suffix construction");
            require(gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(runtime, wire, suffix,
                1u, wire_report.compacted_root_record_count, 1u, report) == Status::Success,
                "Height compaction verified public rebase");
            wire = std::move(suffix); append = std::move(suffix_append);
            auto no_archive = options;
            no_archive.archive_page_checkpoints = false;
            const auto ready_header = runtime.ready.hierarchy.header_ssbo;
            const auto ready_roots = runtime.ready.cow_override_ssbo;
            const auto publication = runtime.publication_serial;
            require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1u, no_archive, report) ==
                    Status::SourceStale && runtime.ready.publication_verified &&
                    runtime.ready.hierarchy.header_ssbo == ready_header && runtime.ready.cow_override_ssbo == ready_roots &&
                    runtime.publication_serial == publication && runtime.ready.applied_segment_count == 1u &&
                    source_bytes() == immutable && owner->current_page_baseline().receipt == initial.receipt &&
                    owner->current_page_baseline().semantic_identity == initial.semantic_identity && owner->history_size() == 0u,
                "Height compacted suffix without a materialized seed must fail closed and preserve exact READY and authority");
            std::cout << "HeightCompactionUnmaterializedSeedRejected original_full_wire_hash=" << original_hash
                << " preserved_READY=1 preserved_authority=1\n";
        }
        require(runtime.wire_base_segment_count == pass && runtime.ready.applied_segment_count == 2u - pass,
            "Height compaction must change only the retained wire coordinate system");
        require(gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire),
            "Height compaction seal the same accepted input after optional exact suffix rebase");
        bool suffix_proof_seen = false;
        GLuint suffix_proof = 2u;
        do {
            require(std::chrono::steady_clock::now() < deadline, "Height compaction suffix timeout");
            uint64_t checked = 0u;
            require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(original, 3u, checked) && checked == original_hash,
                "Height compaction original accepted wire remains exact");
            const auto previous = runtime.candidate.completion_receipt_serial;
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1u, options, report),
                "Height compaction suffix dispatch");
            if (runtime.candidate.dispatch_pending && runtime.candidate.completion_receipt_serial != previous) {
                glGetUniformuiv(program, proof_location, &suffix_proof);
                require(glGetError() == GL_NO_ERROR && suffix_proof <= 1u, "Height compaction actual suffix proof");
                suffix_proof_seen = true;
            }
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height compaction suffix poll");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
                 runtime.ready.applied_segment_count != wire.segments.size() || runtime.candidate.dispatch_pending);
        require(suffix_proof_seen, "Height compaction must submit real suffix work");
        const auto receipt = seal_page_result(runtime, wire, program, options, owner,
            GpuPaintCanonicalPageAuthorityOperation::HeightRange);
        identities[pass] = receipt->page_semantic_identity();
        snapshots[pass] = page_snapshot(receipt);
        std::cout << "HeightCompactionFullSnapshot pass=" << pass << " wire_base=" << runtime.wire_base_segment_count
            << " prefix_proof=" << prefix_proof << " suffix_proof=" << suffix_proof
            << " logical_nodes=" << identities[pass].logical_node_count << " canonical_nodes=" << snapshots[pass].nodes.size() << '\n';
        for (const auto& node : snapshots[pass].nodes)
            std::cout << "HeightCompactionFullNode pass=" << pass << " facet=" << node.key.facet_id
                << " level=" << node.key.level << " path=" << node.key.child_path
                << " kind=" << unsigned(node.kind) << " state=" << unsigned(node.state) << '\n';
        for (uint32_t facet : {1u, 4u})
            require(std::any_of(snapshots[pass].nodes.begin(), snapshots[pass].nodes.end(), [=](const auto& node) {
                return node.key.facet_id == facet && node.kind == SurfacePaintHierarchyNodeKind::Uniform &&
                    uint32_t(node.state) == 2u;
            }), "Height compaction must retain real prefix and suffix target-state edits");
        const auto unchanged = owner->current_page_baseline();
        require(source_bytes() == immutable && unchanged.revision == initial.revision &&
            unchanged.semantic_identity == initial.semantic_identity && unchanged.receipt == initial.receipt &&
            unchanged.canonical_source == initial.canonical_source && unchanged.archive == initial.archive &&
            owner->history_size() == 0u, "Height compaction must retain immutable source, authority and history");
        std::cout << "HeightCompactionProof pass=" << pass << " original_full_wire_hash=" << original_hash
            << " original_descriptors=3 original_roots=5 prefix_proof=" << prefix_proof << " suffix_proof=" << suffix_proof
            << " wire_base=" << runtime.wire_base_segment_count << " retained=" << wire.segments.size()
            << " archive_checkpoints=" << runtime.cow_checkpoint_count
            << " logical_nodes=" << identities[pass].logical_node_count << " visible=" << identities[pass].visible_hash
            << " structure=" << identities[pass].structure_hash << " canonical_nodes=" << snapshots[pass].nodes.size() << '\n';
        SurfacePaintSparseHierarchy tree;
        require(surface_paint_hierarchy_from_canonical_snapshot(snapshots[pass], tree), "Height compaction diagnostic tree");
        for (uint32_t child = 0u; child < 4u; ++child) {
            SurfacePaintCellKey key; SurfacePaintState state;
            require(surface_paint_child_cell_key(surface_paint_root_cell_key(3u), SurfacePaintChild(child), key),
                "Height compaction untouched suffix diagnostic cell");
            const bool uniform = tree.resolve_visible_state(key, state);
            std::cout << "HeightCompactionCell pass=" << pass << " facet=3 child=" << child
                << " uniform=" << uniform << " state=" << (uniform ? unsigned(state) : UINT32_MAX) << '\n';
        }
    }
    require(snapshots[0] == snapshots[1] && identities[0] == identities[1],
        "HEIGHT_COMPACTION_PROOF_RED: exact suffix rebase must preserve the complete categorical result of one accepted disjoint Height wire");
}


// Exercise accepted-proof lifetime through the public runtime, not a policy mock.
static void test_height_accepted_proof_lifetime(GLuint program, GLuint publish_program)
{
    constexpr uint32_t facets = 4u;
    Fixture fixture(facets);
    auto& runtime = fixture.runtime;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        facets, true, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    options.archive_checkpoint_pages = UINT32_MAX;
    options.frontier_capacity = 64u;
    options.cow_override_page_initial_capacity = options.cow_override_page_minimum_capacity = 64u;
    options.cow_override_page_max_capacity = 1024u;
    options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 2u;
    options.max_segment_cell_tests = options.continuation_max_segment_cell_tests = 1u;
    const auto source = default_page_source(program, publish_program, facets, 0u, options);
    const auto owner = source->canonical_store_owner();
    const auto baseline = owner->current_page_baseline();
    const auto source_view = source->base_view();
    const std::vector<GLuint> source_ids{source_view.header_ssbo, source_view.root_ssbo,
        source_view.child_block_ssbo, source_view.pool_slot_ssbo};
    const auto read_buffers = [&](const std::vector<GLuint>& ids) {
        std::vector<std::vector<unsigned char>> bytes;
        GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
        for (const auto id : ids) {
            require(id && glIsBuffer(id), "Height lifetime retained physical buffer");
            glBindBuffer(GL_COPY_READ_BUFFER, id);
            GLint64 size = 0; glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &size);
            require(size > 0 && size <= 16 * 1024 * 1024, "Height lifetime bounded physical readback");
            bytes.emplace_back(size_t(size));
            glGetBufferSubData(GL_COPY_READ_BUFFER, 0, GLsizeiptr(size), bytes.back().data());
        }
        glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
        require(glGetError() == GL_NO_ERROR, "Height lifetime physical readback");
        return bytes;
    };
    const auto immutable = read_buffers(source_ids);
    const auto unchanged_source = [&]() {
        const auto current = owner->current_page_baseline();
        return read_buffers(source_ids) == immutable && current.revision == baseline.revision &&
            current.receipt == baseline.receipt && current.archive == baseline.archive &&
            current.canonical_source == baseline.canonical_source && current.semantic_identity == baseline.semantic_identity &&
            owner->history_size() == 0u;
    };
    const auto private_ids = [&]() {
        const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        std::vector<GLuint> ids;
        for (const auto id : {runtime.ready.hierarchy.header_ssbo, runtime.ready.cow_override_ssbo,
             runtime.ready.dispatch_evidence_ssbo, runtime.candidate.hierarchy.header_ssbo,
             runtime.candidate.cow_override_ssbo, runtime.candidate.dispatch_evidence_ssbo,
             view.cow_parent_override_ssbo, runtime.frontier_a_ssbo, runtime.frontier_b_ssbo,
             runtime.control_ssbo, runtime.segment_ssbo, runtime.fixed_root_ssbo, runtime.history_node_ssbo,
             runtime.history_facet_head_ssbo, runtime.completion_receipt_ssbo})
            if (id && std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
        return ids;
    };
    const auto segment = [&](std::initializer_list<uint32_t> ids, bool outside) {
        GpuPaintPersistentHierarchyWorkingSegment result;
        result.operation = GpuPaintWorkingOperation::HeightRange;
        auto& fp = result.fixed_point;
        fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 3u;
        fp.max_lod = 12u; fp.coordinate_error_q = 14u; fp.inside_proof_enabled = 1u;
        fp.inside_radius_q = 386u; fp.outside_radius_q = 414u; fp.precision_edge_limit_q = 64u;
        result.coverage.coverage_radius_q = 400u;
        for (const auto facet : ids) {
            GpuPaintSparseFixedPointRootGpuRecord root;
            root.facet_id = facet; root.ax = root.cx = int32_t(facet * 2048u); root.bx = root.ax + 1024;
            root.ay = root.by = 0; root.cy = 1024;
            root.az = outside ? 1000 : (facet == 2u ? 0 : 350);
            root.bz = root.cz = outside ? 1100 : (facet == 2u ? 0 : 450);
            result.roots.push_back(root);
        }
        return result;
    };
    const auto a = segment({0u, 1u, 2u}, false);
    const auto b = segment({3u}, true);
    const auto c = segment({0u}, true); // Revoke singleton0 without changing its earlier boundary interval.
    const auto build = [&](uint32_t target, std::initializer_list<GpuPaintPersistentHierarchyWorkingSegment> segments) {
        std::pair<GpuPaintPersistentHierarchyWorkingWire, GpuPaintPersistentHierarchyWorkingWireAppendState> result;
        GpuPaintPersistentHierarchyWorkingReport report;
        for (const auto& item : segments)
            require(gpu_paint_append_persistent_hierarchy_working_wire(item, target, facets,
                result.first, result.second, report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                "Height lifetime public complete wire construction");
        return result;
    };
    const auto single = build(2u, {a});
    const auto complete = build(2u, {a, c});
    const auto wrong = build(3u, {a, c});
    const auto hash = [&](const auto& wire) {
        uint64_t result = 0u;
        require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire,
            uint32_t(wire.segments.size()), result), "Height lifetime validating complete input hash");
        return result;
    };
    const auto complete_hash = hash(complete.first);
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    const auto begin = [&](uint64_t stroke) {
        gpu_paint_persistent_hierarchy_working_release(runtime);
        begin_page_runtime(runtime, source, stroke, options, program, report);
    };
    const auto first_work = [&]() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        for (;;) {
            require(std::chrono::steady_clock::now() < deadline, "Height lifetime first WORK timeout");
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, single.first, program, 1u,
                options, report), "Height lifetime initial singleton dispatch");
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height lifetime initial singleton poll");
            if (!runtime.candidate.dispatch_pending && runtime.candidate.work_continuation_pending) {
                const auto count = runtime.candidate.continuation_frontier_count;
                require(count && count <= options.frontier_capacity, "Height lifetime bounded actual WORK frontier");
                std::vector<GpuPaintPersistentHierarchyWorkingFrontierGpuRecord> front(count);
                GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
                glBindBuffer(GL_COPY_READ_BUFFER, runtime.candidate.continuation_frontier_is_a ?
                    runtime.frontier_a_ssbo : runtime.frontier_b_ssbo);
                glGetBufferSubData(GL_COPY_READ_BUFFER, 0, GLsizeiptr(front.size() * sizeof(front.front())), front.data());
                glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
                require(glGetError() == GL_NO_ERROR, "Height lifetime actual boundary cursor readback");
                if (std::any_of(front.begin(), front.end(), [](const auto& item) {
                    return item.facet_id < 2u && (item.reserved & kGpuPaintPersistentHierarchyWorkingFrontierContinuation) != 0u;
                })) return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    const auto drain = [&](const auto& wire, uint64_t serial, uint64_t replay_from = 0u, bool freeze = true) {
        const auto expected_hash = hash(wire);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        bool replay_seen = false;
        do {
            require(std::chrono::steady_clock::now() < deadline && hash(wire) == expected_hash,
                "Height lifetime finite drain of unchanged full input");
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, serial,
                options, report), "Height lifetime drain dispatch");
            if (replay_from && !replay_seen && runtime.observation_incarnation != replay_from) {
                replay_seen = true;
                // Check the accepted identity at the swap itself, before any retry can re-register it.
                require(runtime.latest_requested_update_serial == serial && runtime.latest_requested_wire_hash == expected_hash &&
                    report.update_serial == serial && !runtime.candidate.dispatch_pending,
                    "Height original-source replay must preserve the accepted serial/hash at the atomic swap");
                const auto ids = private_ids(); const auto bytes = read_buffers(ids);
                const auto incarnation = runtime.observation_incarnation;
                GpuPaintPersistentHierarchyWorkingRuntimeReport rejected;
                require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, single.first, program, 1u,
                    options, rejected) == Status::InvalidArgument,
                    "Height replay cannot accept the obsolete serial before legitimate retry");
                require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wrong.first, program, serial,
                    options, rejected) == Status::InvalidArgument && runtime.latest_requested_update_serial == serial &&
                    runtime.latest_requested_wire_hash == expected_hash && runtime.observation_incarnation == incarnation &&
                    read_buffers(ids) == bytes && unchanged_source(),
                    "Height replay must reject same-serial replacement without changing source or pending ownership");
                std::cout << "HeightProofLifetime replay_identity_preserved=1 accepted_serial=" << serial
                    << " full_wire_hash=" << expected_hash << " original_source_rearmed=1\n";
            }
            if (freeze) (void)gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire);
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height lifetime drain poll");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
            runtime.ready.update_serial != serial || runtime.ready.applied_segment_count != wire.segments.size() ||
            runtime.candidate.dispatch_pending);
        require(!replay_from || replay_seen, "Height revoked singleton must actually rearm the original source");
        require(!freeze || gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire),
            "Height lifetime exact final accepted input seal");
        require(unchanged_source(), "Height lifetime immutable source and empty product history");
    };
    begin(91u); drain(single.first, 1u);
    const auto single_receipt = seal_page_result(runtime, single.first, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange);
    const auto single_snapshot = page_snapshot(single_receipt);
    begin(92u); drain(complete.first, 2u);
    const auto full_receipt = seal_page_result(runtime, complete.first, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange, 2u);
    const auto full_snapshot = page_snapshot(full_receipt);
    require(full_snapshot != single_snapshot, "Height lifetime repeated reference must change a genuine boundary categorical result");
    SurfacePaintSparseHierarchy full_tree;
    require(surface_paint_hierarchy_from_canonical_snapshot(full_snapshot, full_tree), "Height lifetime full reference tree");
    SurfacePaintCellKey child; SurfacePaintState state;
    require(surface_paint_child_cell_key(surface_paint_root_cell_key(0u), SurfacePaintChild(0), child) &&
        full_tree.resolve_visible_state(child, state) && uint32_t(state) == 2u,
        "Height lifetime repeated boundary must contain a real target-state whole leaf");
    const auto check_full_result = [&]() {
        const auto result = seal_page_result(runtime, complete.first, program, options, owner,
            GpuPaintCanonicalPageAuthorityOperation::HeightRange, 2u);
        require(page_snapshot(result) == full_snapshot && result->page_semantic_identity() == full_receipt->page_semantic_identity(),
            "Height accepted append must exactly match the same full wire from the immutable original source");
    };
    begin(93u); first_work();
    const auto first_incarnation = runtime.observation_incarnation;
    drain(complete.first, 2u, first_incarnation); check_full_result();

    // Two new occurrences may make a formerly untouched facet repeated without revoking an old certificate.
    auto new_facet_inside = b;
    for (auto& root : new_facet_inside.roots) {
        root.az -= 1050; root.bz -= 1050; root.cz -= 1050;
    }
    const auto new_facet_complete = build(2u, {a, b, new_facet_inside});
    const auto new_facet_hash = hash(new_facet_complete.first);
    require(std::none_of(single.first.roots.begin(), single.first.roots.end(), [](const auto& root) {
        return root.facet_id == 3u;
    }) && std::count_if(new_facet_complete.first.roots.begin(), new_facet_complete.first.roots.end(), [](const auto& root) {
        return root.facet_id == 3u;
    }) == 2, "Height new-only repeat requires no old facet3 occurrence and exactly two new intervals");
    begin(100u); drain(new_facet_complete.first, 2u);
    const auto new_facet_reference = seal_page_result(runtime, new_facet_complete.first, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange, 2u);
    const auto new_facet_snapshot = page_snapshot(new_facet_reference);
    SurfacePaintSparseHierarchy new_facet_tree;
    SurfacePaintState new_facet_state;
    require(new_facet_snapshot != single_snapshot &&
        surface_paint_hierarchy_from_canonical_snapshot(new_facet_snapshot, new_facet_tree) &&
        new_facet_tree.resolve_visible_state(surface_paint_root_cell_key(3u), new_facet_state) && uint32_t(new_facet_state) == 2u,
        "Height new-only repeat reference must add a real whole-facet target value");
    begin(101u); drain(single.first, 1u, 0u, false);
    require(runtime.ready.publication_verified && runtime.ready.update_serial == 1u &&
        runtime.ready.applied_segment_count == single.first.segments.size() &&
        runtime.uploaded_segment_count == single.first.segments.size() && !runtime.candidate.dispatch_pending,
        "Height new-only repeat must follow a real classified complete A receipt");
    const auto new_facet_incarnation = runtime.observation_incarnation;
    drain(new_facet_complete.first, 2u);
    require(runtime.observation_incarnation == new_facet_incarnation &&
        runtime.latest_requested_update_serial == 2u && runtime.latest_requested_wire_hash == new_facet_hash,
        "Height old0-to2 in one accepted append must not rearm the original source");
    const auto new_facet_appended = seal_page_result(runtime, new_facet_complete.first, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange, 2u);
    require(page_snapshot(new_facet_appended) == new_facet_snapshot &&
        new_facet_appended->page_semantic_identity() == new_facet_reference->page_semantic_identity() &&
        hash(new_facet_complete.first) == new_facet_hash && unchanged_source(),
        "Height new-only repeated append must exactly match its same full-wire reference without source or history mutation");
    std::cout << "HeightProofLifetime new_only_repeat_no_rearm=1 old0_to2=1 accepted_full_wire_hash=" << new_facet_hash
        << " classified_prefix_segments=" << single.first.segments.size()
        << " complete_segments=" << new_facet_complete.first.segments.size() << " exact_snapshot_and_page=1\n";

    // A new accepted append is Busy while the old receipt owns in-flight storage.
    begin(94u);
    check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, single.first, program, 1u, options, report),
        "Height lifetime pending first dispatch");
    require(runtime.candidate.dispatch_pending && runtime.candidate.completion_fence,
        "Height lifetime needs a real owned pending GPU receipt");
    const auto pending_header = runtime.candidate.hierarchy.header_ssbo;
    const auto pending_fence = runtime.candidate.completion_fence;
    const auto pending_receipt = runtime.candidate.completion_receipt_serial;
    const auto pending_incarnation = runtime.observation_incarnation;
    struct HostLimitGuard {
        uint64_t limit = surface_paint_host_memory().stats().limit_bytes;
        uint64_t rejections = surface_paint_host_memory_thread_rejections();
        ~HostLimitGuard() { surface_paint_host_memory().set_limit(limit); surface_paint_host_memory_thread_rejections() = rejections; }
    };
    {
        HostLimitGuard restore;
        surface_paint_host_memory().set_limit(0u);
        require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, complete.first, program, 2u, options, report) == Status::Busy &&
            surface_paint_host_memory_thread_rejections() == restore.rejections,
            "Height pending accepted append must postpone essential proof allocation even under zero quota");
        require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wrong.first, program, 2u, options, report) == Status::InvalidArgument &&
            runtime.candidate.dispatch_pending && runtime.candidate.hierarchy.header_ssbo == pending_header &&
            runtime.candidate.completion_fence == pending_fence && runtime.candidate.completion_receipt_serial == pending_receipt &&
            runtime.latest_requested_update_serial == 2u && runtime.latest_requested_wire_hash == complete_hash &&
            runtime.observation_incarnation == pending_incarnation,
            "Height rejected pending same-serial mutation must retain exact receipt and accepted ownership");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (runtime.candidate.dispatch_pending) {
        require(std::chrono::steady_clock::now() < deadline, "Height lifetime pending receipt timeout");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height lifetime pending receipt poll");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto failed_ids = private_ids(); const auto failed_bytes = read_buffers(failed_ids);
    {
        HostLimitGuard restore;
        surface_paint_host_memory().set_limit(0u);
        require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, complete.first, program, 2u, options, report) == Status::AdmissionRejected &&
            report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget &&
            surface_paint_host_memory_thread_rejections() > restore.rejections &&
            runtime.observation_incarnation == pending_incarnation && !runtime.candidate.dispatch_pending &&
            read_buffers(failed_ids) == failed_bytes && unchanged_source(),
            "Height failed new proof allocation must preserve every retained physical buffer and source/history");
    }
    drain(complete.first, 2u, pending_incarnation); check_full_result();

    // A held Height drag can revisit a facet after an exact pre-Up compaction.
    const auto full_revisit = build(2u, {a, b, c});
    const auto original_revisit_hash = hash(full_revisit.first);
    begin(95u); drain(full_revisit.first, 2u);
    const auto revisit_reference = seal_page_result(runtime, full_revisit.first, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange, 2u);
    const auto revisit_snapshot = page_snapshot(revisit_reference);
    require(revisit_snapshot == full_snapshot && revisit_reference->page_semantic_identity() == full_receipt->page_semantic_identity(),
        "Height outside peer must preserve the independently executed complete repeated reference");
    begin(98u);
    auto compacted = build(2u, {a, b});
    drain(compacted.first, 1u, 0u, false);
    const auto old_receipt = seal_page_result(runtime, compacted.first, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange);
    const auto old_snapshot = page_snapshot(old_receipt);
    const auto old_identity = old_receipt->page_semantic_identity();
    require(old_snapshot == single_snapshot && old_identity == single_receipt->page_semantic_identity(),
        "Height compaction fixture retains the same real inside target and singleton boundary painting");
    GpuPaintPersistentHierarchyWorkingWire suffix;
    GpuPaintPersistentHierarchyWorkingWireAppendState suffix_append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(compacted.first, compacted.second, 1u, facets,
        suffix, suffix_append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success &&
        gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(runtime, compacted.first, suffix,
            1u, wire_report.compacted_root_record_count, 1u, report) == Status::Success && runtime.wire_base_segment_count == 1u,
        "Height lifetime public exact-suffix compaction");
    require(gpu_paint_append_persistent_hierarchy_working_wire(c, 2u, facets, suffix, suffix_append, wire_report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success, "Height lifetime valid duplicate after compacted prefix");
    const auto retained_ids = private_ids(); const auto retained_bytes = read_buffers(retained_ids);
    const auto ready_header = runtime.ready.hierarchy.header_ssbo;
    const auto ready_update = runtime.ready.update_serial, ready_hash = runtime.ready.applied_wire_prefix_hash;
    const auto revisit_status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, suffix, program, 2u, options, report);
    if (revisit_status == Status::SourceStale) {
        require(runtime.ready.publication_verified && runtime.ready.hierarchy.header_ssbo == ready_header &&
            runtime.ready.update_serial == ready_update && runtime.ready.applied_wire_prefix_hash == ready_hash &&
            read_buffers(retained_ids) == retained_bytes && page_snapshot(old_receipt) == old_snapshot &&
            old_receipt->page_semantic_identity() == old_identity && unchanged_source(),
            "Height denied compacted revisit must at least preserve the exact old painting");
        std::cout << "HeightProofLifetime compacted_revisit_safety_only=1 intent_completed=0\n";
    }
    require(revisit_status == Status::Success || revisit_status == Status::Pending ||
        revisit_status == Status::Busy || revisit_status == Status::Paused,
        "HEIGHT_VALID_COMPACTED_REVISIT_RED: valid overlapping Height input before Up needs an admitted exact replay, not SourceStale");
    // Do not hide a missing production replay owner by resubmitting the fixture's reference wire.
    drain(suffix, 2u);
    const auto revisited = seal_page_result(runtime, suffix, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange, 2u);
    require(hash(full_revisit.first) == original_revisit_hash && page_snapshot(revisited) == revisit_snapshot &&
        revisited->page_semantic_identity() == revisit_reference->page_semantic_identity() && unchanged_source(),
        "Height valid compacted revisit must exactly equal its complete accepted-history reference");
    std::cout << "HeightProofLifetime legitimate_compacted_revisit_exact=1 original_full_wire_hash=" << original_revisit_hash
        << " retained_wire_hash=" << hash(suffix) << " source_unchanged=1\n";

    // Cancel a genuine pending repeated-wire receipt, then prove a singleton rebegin is clean.
    begin(99u);
    check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, complete.first, program, 2u, options, report),
        "Height lifetime cancellable repeated dispatch");
    require(runtime.candidate.dispatch_pending, "Height lifetime cancellation needs a real pending receipt");
    const auto cancelled_header = runtime.candidate.hierarchy.header_ssbo;
    require(gpu_paint_persistent_hierarchy_working_release(runtime) && runtime.completion_receipt_ssbo == 0u &&
        !glIsBuffer(cancelled_header) && unchanged_source(), "Height cancelled proof owns no live receipt or source mutation");
    begin(100u); drain(single.first, 1u);
    const auto reentered = seal_page_result(runtime, single.first, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange);
    require(page_snapshot(reentered) == single_snapshot && reentered->page_semantic_identity() == single_receipt->page_semantic_identity() &&
        unchanged_source(), "Height cancellation/rebegin must reset multiplicity and exactly recover singleton output");
    // A newer accepted request must join an owned private seed before any new
    // essential proof allocation; it must never publish the obsolete replay.
    auto d = segment({3u}, false);
    for (auto& root : d.roots) root.az = root.bz = root.cz = 0;
    const auto latest = build(2u, {a, c, d});
    const auto wrong_latest = build(3u, {a, c, d});
    const auto latest_hash = hash(latest.first);
    begin(112u); drain(latest.first, 3u);
    const auto latest_reference = seal_page_result(runtime, latest.first, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange, 3u);
    const auto latest_snapshot = page_snapshot(latest_reference);
    SurfacePaintSparseHierarchy latest_tree;
    SurfacePaintState latest_state;
    require(latest_snapshot != full_snapshot &&
        surface_paint_hierarchy_from_canonical_snapshot(latest_snapshot, latest_tree) &&
        latest_tree.resolve_visible_state(surface_paint_root_cell_key(3u), latest_state) && uint32_t(latest_state) == 2u,
        "Height newer replay reference must add a genuine whole-facet target beside earlier repeated history");
    begin(113u); drain(single.first, 1u, 0u, false);
    const auto replay_old_ids = private_ids();
    const auto replay_old_bytes = read_buffers(replay_old_ids);
    const auto replay_old_incarnation = runtime.observation_incarnation;
    const auto replay_old_ready_header = runtime.ready.hierarchy.header_ssbo;
    const auto replay_original_pins = source->page_cache_owner()->pinned_block_count();
    const auto replay_old_preserved = [&]() {
        return runtime.observation_incarnation == replay_old_incarnation && runtime.ready.publication_verified &&
            runtime.ready.hierarchy.header_ssbo == replay_old_ready_header && runtime.ready.update_serial == 1u &&
            runtime.ready.applied_segment_count == single.first.segments.size() &&
            !runtime.candidate.dispatch_pending && read_buffers(replay_old_ids) == replay_old_bytes &&
            source->page_cache_owner()->pinned_block_count() == replay_original_pins && unchanged_source();
    };
    check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, complete.first, program, 2u, options, report),
        "Height private replay capture before newer input");
    check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height private seed first poll");
    require(gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::GpuFence &&
        replay_old_preserved() && !report.ready_prefix_published && !report.cow_checkpoint_published &&
        !report.checkpoint_wire_compaction_required,
        "Height newer input needs a real owned private seed fence with exact old READY, source and pins");
    {
        HostLimitGuard restore;
        surface_paint_host_memory().set_limit(0u);
        require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, latest.first, program, 3u, options, report) == Status::Busy &&
            surface_paint_host_memory_thread_rejections() == restore.rejections && runtime.latest_requested_update_serial == 3u &&
            runtime.latest_requested_wire_hash == latest_hash && replay_old_preserved(),
            "Height newer accepted input must defer allocation behind the actual private seed even under zero quota");
        require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wrong_latest.first, program, 3u, options, report) ==
            Status::InvalidArgument && runtime.latest_requested_update_serial == 3u &&
            runtime.latest_requested_wire_hash == latest_hash && replay_old_preserved() &&
            gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::GpuFence,
            "Height pending private seed same-serial replacement must preserve exact accepted key, receipt, painting and source");
    }
    const auto replay_seed_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    do {
        require(std::chrono::steady_clock::now() < replay_seed_deadline,
            "Height stale private seed must join after newer input; polling alone must not remain Busy forever");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height stale private seed join poll");
        require(runtime.latest_requested_update_serial == 3u && runtime.latest_requested_wire_hash == latest_hash &&
            replay_old_preserved() && !report.ready_prefix_published && !report.cow_checkpoint_published &&
            !report.checkpoint_wire_compaction_required,
            "Height obsolete private seed must join without publishing or compacting any old/private prefix");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (gpu_paint_persistent_hierarchy_working_wait_kind(runtime) != GpuPaintProgressWait::Owner);
    drain(latest.first, 3u, replay_old_incarnation);
    const auto latest_replayed = seal_page_result(runtime, latest.first, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange, 3u);
    require(page_snapshot(latest_replayed) == latest_snapshot &&
        latest_replayed->page_semantic_identity() == latest_reference->page_semantic_identity() && unchanged_source(),
        "Height superseded private replay must exactly equal the newest immutable full-history reference");
    std::cout << "HeightPrivateReplayLifetime newer_epoch_joined=1 zero_quota_busy=1 mutation_preserved=1"
        << " newest_serial=3 full_wire_hash=" << latest_hash << " exact_snapshot_and_page=1 source_unchanged=1\n";

    // Cancellation owns the private seed as well as the visible old READY.
    require(gpu_paint_persistent_hierarchy_working_release(runtime), "Height private replay pre-cancel clean release");
    const auto replay_cancel_ledger = surface_paint_host_memory().stats().used_bytes;
    begin(114u); drain(single.first, 1u, 0u, false);
    const auto replay_cancel_header = runtime.ready.hierarchy.header_ssbo;
    check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, complete.first, program, 2u, options, report),
        "Height private replay cancellable capture");
    check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height private replay cancellable seed poll");
    require(!runtime.candidate.dispatch_pending && runtime.ready.update_serial == 1u &&
        gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::GpuFence &&
        !report.ready_prefix_published && !report.cow_checkpoint_published,
        "Height private cancellation must own a genuine private seed while previous READY remains visible");
    const auto replay_cancel_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (gpu_paint_persistent_hierarchy_working_wait_kind(runtime) != GpuPaintProgressWait::Owner) {
        require(std::chrono::steady_clock::now() < replay_cancel_deadline, "Height cancellable private seed join timeout");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height cancellable private seed join");
        require(runtime.ready.hierarchy.header_ssbo == replay_cancel_header && runtime.ready.update_serial == 1u &&
            !report.ready_prefix_published && !report.cow_checkpoint_published && !report.checkpoint_wire_compaction_required,
            "Height private seed join must preserve main READY before real classification");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    do {
        require(std::chrono::steady_clock::now() < replay_cancel_deadline, "Height cancellable private classification dispatch timeout");
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, complete.first, program, 2u, options, report),
            "Height actual private classification dispatch");
        require(!runtime.candidate.dispatch_pending && runtime.ready.hierarchy.header_ssbo == replay_cancel_header &&
            runtime.ready.update_serial == 1u && !report.ready_prefix_published && !report.cow_checkpoint_published &&
            !report.checkpoint_wire_compaction_required && unchanged_source(),
            "Height actual private classification must retain prior public painting");
        if (gpu_paint_persistent_hierarchy_working_wait_kind(runtime) != GpuPaintProgressWait::GpuFence) {
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height private classification preparation poll");
            require(!report.ready_prefix_published && !report.cow_checkpoint_published &&
                !report.checkpoint_wire_compaction_required, "Height private preparation must not advertise publication");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    } while (gpu_paint_persistent_hierarchy_working_wait_kind(runtime) != GpuPaintProgressWait::GpuFence);
    {
        HostLimitGuard restore;
        surface_paint_host_memory().set_limit(0u);
        require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, latest.first, program, 3u, options, report) == Status::Busy &&
            surface_paint_host_memory_thread_rejections() == restore.rejections && !runtime.candidate.dispatch_pending &&
            runtime.ready.hierarchy.header_ssbo == replay_cancel_header && runtime.ready.update_serial == 1u &&
            runtime.latest_requested_update_serial == 3u && runtime.latest_requested_wire_hash == latest_hash &&
            gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::GpuFence && unchanged_source(),
            "Height newer input must also defer proof allocation while a real private classification receipt owns GPU work");
    }
    require(gpu_paint_persistent_hierarchy_working_release(runtime) && !glIsBuffer(replay_cancel_header) &&
        !runtime.source_valid && runtime.completion_receipt_ssbo == 0u &&
        gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::Owner &&
        surface_paint_host_memory().stats().used_bytes <= replay_cancel_ledger && unchanged_source(),
        "Height private classification cancellation must release old and private owners without changing source or history");
    begin(115u); drain(single.first, 1u);
    const auto replay_cancel_reentered = seal_page_result(runtime, single.first, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange);
    require(page_snapshot(replay_cancel_reentered) == single_snapshot &&
        replay_cancel_reentered->page_semantic_identity() == single_receipt->page_semantic_identity() && unchanged_source(),
        "Height private seed cancellation/rebegin must exactly recover original singleton semantics");
    std::cout << "HeightPrivateReplayLifetime private_classification_cancelled=1 pending_quota_busy=1 owners_released=1 exact_rebegin=1 source_unchanged=1 history_size=0\n";

    std::cout << "HeightProofLifetime accepted_full_wire_hash=" << complete_hash
        << " append_replay_exact=1 pending_quota_and_mutation_preserved=1 cancel_rebegin_exact=1 source_unchanged=1 history_size=0\n";
}

void test_height_replay_public_lifetime(GLuint program, GLuint publish_program)
{
    test_height_accepted_proof_lifetime(program, publish_program);
}

// Recover from a one-segment limit on an empty cache. The full append input
// fits with smaller traversal queues, but ordinary growth chunks do not.
static void test_height_overwrite_equivalence(GLuint program, GLuint publish_program, bool erase)
{
    const uint32_t target = erase ? 0u : 4u;
    const uint32_t base = erase ? 4u : 0u;
    std::array<SurfacePaintHierarchySnapshot, 2> snapshots;
    std::array<GpuPaintPageSemanticIdentityV2, 2> identities;
    for (unsigned pass = 0; pass < 2; ++pass) {
        Fixture fixture(3u, base);
        auto& runtime = fixture.runtime;
        auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
            3u, true, kGpuPaintMemoryFallbackBudgetBytes, false, true);
        options.frontier_capacity = 256u;
        options.cow_override_page_initial_capacity = options.cow_override_page_minimum_capacity = 256u;
        options.archive_checkpoint_pages = UINT32_MAX;
        auto source = default_page_source(program, publish_program, 3u, base, options);
        auto owner = source->canonical_store_owner();
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        begin_page_runtime(runtime, source, 7u, options, program, report);
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> contracts;
        for (uint64_t serial : {1u, 2u}) {
            // Facets 0 and 1 end completely inside the second band. Facet 2
            // straddles both boundaries and must retain both predicates.
            for (uint32_t id = 0; id < 3u; ++id) {
                GpuPaintPersistentHierarchyWorkingSegment s;
                s.operation = GpuPaintWorkingOperation::HeightRange;
                auto& fp = s.fixed_point;
                fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 3u;
                fp.max_lod = 12u; fp.coordinate_error_q = 14u; fp.inside_proof_enabled = 1u;
                fp.inside_radius_q = 386u; fp.outside_radius_q = 414u; fp.precision_edge_limit_q = 64u;
                s.coverage.coverage_radius_q = 400u;
                auto& r = s.roots.emplace_back();
                r.facet_id = id; r.bx = r.cy = 1024;
                const int32_t shift = serial == 1u ? 0 : -400;
                r.az = 350 + shift; r.bz = r.cz = (id == 2u ? 850 : 450) + shift;
                GpuPaintPersistentHierarchyWorkingReport built;
                require(gpu_paint_append_persistent_hierarchy_working_wire(s, target, 3u, wire,
                    append, built) == GpuPaintPersistentHierarchyWorkingStatus::Success, "Height overwrite append");
                s.roots.clear();
                contracts.emplace_back(std::move(s));
            }
            if (serial == 2u && pass == 1u)
                require(gpu_paint_prune_overwritten_height_roots(wire, contracts, 3u,
                    *owner->current_page_baseline().archive) == 2u, "Height overwrite proof");
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            do {
                require(std::chrono::steady_clock::now() < deadline, "Height overwrite timeout");
                check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, serial,
                    options, report), "Height overwrite dispatch");
                if (serial == 2u) (void)gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire);
                check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height overwrite poll");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
                runtime.ready.update_serial != serial || runtime.ready.applied_segment_count != wire.segments.size() ||
                runtime.candidate.dispatch_pending);
        }
        const auto receipt = seal_page_result(runtime, wire, program, options, owner,
            GpuPaintCanonicalPageAuthorityOperation::HeightRange, 2u);
        identities[pass] = receipt->page_semantic_identity();
        snapshots[pass] = page_snapshot(receipt);
    }
    require(snapshots[0] == snapshots[1] && identities[0] == identities[1],
        "Height overwrite changed the committed Page or its canonical hierarchy");
}

static void test_height_drain_pressure(GLuint program, GLuint publish_program)
{
    constexpr uint32_t facets = 512u;
    Fixture fixture(facets);
    auto& runtime = fixture.runtime;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        facets, true, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    options.frontier_capacity = facets;
    options.archive_checkpoint_pages = UINT32_MAX;
    auto source = default_page_source(program, publish_program, facets, 0u, options);
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime, source, 7u, options, program, report);
    GpuPaintPersistentHierarchyWorkingSegment segment;
    segment.operation = GpuPaintWorkingOperation::HeightRange;
    auto& fp = segment.fixed_point;
    fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 3u;
    fp.max_lod = 6u; fp.coordinate_error_q = 8u; fp.inside_proof_enabled = 1u;
    fp.inside_radius_q = 392u; fp.outside_radius_q = 408u; fp.precision_edge_limit_q = 128u;
    segment.coverage.coverage_radius_q = 400u;
    segment.roots.resize(1);
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport built;
    for (uint32_t i = 0; i < facets; ++i) {
        segment.roots.front().facet_id = i;
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 2u, facets, wire, append, built) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success, "Height pressure input");
    }
    runtime.continuation_height_root_limit = 1u;
    options.scratch_budget_bytes = 112u * 1024u;
    uint32_t dispatches = 0, trims = 0, migrations = 0, largest = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!runtime.ready.publication_verified || runtime.ready.applied_segment_count != facets) {
        require(std::chrono::steady_clock::now() < deadline, "Height pressure bounded progress");
        if (runtime.candidate.dispatch_pending) {
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height pressure poll");
            if (runtime.candidate.dispatch_pending) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1u, options, report);
        check_status(status, "Height pressure dispatch");
        require(gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire), "Height pressure freeze");
        if (report.checkpoint_retired_scratch_bytes) ++trims;
        if (status == Status::Success) {
            require(report.scratch_bytes <= options.scratch_budget_bytes, "Height reservation exceeded quota");
            ++dispatches;
            largest = std::max(largest, report.slice_segment_count);
            migrations += report.wire_gpu_migration_call_count + report.history_node_gpu_migration_call_count;
        }
    }
    std::cout << "Height pressure dispatches=" << dispatches << " largest=" << largest
              << " trims=" << trims << " migrations=" << migrations << std::endl;
    require(largest >= 32u && dispatches < 64u, "Height remained at singleton throughput after pressure cleared");
    require(trims < 8u && migrations < 16u, "Frozen Height migrated the accepted prefix per dispatch");
}

void test_height_work_schedule_invariance(GLuint program, GLuint publish_program)
{
    test_height_drain_pressure(program, publish_program);
    for (bool erase : {false, true})
        test_height_overwrite_equivalence(program, publish_program, erase);
    for (bool erase : {false, true})
        for (bool repeated_interval : {false, true})
            test_height_work_schedule_case(program, publish_program, erase, repeated_interval);
    test_height_work_schedule_case(program, publish_program, false, false, true);
    // Global independence is false although the boundary facets each have one interval.
    test_height_work_schedule_case(program, publish_program, false, false, true, true);
    // Same globally negative complete wire and WORK=1; only the first submitted slice cap changes.
    // Singleton boundary facets must retain their exact categorical result beside a repeated interior facet.
    test_height_work_schedule_case(program, publish_program, false, false, true, true, true);
    test_height_compaction_proof_invariance(program, publish_program);
    test_height_accepted_proof_lifetime(program, publish_program);
}

// The first two accepted intervals are already repeated before any work.
// Compaction must not lose their descendant coverage when a later band is finer.
namespace {
GpuPaintArchivePage copy_birth_source_gpu_page(const GpuPaintPersistentHierarchyGlView&,
    const GpuPaintWorkingPageArchive&, uint32_t);
}
static void test_height_retired_history_case(GLuint program, GLuint publish_program, uint32_t original_kind,
    bool post_seed_quota = false, GLuint replacement_program = 0u, bool checkpoint_replay = false)
{
    require(original_kind <= 2u, "Height retired-history original Page variant");
    const uint32_t facets = original_kind == 0u ? 3u : 4u;
    indexed_triangle_set its;
    const float z[4][3]{{0.f, .049f, .049f}, {-.5f, -.5f, -.5f}, {3.f, 3.f, 3.f}, {6.f, 6.f, 6.f}};
    for (uint32_t facet = 0u; facet < facets; ++facet) {
        const float x = float(facet * 2u);
        its.vertices.emplace_back(x, 0.f, z[facet][0]);
        its.vertices.emplace_back(x + 1.f, 0.f, z[facet][1]);
        its.vertices.emplace_back(x, 1.f, z[facet][2]);
        its.indices.emplace_back(int(facet * 3u), int(facet * 3u + 1u), int(facet * 3u + 2u));
    }
    const TriangleMesh mesh(its);
    MeshChunkTree tree;
    PaintChunkBuildParams params;
    params.target_facets_per_chunk = 1u;
    tree.build_from_mesh(mesh, params);
    const auto metric = make_surface_paint_transform_metric(Transform3d::Identity());
    const auto precision = surface_paint_default_precision_contract();
    const auto interval = [&](float lower, float height) {
        GpuPaintStrokeBrushSample sample;
        sample.cursor_type = TriangleSelector::HEIGHT_RANGE;
        sample.p0 = Vec3f(0.f, 0.f, lower);
        sample.radius = height;
        sample.state_value = 2u;
        GpuPaintPersistentHierarchyWorkingSegment segment;
        GpuPaintPersistentHierarchySegmentBuildReport report;
        require(gpu_paint_build_height_range_segment(mesh, tree, metric, sample, precision, segment, report) ==
            GpuPaintPersistentHierarchySegmentBuildStatus::Success, "Height retired-history real typed input");
        return segment;
    };
    const auto p = interval(-1.f, 1.006f);
    const auto carrier = interval(2.5f, 1.f);
    const auto r = interval(.049f, .002f);
    require(p.height_roots.size() == 2u && carrier.height_roots.size() == 1u &&
        r.height_roots.size() == 1u && carrier.height_roots.front().facet_id == 2u &&
        r.height_roots.front().facet_id == 0u &&
        r.fixed_point.precision_edge_limit_q * r.fixed_point.quantum_world <
            p.fixed_point.precision_edge_limit_q * p.fixed_point.quantum_world,
        "Height retired-history fixture needs the repeated boundary, interior edit, retained carrier and a genuinely finer revisit");
    const std::array<GpuPaintPersistentHierarchyWorkingSegment,4> accepted{{p, p, carrier, r}};
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    const auto build = [&](size_t count) {
        std::pair<GpuPaintPersistentHierarchyWorkingWire,GpuPaintPersistentHierarchyWorkingWireAppendState> result;
        for (size_t i = 0u; i < count; ++i)
            require(gpu_paint_append_persistent_hierarchy_working_wire(accepted[i], 2u, facets,
                result.first, result.second, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                "Height retired-history frozen wire construction");
        return result;
    };
    const auto complete = build(accepted.size());
    uint64_t full_hash = 0u;
    require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(complete.first, 4u, full_hash),
        "Height retired-history complete typed wire hash");
    for (size_t descriptor = 0u; descriptor < accepted.size(); ++descriptor) {
        const auto& frozen = complete.first.segments[descriptor];
        std::cout << "HeightRetiredTypedInput descriptor=" << descriptor << " root_count=" << frozen.root_count
            << " precision_edge_limit_q=" << frozen.precision_edge_limit_q
            << " inside_radius_q=" << frozen.inside_radius_q << " outside_radius_q=" << frozen.outside_radius_q
            << " coverage_radius_q=" << frozen.coverage_radius_q << " samples=" << frozen.sample_count
            << " threshold=" << frozen.categorical_threshold_u16 << " error=" << frozen.error_bound_u16
            << " max_lod=" << frozen.max_lod << " full_wire_hash=" << full_hash << '\n';
        for (uint32_t i = 0u; i < frozen.root_count; ++i) {
            const auto& root = complete.first.roots[frozen.root_offset + i];
            std::cout << "HeightRetiredTypedRoot descriptor=" << descriptor << " facet=" << root.facet_id
                << " az=" << root.az << " bz=" << root.bz << " cz=" << root.cz << '\n';
        }
    }
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        facets, true, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    options.archive_checkpoint_pages = UINT32_MAX;
    options.frontier_capacity = 128u;
    options.cow_override_page_initial_capacity = options.cow_override_page_minimum_capacity = 1024u;
    options.cow_override_page_max_capacity = 2048u;
    options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 4u;
    options.max_segment_cell_tests = options.continuation_max_segment_cell_tests = 16u;
    options.use_history_index = options.use_incremental_history_index = true;
    const auto source = [&]() {
        if (original_kind == 0u)
            return default_page_source(program, publish_program, facets, 0u, options);
        // The selected mixed root belongs to the canonical Page; Phase-0 is a uniform proxy.
        SurfacePaintHierarchySnapshot literal;
        std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
        const auto root = surface_paint_root_cell_key(0u);
        if (original_kind == 1u)
            nodes.push_back({root, SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(3u)});
        else {
            nodes.push_back({root, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
            for (uint32_t child = 0u; child < 4u; ++child) {
                SurfacePaintCellKey key;
                require(surface_paint_child_cell_key(root, SurfacePaintChild(child), key), "Height original mixed child key");
                nodes.push_back({key, SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(child + 3u)});
            }
        }
        nodes.push_back({surface_paint_root_cell_key(3u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(7u)});
        std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
        literal.nodes.assign(nodes.begin(), nodes.end());
        SurfacePaintSparseStructuralSnapshotReceipt verified;
        require(SurfacePaintSparseStructuralSnapshotReceipt::validate(literal, verified), "Height original Page canonical grammar");
        SurfacePaintRevision revision;
        revision.mesh_revision = revision.domain_revision = revision.commit_revision = 1u;
        SurfacePaintSparseStructuralStore store;
        require(SurfacePaintSparseStructuralStore::build_shared_verified(revision, 32u, verified.hierarchy_shared(),
            verified.identity(), store) == SurfacePaintSparseStructuralStoreStatus::Applied, "Height original Page canonical Store");
        GpuPaintPagedStoreResidencyRequest request;
        request.receipt = store.snapshot_receipt(); request.revision = revision; request.identity = store.identity();
        request.root_count = facets; request.default_state = literal.default_state;
        request.working_program = program; request.publish_program = publish_program;
        request.budget_bytes = options.total_residency_budget_bytes;
        auto paged = std::make_shared<GpuPaintPagedStoreResidency>();
        require(paged->stage(request), "Height original canonical Page stage");
        wait_page_source(paged);
        return paged;
    }();
    const auto owner = source->canonical_store_owner();
    const auto initial = owner->current_page_baseline();
    require(initial.valid() && initial.archive && initial.canonical_source,
        "Height retired-history needs its immutable canonical Page origin");
    const auto read_original_gpu_root = [&](uint32_t facet) {
        const auto original_view = source->view();
        const auto* cache = original_view.cow_parent_page_cache;
        require(cache && cache->archive == initial.archive && cache->buffer && facet < facets,
            "Height original canonical GPU root directory owner");
        GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
        glBindBuffer(GL_COPY_READ_BUFFER, cache->buffer);
        uint32_t index = UINT32_MAX;
        glGetBufferSubData(GL_COPY_READ_BUFFER, GLintptr(uint64_t(facet) * sizeof(uint32_t)), sizeof(index), &index);
        require(index < cache->root_capacity, "Height original root must be explicit in the real GPU Page directory");
        std::array<uint32_t,4> node{};
        const uint64_t word = uint64_t(facets) + cache->root_capacity + uint64_t(index) * 4u;
        glGetBufferSubData(GL_COPY_READ_BUFFER, GLintptr(word * sizeof(uint32_t)), sizeof(node), node.data());
        glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
        require(glGetError() == GL_NO_ERROR, "Height original GPU root readback");
        return node;
    };
    if (original_kind != 0u) {
        const auto* root = initial.archive->root(0u);
        const auto* unrelated = initial.archive->root(3u);
        require(uint32_t(initial.default_state) == 0u && root && unrelated &&
            unrelated->node[0] == 7u && (unrelated->node[1] & 7u) == 1u &&
            read_original_gpu_root(0u) == root->node && read_original_gpu_root(3u) == unrelated->node,
            "Height selected and unrelated original painting must be actual canonical GPU Page roots over default zero");
        if (original_kind == 1u)
            require(root->node[0] == 3u && (root->node[1] & 7u) == 1u,
                "Height original uniform must be an explicit nondefault material-three root");
        const auto physical = source->base_view();
        std::array<uint32_t,4> proxy{};
        GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
        glBindBuffer(GL_COPY_READ_BUFFER, physical.root_ssbo);
        glGetBufferSubData(GL_COPY_READ_BUFFER, 0, sizeof(proxy), proxy.data());
        glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
        require(glGetError() == GL_NO_ERROR && physical.implicit_default_roots && proxy[0] == 0u && (proxy[1] & 7u) == 1u,
            "Height physical Phase-0 proxy must differ from the selected canonical original painting");
    }
    std::array<uint32_t,4> original_mixed_node{};
    GpuPaintArchivePage original_mixed_page{};
    if (original_kind == 2u) {
        const auto* root = initial.archive->root(0u);
        require(root && (root->node[1] & 7u) == 3u && initial.archive->read_page(root->node[2], original_mixed_page),
            "Height original selected root must actually be a mixed canonical Page");
        original_mixed_node = root->node;
        require(original_mixed_page[17] == original_mixed_node[3], "Height original mixed Page generation");
        for (uint32_t child = 0u; child < 4u; ++child)
            require(original_mixed_page[child * 4u] == child + 3u, "Height original mixed literal child colors");
        const auto original_view = source->view();
        require(original_view.cow_parent_page_cache && original_view.cow_parent_page_cache->archive == initial.archive &&
            original_view.cow_parent_page_cache->prepare_draw(0u) == initial.archive->roots.size() &&
            copy_birth_source_gpu_page(original_view, *initial.archive, original_mixed_node[2]) == original_mixed_page,
            "Height mixed original must be real GPU Page residency, not the uniform physical facade");
        const auto* unrelated = initial.archive->root(3u);
        require(unrelated && unrelated->node[0] == 7u && (unrelated->node[1] & 7u) == 1u,
            "Height mixed origin needs an unrelated painted root outside every input band");
    }
    std::cout << "HeightRetiredOriginal kind=" << original_kind << " root_count=" << facets
        << " source_Page=" << initial.archive.get() << " default_state=" << uint32_t(initial.default_state)
        << " logical_nodes=" << initial.semantic_identity.logical_node_count << " full_wire_hash=" << full_hash << '\n';
    const auto view = source->base_view();
    const std::array<GLuint,4> source_ids{{view.header_ssbo, view.root_ssbo, view.child_block_ssbo, view.pool_slot_ssbo}};
    const auto source_bytes = [&]() {
        std::array<std::vector<unsigned char>,4> bytes;
        GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
        for (size_t i = 0u; i < source_ids.size(); ++i) {
            require(source_ids[i] && glIsBuffer(source_ids[i]), "Height retired-history immutable source buffer");
            glBindBuffer(GL_COPY_READ_BUFFER, source_ids[i]);
            GLint64 size = 0; glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &size);
            require(size > 0 && size <= 4096, "Height retired-history bounded source readback");
            bytes[i].resize(size_t(size));
            glGetBufferSubData(GL_COPY_READ_BUFFER, 0, GLsizeiptr(size), bytes[i].data());
        }
        glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
        require(glGetError() == GL_NO_ERROR, "Height retired-history immutable source readback");
        return bytes;
    };
    const auto immutable = source_bytes();
    Fixture fixture(facets);
    std::array<SurfacePaintHierarchySnapshot,2> snapshots;
    std::array<GpuPaintPageSemanticIdentityV2,2> identities;
    std::array<bool,2> boundary_cursors{{false, false}};
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        gpu_paint_persistent_hierarchy_working_release(fixture.runtime);
        auto& runtime = fixture.runtime;
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        begin_page_runtime(runtime, source, 111u, options, program, report);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
        bool boundary_cursor = false, mixed_compute_pins = false, protect_old_ready = false;
        uint32_t old_ready_observations = 0u;
        uint64_t expected_real_hash = 0u;
        std::size_t original_pins_before_replay = 0u;
        std::array<GLuint,3> old_ready_ids{};
        std::array<std::vector<unsigned char>,3> old_ready_bytes;
        const auto read_small_buffer = [&](GLuint buffer) {
            require(buffer && glIsBuffer(buffer), "Height recovery old READY buffer is still alive");
            GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
            glBindBuffer(GL_COPY_READ_BUFFER, buffer);
            GLint64 size = 0; glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &size);
            require(size > 0 && size <= 4 * 1024 * 1024, "Height recovery bounded old READY readback");
            std::vector<unsigned char> bytes(size_t(size), 0u);
            glGetBufferSubData(GL_COPY_READ_BUFFER, 0, GLsizeiptr(size), bytes.data());
            glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
            require(glGetError() == GL_NO_ERROR, "Height recovery old READY readback");
            return bytes;
        };
        const auto observe_old_ready = [&]() {
            if (!protect_old_ready) return;
            require(gpu_paint_persistent_hierarchy_working_source_residency(runtime) == source,
                "Height recovery must retain the original canonical Page facade");
            require(runtime.latest_requested_update_serial == 2u &&
                runtime.latest_requested_wire_hash == expected_real_hash && runtime.wire_base_segment_count == 2u &&
                source->page_baseline().archive == initial.archive &&
                source->page_baseline().semantic_identity == initial.semantic_identity && report.previous_ready_preserved,
                "Height recovery pending identity must be the real accepted suffix and immutable original Page");
            const auto original_cache = source->page_cache_owner();
            const auto* selected_origin = initial.archive->root(0u);
            const auto* unrelated_origin = initial.archive->root(3u);
            require(original_cache && selected_origin && unrelated_origin &&
                original_cache->pinned_block_count() == original_pins_before_replay && source_bytes() == immutable &&
                read_original_gpu_root(0u) == selected_origin->node && read_original_gpu_root(3u) == unrelated_origin->node,
                "Height private replay must preserve original source pins, physical buffers and canonical GPU root bytes");
            if (original_kind == 2u)
                require(copy_birth_source_gpu_page(source->view(), *initial.archive, original_mixed_node[2]) == original_mixed_page,
                    "Height private replay pending must preserve the original mixed GPU Page payload");
            if (runtime.ready.update_serial == 2u) {
                require(!runtime.ready.continuation_pending && !runtime.ready.dispatch_pending &&
                    runtime.ready.applied_segment_count == 2u && runtime.ready.requested_segment_count == 2u &&
                    runtime.ready.wire_base_segment_count == 2u &&
                    runtime.ready.applied_wire_prefix_hash == expected_real_hash,
                    "Height recovery may replace old READY only with the complete real suffix");
                protect_old_ready = false;
                return;
            }
            require(runtime.ready.update_serial == 1u && runtime.ready.hierarchy.header_ssbo == old_ready_ids[0] &&
                runtime.ready.cow_override_ssbo == old_ready_ids[1] && runtime.ready.dispatch_evidence_ssbo == old_ready_ids[2] &&
                !report.ready_prefix_published && !report.cow_checkpoint_published && !report.checkpoint_wire_compaction_required,
                "Height private replay must not publish a prefix or private wire coordinates");
            for (size_t i = 0u; i < old_ready_ids.size(); ++i)
                require(read_small_buffer(old_ready_ids[i]) == old_ready_bytes[i],
                    "Height private replay pending must preserve every old READY byte");
            ++old_ready_observations;
        };
        const auto observe_original_pins = [&]() {
            if (original_kind != 2u || mixed_compute_pins || !runtime.candidate.dispatch_pending) return;
            require(gpu_paint_persistent_hierarchy_working_source_residency(runtime) == source,
                "Height compute must retain the original Page source owner");
            const auto active = source->view();
            auto* cache = active.cow_parent_page_cache;
            if (!cache || cache->archive != initial.archive) return;
            const std::vector<uint32_t> selected{0u};
            const auto needed = cache->required_pin_blocks(selected, false);
            require(needed > 0u && cache->pinned_block_count() >= needed && cache->prepare_active() &&
                copy_birth_source_gpu_page(active, *initial.archive, original_mixed_node[2]) == original_mixed_page,
                "Height first real compute must pin and read the original mixed Page namespace");
            mixed_compute_pins = true;
            std::cout << "HeightRetiredSourcePin kind=" << original_kind << " pass=" << pass
                << " archive=" << cache->archive.get() << " required_blocks=" << needed
                << " pinned_blocks=" << cache->pinned_block_count() << " original_slot=" << original_mixed_node[2]
                << " original_generation=" << original_mixed_node[3] << " full_wire_hash=" << full_hash << '\n';
        };
        const auto observe_cursor = [&](const GpuPaintPersistentHierarchyWorkingWire& wire, uint64_t serial) {
            // The compacted execution needs the finer revisit's real private
            // cursor, rather than a possible earlier unretired prefix cursor.
            if (boundary_cursor || (pass != 0u && serial != 2u)) return;
            GpuPaintPersistentHierarchyWorkingContinuationObservation observed;
            if (!gpu_paint_persistent_hierarchy_working_observe_continuation(runtime, observed)) return;
            uint64_t current_hash = 0u;
            require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire,
                    uint32_t(wire.segments.size()), current_hash) &&
                observed.main_update_serial == serial && observed.main_update_serial == runtime.latest_requested_update_serial &&
                observed.main_complete_wire_hash == current_hash && current_hash == runtime.latest_requested_wire_hash &&
                observed.main_wire_base_segment_count == runtime.wire_base_segment_count &&
                observed.physical_update_serial == serial && observed.physical_receipt_serial != 0u &&
                observed.stroke_id == runtime.stroke_id && observed.physical_runtime_incarnation != 0u &&
                observed.private_replay == (pass != 0u),
                "Height retired-history cursor must bind the real accepted key and physical replay origin");
            require(observed.private_replay ?
                    (observed.main_wire_base_segment_count == 2u && observed.physical_wire_base_segment_count == 0u &&
                     observed.physical_complete_wire_hash == full_hash &&
                     observed.physical_runtime_incarnation != runtime.observation_incarnation) :
                    (observed.physical_wire_base_segment_count == runtime.wire_base_segment_count &&
                     observed.physical_complete_wire_hash == current_hash &&
                     observed.physical_runtime_incarnation == runtime.observation_incarnation),
                "Height retired-history physical cursor needs the complete immutable wire and exact coordinate space");
            const auto count = observed.frontier_count;
            require(count > 0u && count <= observed.frontier_capacity && observed.frontier_ssbo && glIsBuffer(observed.frontier_ssbo),
                "Height retired-history actual bounded WORK queue");
            std::vector<GpuPaintPersistentHierarchyWorkingFrontierGpuRecord> retained(count);
            const auto buffer = observed.frontier_ssbo;
            GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
            glBindBuffer(GL_COPY_READ_BUFFER, buffer);
            glGetBufferSubData(GL_COPY_READ_BUFFER, 0, GLsizeiptr(count * sizeof(retained.front())), retained.data());
            glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
            require(glGetError() == GL_NO_ERROR, "Height retired-history WORK cursor readback");
            for (const auto& cell : retained)
                if (cell.facet_id == 0u && (cell.reserved & kGpuPaintPersistentHierarchyWorkingFrontierContinuation) != 0u) {
                    boundary_cursor = true;
                    std::cout << "HeightRetiredBoundaryCursor pass=" << pass << " facet=0 level=" << cell.level
                        << " path_lo=" << cell.path_lo << " path_hi=" << cell.path_hi << " frontier_count=" << count
                        << " history_cursor=" << cell.history_cursor << " samples=" << cell.sample_count
                        << " flags=" << cell.reserved << " full_wire_hash=" << full_hash
                        << " private_replay=" << observed.private_replay
                        << " physical_incarnation=" << observed.physical_runtime_incarnation
                        << " physical_receipt=" << observed.physical_receipt_serial
                        << " physical_wire_hash=" << observed.physical_complete_wire_hash
                        << " physical_wire_base=" << observed.physical_wire_base_segment_count
                        << " main_wire_hash=" << observed.main_complete_wire_hash
                        << " main_wire_base=" << observed.main_wire_base_segment_count << '\n';
                    break;
                }
        };
        const auto drain = [&](const GpuPaintPersistentHierarchyWorkingWire& wire, uint64_t serial, bool freeze) {
            do {
                require(std::chrono::steady_clock::now() < deadline, "Height retired-history finite runtime drain");
                uint64_t checked = 0u;
                require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(complete.first, 4u, checked) && checked == full_hash,
                    "Height retired-history complete immutable accepted wire");
                check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, serial, options, report),
                    "Height retired-history public dispatch");
                observe_original_pins();
                observe_old_ready();
                if (freeze) (void)gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire);
                check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height retired-history public poll");
                observe_cursor(wire, serial);
                observe_old_ready();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
                runtime.ready.update_serial != serial || runtime.ready.applied_segment_count != wire.segments.size() ||
                runtime.candidate.dispatch_pending);
            require(!freeze || gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire),
                "Height retired-history final accepted input seal");
        };
        auto current = pass ? build(3u) : complete;
        if (pass) {
            drain(current.first, 1u, false);
            require(!runtime.height_fast_drain_input_frozen && runtime.wire_base_segment_count == 0u &&
                runtime.ready.applied_segment_count == 3u && runtime.ready.cow_root_override_count != 0u,
                "Height retired-history needs genuine repeated-prefix READY before physical Up");
            const auto checkpoint_before = runtime.cow_checkpoint_count;
            auto checkpoint_options = options;
            // Zero pages requests the ordinary checkpoint boundary for this root-only READY.
            // This is the public scheduling option; no checkpoint/proof/source fields are injected.
            checkpoint_options.archive_checkpoint_pages = 0u;
            do {
                require(std::chrono::steady_clock::now() < deadline, "Height retired-history public checkpoint timeout");
                check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, current.first, program,
                    1u, checkpoint_options, report), "Height retired-history public checkpoint dispatch");
                check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height retired-history checkpoint poll");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (runtime.cow_checkpoint_count == checkpoint_before || runtime.cow_checkpoint_required ||
                runtime.candidate.dispatch_pending || !runtime.ready.publication_verified ||
                !gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).cow_parent_page_cache ||
                runtime.ready.cow_root_override_count != 0u || runtime.ready.cow_override_page_count != 0u);
            require(!runtime.height_fast_drain_input_frozen && runtime.ready.update_serial == 1u &&
                runtime.ready.applied_segment_count == 3u,
                "Height retired-history archive must retain the exact complete unfrozen prefix");
            const auto archived_view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
            const auto* archived_boundary = archived_view.cow_parent_page_cache->archive->root(0u);
            if (archived_boundary)
                std::cout << "HeightRetiredArchivedBoundary facet=0 raw_state=" << archived_boundary->node[0]
                    << " raw_tag=" << archived_boundary->node[1] << " child_slot=" << archived_boundary->node[2]
                    << " generation=" << archived_boundary->node[3] << " input_frozen=" << runtime.height_fast_drain_input_frozen << '\n';
            GpuPaintPersistentHierarchyWorkingWire suffix;
            GpuPaintPersistentHierarchyWorkingWireAppendState suffix_append;
            require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(current.first, current.second, 2u, facets,
                suffix, suffix_append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success &&
                suffix.segments.size() == 1u && suffix.roots.size() == 1u && suffix.roots.front().facet_id == 2u,
                "Height retired-history public compaction retains only the nonempty carrier");
            require(gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(runtime, current.first, suffix,
                2u, wire_report.compacted_root_record_count, 1u, report) == Status::Success &&
                runtime.wire_base_segment_count == 2u && runtime.ready.applied_segment_count == 1u,
                "Height retired-history verified exact public rebase");
            current.first = std::move(suffix); current.second = std::move(suffix_append);
            if (original_kind != 0u) {
                old_ready_ids = {{runtime.ready.hierarchy.header_ssbo, runtime.ready.cow_override_ssbo,
                    runtime.ready.dispatch_evidence_ssbo}};
                for (size_t i = 0u; i < old_ready_ids.size(); ++i) old_ready_bytes[i] = read_small_buffer(old_ready_ids[i]);
                original_pins_before_replay = source->page_cache_owner()->pinned_block_count();
                protect_old_ready = true;
            }
            require(gpu_paint_append_persistent_hierarchy_working_wire(r, 2u, facets,
                current.first, current.second, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                "Height retired-history append only the new finer interval after compaction");
            uint64_t retained_hash = 0u;
            require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(current.first, 2u, retained_hash),
                "Height retired-history retained typed wire hash");
            expected_real_hash = retained_hash;
            std::cout << "HeightRetiredCompaction checkpoint_count=" << runtime.cow_checkpoint_count
                << " removed_descriptors=2 wire_base=" << runtime.wire_base_segment_count
                << " retained_descriptors=" << current.first.segments.size() << " retained_roots=" << current.first.roots.size()
                << " retained_wire_hash=" << retained_hash << " full_wire_hash=" << full_hash
                << " input_frozen=" << runtime.height_fast_drain_input_frozen << '\n';
        }
        if (pass != 0u && post_seed_quota) {
            require(original_kind == 2u, "Height post-seed quota recovery needs the genuine mixed original Page");
            const auto captured_incarnation = runtime.observation_incarnation;
            const auto started = gpu_paint_persistent_hierarchy_working_dispatch(runtime, current.first,
                program, 2u, options, report);
            require(started == Status::Paused &&
                gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::Owner &&
                !runtime.candidate.dispatch_pending,
                "Height quota fixture must first accept a private replay without exposing a main candidate");
            observe_old_ready();
            // Poll alone queues and joins the real seed fence. No classification
            // dispatch can consume the following isolated-cache allocation yet.
            require(gpu_paint_persistent_hierarchy_working_poll(runtime, report) == Status::Pending &&
                gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::GpuFence,
                "Height quota fixture must observe an actual private Page seed fence");
            observe_old_ready();
            do {
                require(std::chrono::steady_clock::now() < deadline, "Height quota seed join timeout");
                check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height quota seed poll");
                observe_old_ready();
                if (gpu_paint_persistent_hierarchy_working_wait_kind(runtime) != GpuPaintProgressWait::Owner)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (gpu_paint_persistent_hierarchy_working_wait_kind(runtime) != GpuPaintProgressWait::Owner);
            require(report.status == Status::Paused && runtime.observation_incarnation == captured_incarnation &&
                runtime.latest_requested_update_serial == 2u && runtime.latest_requested_wire_hash == expected_real_hash &&
                runtime.ready.update_serial == 1u && !runtime.candidate.dispatch_pending,
                "Height post-seed quota fault must occur after the fence joins and before adoption");
            uint64_t quota_rejections = 0u;
            struct ReplayQuotaGuard {
                uint64_t limit = surface_paint_host_memory().stats().limit_bytes;
                uint64_t rejections = surface_paint_host_memory_thread_rejections();
                ~ReplayQuotaGuard() { surface_paint_host_memory().set_limit(limit);
                    surface_paint_host_memory_thread_rejections() = rejections; }
            };
            {
                ReplayQuotaGuard restore;
                surface_paint_host_memory().set_limit(0u);
                const auto refused = gpu_paint_persistent_hierarchy_working_dispatch(runtime, current.first,
                    program, 2u, options, report);
                quota_rejections = surface_paint_host_memory_thread_rejections() - restore.rejections;
                require(refused == Status::AdmissionRejected &&
                    report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget &&
                    quota_rejections > 0u && runtime.observation_incarnation == captured_incarnation &&
                    gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::Owner,
                    "Height post-seed zero quota must refuse a real new allocation without revoking accepted ownership");
                observe_old_ready();
            }
            const auto retried = gpu_paint_persistent_hierarchy_working_dispatch(runtime, current.first,
                program, 2u, options, report);
            std::cout << "HeightReplayPostSeedQuota retry_status=" << unsigned(retried)
                << " accepted_serial=" << runtime.latest_requested_update_serial
                << " retained_wire_hash=" << runtime.latest_requested_wire_hash
                << " complete_wire_hash=" << full_hash << " quota_rejections=" << quota_rejections
                << " original_source_pins=" << original_pins_before_replay << '\n';
            require((retried == Status::Paused || retried == Status::Pending || retried == Status::Success || retried == Status::Busy) &&
                runtime.latest_requested_update_serial == 2u && runtime.latest_requested_wire_hash == expected_real_hash &&
                runtime.observation_incarnation == captured_incarnation,
                "HEIGHT_POST_SEED_QUOTA_RETRY_RED: restored quota must retry the SAME accepted serial/hash instead of retaining a permanently rejected private job");
            observe_old_ready();
        }
        if (pass != 0u && replacement_program != 0u) {
            require(original_kind == 2u && replacement_program != program && glIsProgram(replacement_program),
                "Height program replay needs distinct compatible linked programs and the genuine mixed original Page");
            const auto captured_incarnation = runtime.observation_incarnation;
            const auto captured_program = program;
            const auto started = gpu_paint_persistent_hierarchy_working_dispatch(runtime, current.first,
                program, 2u, options, report);
            require(started == Status::Paused &&
                gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::Owner &&
                !runtime.candidate.dispatch_pending,
                "Height program fixture must capture a private replay before changing the accepted program");
            observe_old_ready();
            require(gpu_paint_persistent_hierarchy_working_poll(runtime, report) == Status::Pending &&
                gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::GpuFence,
                "Height program fixture must observe an actual private Page seed fence");
            observe_old_ready();
            do {
                require(std::chrono::steady_clock::now() < deadline, "Height program seed join timeout");
                check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "Height program seed poll");
                observe_old_ready();
                if (gpu_paint_persistent_hierarchy_working_wait_kind(runtime) != GpuPaintProgressWait::Owner)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (gpu_paint_persistent_hierarchy_working_wait_kind(runtime) != GpuPaintProgressWait::Owner);
            // The joined seed is no longer a fence witness. Advance through cache
            // isolation and require a real private classification receipt instead.
            do {
                require(std::chrono::steady_clock::now() < deadline, "Height program private classification timeout");
                check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, current.first,
                    program, 2u, options, report), "Height program private classification dispatch");
                observe_old_ready();
                require(runtime.ready.update_serial == 1u && !runtime.candidate.dispatch_pending,
                    "Height program private preparation must keep the public old READY");
            } while (gpu_paint_persistent_hierarchy_working_wait_kind(runtime) != GpuPaintProgressWait::GpuFence);
            require(report.status == Status::Pending && runtime.diagnostic_program == captured_program &&
                runtime.observation_incarnation == captured_incarnation &&
                runtime.latest_requested_update_serial == 2u && runtime.latest_requested_wire_hash == expected_real_hash,
                "Height program switch must own actual private classification under the earlier accepted handle");
            const auto switched = gpu_paint_persistent_hierarchy_working_dispatch(runtime, current.first,
                replacement_program, 2u, options, report);
            require(switched == Status::Busy && runtime.diagnostic_program == replacement_program &&
                runtime.observation_incarnation == captured_incarnation &&
                runtime.latest_requested_update_serial == 2u && runtime.latest_requested_wire_hash == expected_real_hash &&
                gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::GpuFence,
                "Height public same-variant handle replacement must register the new program while joining the older private receipt");
            observe_old_ready();
            std::cout << "HeightReplayProgram accepted_old_program=" << captured_program
                << " accepted_new_program=" << replacement_program << " serial=2 retained_wire_hash=" << expected_real_hash
                << " complete_wire_hash=" << full_hash << " private_classification_fence=1 old_ready_preserved=1\n";
            program = replacement_program;
        }
        if (checkpoint_replay && pass != 0u) {
            // Materialize P,P inside the private replay, before R revisits its
            // boundary. A zero threshold also catches a root-only prefix.
            options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 2u;
            options.archive_checkpoint_pages = 0u;
        }
        drain(current.first, 2u, true);
        if (checkpoint_replay && pass != 0u) {
            require(runtime.cow_checkpoint_count > 0u,
                "Height replay must cross an intermediate checkpoint before adopting the complete input");
            options.archive_checkpoint_pages = UINT32_MAX;
        }
        if (pass != 0u && replacement_program != 0u) {
            std::cout << "HeightReplayProgram final_program=" << runtime.diagnostic_program
                << " required_program=" << replacement_program << " accepted_serial=" << runtime.latest_requested_update_serial
                << " retained_wire_hash=" << runtime.latest_requested_wire_hash << '\n';
            require(runtime.diagnostic_program == replacement_program,
                "HEIGHT_REPLAY_PROGRAM_BINDING_RED: adoption must retain the latest publicly accepted compatible program handle");
        }
        boundary_cursors[pass] = boundary_cursor;
        std::cout << "HeightRetiredBoundaryObserved pass=" << pass << " boundary_cursor=" << boundary_cursor
            << " full_wire_hash=" << full_hash << '\n';
        require(original_kind != 2u || mixed_compute_pins,
            "Height mixed original must have actual compute pin provenance in both executions");
        require(original_kind == 0u || pass == 0u || old_ready_observations > 0u,
            "Height recovery must observe at least one preserved old READY before adoption");
        if (original_kind != 0u)
            std::cout << "HeightRetiredOldReady kind=" << original_kind << " pass=" << pass
                << " immutable_observations=" << old_ready_observations << " old_header=" << old_ready_ids[0]
                << " exact_suffix_applied=" << runtime.ready.applied_segment_count
                << " wire_base=" << runtime.wire_base_segment_count << " original_source_pins=" << original_pins_before_replay
                << " full_wire_hash=" << full_hash << '\n';
        const auto receipt = seal_page_result(runtime, current.first, program, options, owner,
            GpuPaintCanonicalPageAuthorityOperation::HeightRange, 2u);
        identities[pass] = receipt->page_semantic_identity();
        snapshots[pass] = page_snapshot(receipt);
        SurfacePaintSparseHierarchy result;
        require(surface_paint_hierarchy_from_canonical_snapshot(snapshots[pass], result), "Height retired-history exact output tree");
        SurfacePaintCellKey child;
        SurfacePaintState state;
        require(surface_paint_child_cell_key(surface_paint_root_cell_key(0u), SurfacePaintChild(0u), child),
            "Height retired-history geometric witness key");
        const bool uniform = result.resolve_visible_state(child, state);
        std::cout << "HeightRetiredResult pass=" << pass << " full_wire_hash=" << full_hash
            << " logical_nodes=" << identities[pass].logical_node_count << " canonical_nodes=" << snapshots[pass].nodes.size()
            << " visible=" << identities[pass].visible_hash << " structure=" << identities[pass].structure_hash
            << " facet=0 level=1 path=0 uniform=" << uniform << " state=" << (uniform ? unsigned(state) : UINT32_MAX)
            << " whole_leaf_witness=" << uniform << " source_nondegenerate=1 barycentric_denominator=2"
            << " vertices=2,0,0;1,1,0;1,0,1 checkpoints=" << runtime.cow_checkpoint_count << '\n';
        require(pass != 0u || (uniform && uint32_t(state) == 2u),
            "Height retired-history reference child0 lies wholly inside P and outside R and must be painted");
        for (uint32_t facet : {1u, 2u}) {
            require(result.resolve_visible_state(surface_paint_root_cell_key(facet), state) && uint32_t(state) == 2u,
                "Height retired-history must retain both real interior and carrier edits");
        }
        if (original_kind != 0u) {
            require(result.resolve_visible_state(surface_paint_root_cell_key(3u), state) &&
                uint32_t(state) == 7u,
                "Height replay must retain the unrelated original painted root");
            const bool retained_original_color = std::any_of(snapshots[pass].nodes.begin(), snapshots[pass].nodes.end(),
                [&](const auto& node) {
                    return node.key.facet_id == 0u && node.kind == SurfacePaintHierarchyNodeKind::Uniform &&
                        uint32_t(node.state) >= 3u && uint32_t(node.state) <= (original_kind == 1u ? 3u : 6u);
                });
            require(retained_original_color,
                "Height selected root needs an untouched original-color leaf, making origin restoration nonvacuous");
        }
        if (original_kind != 0u) {
            const auto* root = initial.archive->root(0u);
            const auto* unrelated = initial.archive->root(3u);
            require(root && unrelated && read_original_gpu_root(0u) == root->node &&
                read_original_gpu_root(3u) == unrelated->node,
                "Height replay must preserve the actual original selected and unrelated GPU Page root bytes");
        }
        if (original_kind == 2u) {
            const auto* root = initial.archive->root(0u);
            GpuPaintArchivePage unchanged_page{};
            const auto original_view = source->view();
            require(root && root->node == original_mixed_node && initial.archive->read_page(root->node[2], unchanged_page) &&
                unchanged_page == original_mixed_page && original_view.cow_parent_page_cache &&
                original_view.cow_parent_page_cache->prepare_draw(0u) == initial.archive->roots.size() &&
                copy_birth_source_gpu_page(original_view, *initial.archive, original_mixed_node[2]) == original_mixed_page,
                "Height replay must preserve original mixed host Page and actual source GPU Page bytes");
        }
        const auto unchanged = owner->current_page_baseline();
        require(source_bytes() == immutable && unchanged.revision == initial.revision &&
            unchanged.semantic_identity == initial.semantic_identity && unchanged.receipt == initial.receipt &&
            unchanged.archive == initial.archive && unchanged.canonical_source == initial.canonical_source && owner->history_size() == 0u,
            "Height retired-history must preserve original Page, physical source and unpublished history");
    }
    std::cout << "HeightRetiredEquality full_wire_hash=" << full_hash << " exact_canonical=" << (snapshots[0] == snapshots[1])
        << " exact_Page=" << (identities[0] == identities[1]) << " unchanged_source=1\n";
    require(snapshots[0] == snapshots[1] && identities[0] == identities[1],
        "HEIGHT_RETIRED_HISTORY_RED: checkpoint/compaction then a valid finer Height revisit must exactly equal the same complete typed wire from the immutable original Page");
    for (bool boundary_cursor : boundary_cursors)
        require(boundary_cursor, "Height retired-history must observe a real boundary WORK continuation in each execution");
}


void test_height_retired_history_invariance(GLuint program, GLuint publish_program)
{
    test_height_retired_history_case(program, publish_program, 0u);
    test_height_retired_history_case(program, publish_program, 2u, false, 0u, true);
}
void test_height_retired_uniform_origin_invariance(GLuint program, GLuint publish_program)
{
    test_height_retired_history_case(program, publish_program, 1u);
}
void test_height_retired_mixed_origin_invariance(GLuint program, GLuint publish_program)
{
    test_height_retired_history_case(program, publish_program, 2u);
}

void test_height_replay_post_seed_quota_recovery(GLuint program, GLuint publish_program)
{
    test_height_retired_history_case(program, publish_program, 2u, true);
    std::cout << "HeightReplayPostSeedQuota exact_snapshot_and_Page=1 same_accepted_epoch=1 original_source_and_pins_unchanged=1\n";
}

void test_height_replay_program_replacement(GLuint program, GLuint replacement_program, GLuint publish_program)
{
    test_height_retired_history_case(program, publish_program, 2u, false, replacement_program);
    std::cout << "HeightReplayProgram exact_snapshot_and_Page=1 latest_program_preserved=1 original_source_and_pins_unchanged=1\n";
}

void test_ordered_precision_rejection(GLuint work, GLuint publish)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        1u, false, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    options.use_history_index = true;
    options.use_incremental_history_index = true;
    options.archive_page_checkpoints = true;
    options.archive_checkpoint_pages = UINT32_MAX;
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.default_state = SurfacePaintState::Material1;
    snapshot.nodes.push_back({sc28_key({}), SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
    for (unsigned child = 0; child < 4; ++child)
        snapshot.nodes.push_back({sc28_key({child}), SurfacePaintHierarchyNodeKind::Uniform,
            child == 1 ? SurfacePaintState::Material3 : SurfacePaintState::Material1});
    SurfacePaintSparseStructuralSnapshotReceipt baseline;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, baseline), "ordered rejection Mixed source");
    const auto source = sc28_stage_baseline(baseline, work, publish, options, deadline);
    const auto owner = source->canonical_store_owner();
    const auto old_receipt = owner->current_page_baseline().receipt;

    GpuPaintPersistentHierarchyWorkingSegment enclosing;
    auto& fp = enclosing.fixed_point;
    fp.quantum_world = 1./1024.; fp.relation_dimensions = 3; fp.max_lod = 8;
    fp.coordinate_error_q = 10; fp.inside_proof_enabled = 1;
    fp.inside_radius_q = 990; fp.outside_radius_q = 1010; fp.precision_edge_limit_q = 128;
    enclosing.coverage.coverage_radius_q = 1000;
    GpuPaintSparseFixedPointRootGpuRecord root{};
    root.bx = 128; root.cy = 128;
    enclosing.roots.push_back(root);
    auto clipped = enclosing;
    auto& crossing = clipped.roots.front();
    crossing.clip_enabled = 1; crossing.clip_a = -100; crossing.clip_b = 300; crossing.clip_c = 300;
    auto warmup = enclosing;
    auto& outside = warmup.roots.front();
    outside.ax = -3200; outside.bx = 0; outside.cx = -3200;
    GpuPaintPersistentHierarchyWorkingWire warm, suffix;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    require(gpu_paint_build_persistent_hierarchy_working_wire({warmup},2u,warm,wire_report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success &&
        gpu_paint_build_persistent_hierarchy_working_wire({warmup,clipped,enclosing},2u,suffix,wire_report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success, "admitted ordered rejection wire");

    uint64_t first_serial = 0;
    bool all_rejected = true;
    for (unsigned schedule = 0u; schedule < 3u; ++schedule) {
        Fixture fixture(1u,1u);
        auto& runtime = fixture.runtime;
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = schedule ? 8u : 1u;
        options.max_segment_cell_tests = options.continuation_max_segment_cell_tests = schedule == 2 ? 1u : 1024u;
        begin_page_runtime(runtime,source,918u,options,work,report,deadline);
        bool paused_with_pending_target = false;
        auto run = [&](const auto& wire, uint64_t update, bool& paused, unsigned& largest_slice) {
            do {
                require(std::chrono::steady_clock::now() < deadline, "ordered rejection deadline");
                check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime,wire,work,update,options,report),
                    "ordered rejection dispatch");
                largest_slice = std::max(largest_slice,report.slice_segment_count);
                const auto polled = gpu_paint_persistent_hierarchy_working_poll(runtime,report);
                paused |= report.work_cursor_continuation;
                if (update == 2u && schedule == 2u && polled == Status::Paused && report.work_cursor_continuation) {
                    require(runtime.candidate.cow_override_ssbo != runtime.ready.cow_override_ssbo &&
                        runtime.ready.applied_segment_count == 1u, "WORK must keep the old READY visible");
                    GLint previous = 0;
                    glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
                    glBindBuffer(GL_COPY_READ_BUFFER, runtime.candidate.cow_override_ssbo);
                    uint32_t index;
                    glGetBufferSubData(GL_COPY_READ_BUFFER, 0, sizeof(index), &index);
                    if (index < runtime.candidate.cow_root_override_capacity) {
                        const size_t offset = runtime.source.root_count +
                            runtime.candidate.cow_root_override_capacity + size_t(index) * 4u;
                        std::array<uint32_t, 4> node{};
                        glGetBufferSubData(GL_COPY_READ_BUFFER, offset * 4u, sizeof(node), node.data());
                        if ((node[1] & (1u << 6u)) != 0u) {
                            require((node[1] & 7u) == 3u && node[2] != UINT32_MAX &&
                                node[3] != 0u, "a suspended pending target must remain physically Mixed");
                            paused_with_pending_target = true;
                        }
                    }
                    glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
                    require(glGetError() == GL_NO_ERROR, "bounded private WORK root readback");
                }
                if (polled == Status::PublicationRejected)
                    return report.error_flags == kGpuPaintPersistentHierarchyWorkingErrorPrecision;
                check_status(polled,"ordered rejection poll");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (!runtime.ready.publication_verified || runtime.ready.update_serial != update ||
                runtime.ready.applied_segment_count != wire.segments.size() || runtime.candidate.dispatch_pending);
            return false;
        };
        bool paused = false;
        unsigned slice = 0;
        require(!run(warm,1u,paused,slice), "warm Mixed READY prefix");
        require(runtime.ready.cow_override_page_count > 0u, "Mixed READY prefix must contain real COW pages");
        // Materialize this exact prefix as the immutable parent for every
        // scheduler. Otherwise ping-pong may legitimately replay the warmup
        // from the committed source and advance its public serial again.
        runtime.cow_checkpoint_required = true;
        runtime.cow_checkpoint_page_capacity_hint = 0u;
        const auto checkpoints = runtime.cow_checkpoint_count;
        do {
            require(std::chrono::steady_clock::now() < deadline, "mixed prefix checkpoint deadline");
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime,warm,work,1u,options,report),
                "mixed prefix checkpoint dispatch");
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime,report), "mixed prefix checkpoint poll");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (runtime.cow_checkpoint_count == checkpoints || runtime.cow_checkpoint_required ||
                 runtime.candidate.dispatch_pending);
        require(runtime.ready.publication_verified && runtime.ready.applied_segment_count == 1u,
            "verified Mixed checkpoint immediately before both suffix descriptors");
        const auto prior_serial = runtime.publication_serial;
        const auto prior_header = runtime.ready.hierarchy.header_ssbo;
        const auto prior_cow = runtime.ready.cow_override_ssbo;
        const size_t live_words = runtime.source.root_count + size_t(5) * runtime.ready.cow_root_override_capacity +
            size_t(20) * runtime.ready.cow_override_page_count;
        require(live_words > 0 && live_words < (1u << 20), "bounded READY byte comparison");
        const auto read_ready = [&] {
            std::vector<uint32_t> words(sizeof(GpuPaintPersistentHierarchyGpuHeader)/4 + live_words);
            GLint previous = 0;
            glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&previous);
            glBindBuffer(GL_COPY_READ_BUFFER,prior_header);
            glGetBufferSubData(GL_COPY_READ_BUFFER,0,sizeof(GpuPaintPersistentHierarchyGpuHeader),words.data());
            glBindBuffer(GL_COPY_READ_BUFFER,prior_cow);
            glGetBufferSubData(GL_COPY_READ_BUFFER,0,live_words*4,
                words.data()+sizeof(GpuPaintPersistentHierarchyGpuHeader)/4);
            glBindBuffer(GL_COPY_READ_BUFFER,GLuint(previous));
            require(glGetError() == GL_NO_ERROR,"actual prior READY header and live COW bytes");
            return words;
        };
        const auto prior_bytes = read_ready();
        if (!schedule) first_serial = prior_serial;
        require(first_serial == prior_serial, "identical READY publication serial before each suffix");
        runtime.continuation_segment_batch_limit = schedule ? 8u : 1u;
        paused = false; slice = 0;
        const bool rejected = run(suffix,2u,paused,slice);
        const bool preserved = runtime.publication_serial == prior_serial &&
            runtime.ready.hierarchy.header_ssbo == prior_header && runtime.ready.cow_override_ssbo == prior_cow &&
            read_ready() == prior_bytes && runtime.ready.applied_segment_count == 1u &&
            owner->current_page_baseline().receipt == old_receipt;
        std::cout << "OrderedPrecision schedule=" << schedule << " largest_slice=" << slice
                  << " suspended=" << paused << " pending_mixed=" << paused_with_pending_target << " rejected=" << rejected << " prior_ready_preserved=" << preserved
                  << " prior_serial=" << prior_serial << " final_serial=" << runtime.publication_serial
                  << " final_prefix=" << runtime.ready.applied_segment_count << std::endl;
        require(slice == (schedule == 0u ? 1u : 2u),
            "ordered precision schedules must dispatch one, two, and two segments respectively");
        all_rejected &= rejected && preserved && (schedule != 2u || (paused && paused_with_pending_target));
    }
    require(all_rejected,"ordered absorption hid an earlier descendant precision rejection");
}

void test_adaptive_stroke_replacement(GLuint work, GLuint publish)
{
    Fixture fixture(2u);
    auto& runtime = fixture.runtime;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        2u, true, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    auto source = default_page_source(work, publish, 2u, 0u, options);
    const auto owner = source->canonical_store_owner();
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(30);
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    for (uint32_t step=0; step<5; ++step) {
        if (step) source = stage_current_page(owner,work,publish,options);
        const auto before = owner->current_page_baseline();
        begin_page_runtime(runtime, source, 900u+step, options, work, report, deadline);
        const auto published = runtime.publication_serial;
        GpuPaintPersistentHierarchyWorkingSegment seg;
        seg.operation = step==4 ? GpuPaintWorkingOperation::Brush : GpuPaintWorkingOperation::HeightRange;
        auto& fp = seg.fixed_point;
        fp.quantum_world=1./1024.; fp.relation_dimensions=3; fp.max_lod=12; fp.coordinate_error_q=14;
        const int radius = step==2 || step==4 ? 1000 : 180;
        fp.inside_proof_enabled=1; fp.inside_radius_q=radius-14; fp.outside_radius_q=radius+14;
        fp.precision_edge_limit_q=step==4 ? 128 : step==0 ? 100 : 20;
        seg.coverage.coverage_radius_q=radius;
        GpuPaintSparseFixedPointRootGpuRecord root{};
        root.bx=64; root.cy=8; root.cz=500;
        if (step==1) { root.az-=160; root.bz-=160; root.cz-=160; }
        if (step==4) {
            root.facet_id=1u; root.bx=128; root.cx=127; root.cy=1; root.cz=0;
            root.clip_enabled=1; root.clip_a=-64; root.clip_b=65; root.clip_c=64;
        }
        seg.roots.push_back(root);
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingReport wr;
        const uint32_t target=step==0 || step==3 || step==4 ? 2u : step==1 ? 3u : 0u;
        require(gpu_paint_build_persistent_hierarchy_working_wire({seg},target,wire,wr) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success, "replacement wire admission");
        bool rejected=false;
        do {
            require(std::chrono::steady_clock::now()<deadline, "replacement runtime timeout");
            auto status=gpu_paint_persistent_hierarchy_working_dispatch(runtime,wire,work,1,options,report);
            check_status(status,"replacement dispatch");
            if (step!=4) require(gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime,wire),"replacement freeze");
            status=gpu_paint_persistent_hierarchy_working_poll(runtime,report);
            if (status==Status::PublicationRejected) { rejected=true; break; }
            check_status(status,"replacement poll");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
                 runtime.ready.applied_segment_count!=1 || runtime.candidate.dispatch_pending);
        if (step==4) {
            require(rejected && report.error_flags==kGpuPaintPersistentHierarchyWorkingErrorPrecision &&
                runtime.publication_serial==published && owner->current_page_baseline().receipt==before.receipt,
                "unresolved clip precision must preserve previous painted Page");
            continue;
        }
        require(!rejected, "replacement valid painting rejected");
        const auto receipt=seal_page_result(runtime,wire,work,options,owner,GpuPaintCanonicalPageAuthorityOperation::HeightRange);
        const auto snapshot=page_snapshot(receipt);
        if (step==2) require(snapshot.nodes.empty(), "full erase did not discard mixed topology");
        else require(!snapshot.nodes.empty() && snapshot.nodes.front().kind==SurfacePaintHierarchyNodeKind::Mixed &&
            snapshot.nodes.front().subdivision==(step==3 ? SurfacePaintSubdivision::Red : SurfacePaintSubdivision::Trisect2),
            "mixed COW changed its descriptor or retained it after full erase");
        publish_page_result(owner,receipt);
    }
}

static AdaptivePaintCounts adaptive_drag_counts(GLuint work, GLuint publish, bool erase)
{
    constexpr uint32_t facets = 3;
    const uint32_t baseline = erase ? 2u : 0u, target = erase ? 0u : 2u;
    Fixture fixture(facets, baseline);
    auto& runtime = fixture.runtime;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        facets, false, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    const auto source = default_page_source(work, publish, facets, baseline, options);
    const auto owner = source->canonical_store_owner();
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime, source, 920, options, work, report);
    GpuPaintPersistentHierarchyWorkingSegment seg;
    auto& fp = seg.fixed_point;
    fp.quantum_world = 1./1024.; fp.relation_dimensions = 3; fp.max_lod = 12;
    fp.coordinate_error_q = 14; fp.inside_proof_enabled = 1;
    fp.brush_end_q = 160; fp.inside_radius_q = 186; fp.outside_radius_q = 214;
    fp.precision_edge_limit_q = 64; seg.coverage.coverage_radius_q = 200;
    const int x[]{75,85,84}, y[]{-1024,-1024,1024};
    for (uint32_t r=0;r<facets;++r) {
        GpuPaintSparseFixedPointRootGpuRecord root{};
        root.facet_id = r;
        root.ax=x[r]; root.bx=x[(r+1)%3]; root.cx=x[(r+2)%3];
        root.ay=y[r]; root.by=y[(r+1)%3]; root.cy=y[(r+2)%3];
        seg.roots.push_back(root);
    }
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingReport wr;
    require(gpu_paint_build_persistent_hierarchy_working_wire({seg},target,wire,wr)==
        GpuPaintPersistentHierarchyWorkingStatus::Success, "slender drag wire");
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
    do {
        require(std::chrono::steady_clock::now()<deadline,"slender drag timeout");
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime,wire,work,1,options,report),"slender drag dispatch");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime,report),"slender drag poll");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
             runtime.ready.applied_segment_count!=1 || runtime.candidate.dispatch_pending);
    AdaptivePaintCounts counts;
    measure_adaptive_arena(runtime,counts);
    const auto receipt=seal_page_result(runtime,wire,work,options,owner,GpuPaintCanonicalPageAuthorityOperation::Brush);
    const auto snapshot=page_snapshot(receipt);
    measure_adaptive_tree(*receipt->archive(),facets,snapshot,counts);
    SurfacePaintSparseHierarchy hierarchy;
    require(surface_paint_hierarchy_from_canonical_snapshot(snapshot,hierarchy),"slender drag hierarchy");
    std::array<bool,3> seen{};
    for (const auto& node:snapshot.nodes) {
        if (node.kind!=SurfacePaintHierarchyNodeKind::Uniform) continue;
        SurfacePaintDyadicTriangle triangle;
        require(hierarchy.cell_dyadic_triangle(node.key,triangle),"captured drag geometry");
        const auto r=node.key.facet_id;
        seen.at(r)=true;
        double lo=1024, hi=-1024;
        for (const auto& v:triangle.vertices) {
            double ordinate=0;
            for (unsigned c=0;c<3;++c)
                ordinate+=double(v.numerator[c])*y[(r+c)%3]/double(uint64_t(1)<<triangle.level);
            lo=std::min(lo,ordinate); hi=std::max(hi,ordinate);
        }
        // The complete source lies over the capsule's straight section. Its
        // exact cross-section is |y| <= 200. Check every categorical leaf.
        constexpr int radius=200, epsilon=64+2*14;
        require(uint32_t(node.state)==target ? lo>=-radius-epsilon && hi<=radius+epsilon :
            uint32_t(node.state)==baseline && (hi<=-radius+epsilon || lo>=radius-epsilon),
            "slender drag category exceeded precision envelope");
    }
    require(seen[0] && seen[1] && seen[2],"all rotated drag facets must contain explicit leaves");
    return counts;
}

void test_adaptive_height(GLuint work, GLuint red, GLuint publish)
{
    for (bool erase : {false, true}) {
        const auto drag = adaptive_drag_counts(work,publish,erase);
        const auto red_drag = adaptive_drag_counts(red,publish,erase);
        require(drag.logical < red_drag.logical, "slender drag did not reduce logical structure");
        std::cout << "adaptive_drag erase=" << erase << " logical_nodes=" << drag.logical
            << " red_logical_nodes=" << red_drag.logical << " live_pages=" << drag.live_pages
            << " red_live_pages=" << red_drag.live_pages << " reserved_cow_bytes=" << drag.reserved_cow_bytes
            << " red_reserved_cow_bytes=" << red_drag.reserved_cow_bytes << '\n';
        AdaptivePaintCounts a, b;
        const auto current = height_snapshot(work, publish, erase, false, false, 2u, true, &a);
        const auto reference = height_snapshot(red, publish, erase, false, false, 2u, true, &b);
        require(std::any_of(current.nodes.begin(), current.nodes.end(), [](const auto& node) {
            return node.kind == SurfacePaintHierarchyNodeKind::Mixed && node.subdivision != SurfacePaintSubdivision::Red;
        }), "slender height facets did not produce any adaptive parents");
        for (const uint32_t facet : {4u,5u}) {
            const auto count = [&](const auto& value) {
                return std::count_if(value.nodes.begin(),value.nodes.end(),[&](const auto& node) {
                    return node.key.facet_id==facet;
                });
            };
            std::cout << "adaptive_height facet=" << facet << " erase=" << erase
                << " logical_nodes=" << count(current) << " red_logical_nodes=" << count(reference) << '\n';
        }
        require(current.nodes.size() < reference.nodes.size(), "adaptive height did not reduce logical nodes");
        std::cout << "adaptive_height erase=" << erase << " logical_nodes=" << current.nodes.size()
            << " red_logical_nodes=" << reference.nodes.size()
            << " live_pages=" << a.live_pages << " red_live_pages=" << b.live_pages
            << " reserved_pages=" << a.reserved_pages << " red_reserved_pages=" << b.reserved_pages
            << " reserved_cow_bytes=" << a.reserved_cow_bytes << " red_reserved_cow_bytes=" << b.reserved_cow_bytes << '\n';
    }
}

void test_height_assignment_precision(GLuint program, GLuint reference, GLuint publish_program)
{
    for (bool erase : {false, true}) {
        const auto old_nodes = height_snapshot(reference, publish_program, erase, false).nodes.size();
        const auto new_nodes = height_snapshot(program, publish_program, erase, false).nodes.size();
        require(new_nodes < old_nodes / 2, "height corner certificate did not reduce structure");
        // Multiple retained intervals must use full replay, without a one-band certificate.
        require(height_snapshot(reference, publish_program, erase, true) == height_snapshot(program, publish_program, erase, true),
            "multi-interval history used a single-interval shortcut");
        std::cout << "Height " << (erase ? "erase" : "paint") << " precision/grammar passed; nodes="
                  << old_nodes << " -> " << new_nodes << "\n";
    }
}
// Fill and gap-fill assign immutable logical cells
// in one operation. Exercise the production Page shader,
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
    if (implicit_origin) {
        // Match the painter's explicit default-page bootstrap before this
        // owner-selected baseline is used by the runtime.
        GpuPaintCanonicalStoreShadowReport seed_report;
        require(owner->seed_page_baseline(source_request.page_baseline, 8u, seed_report) ==
            GpuPaintCanonicalStoreShadowStatus::Seeded, "region implicit origin seed");
    }
    const auto original = owner->current_page_baseline();
    require(original.valid(), "region history needs a valid initial Page");
    std::vector<GpuPaintCanonicalPageBaseline> published;
    SurfacePaintCellKey child0, child2;
    const auto mixed = surface_paint_root_cell_key(facets - 1u);
    require(surface_paint_child_cell_key(mixed, SurfacePaintChild::Corner0, child0) &&
        surface_paint_child_cell_key(mixed, SurfacePaintChild::Corner2, child2), "region Page child keys");
    Fixture fixture(facets);
    auto& runtime = fixture.runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    const auto prepare_residency = [&](const GpuPaintCanonicalPageBaseline& current) {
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
        return next;
    };
    const auto stage_baseline = [&](const GpuPaintCanonicalPageBaseline& current) {
        paged = prepare_residency(current);
    };
    const auto navigate = [&](GpuPaintCanonicalStoreHistoryDirection direction,
                              const GpuPaintCanonicalPageBaseline& expected) {
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalPageBaseline target;
        GpuPaintCanonicalStoreShadowReport report;
        const auto previous = owner->current();
        const auto previous_cursor = owner->history_cursor();
        // Exercise the same Page-only path as the painter, including Undo to
        // the StoreProjection origin. A CPU-history fallback would mask loss
        // of the Page redo branch at that boundary.
        require(owner->prepare_page_history_transition(direction, preflight, target, report) ==
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && target.revision == expected.revision &&
            target.semantic_identity == expected.semantic_identity && target.receipt == expected.receipt,
            "region Page history preflight must select the retained immutable target");
        auto next = prepare_residency(target);
        require(next->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
            next->canonical_store_owner() == owner && owner->current() == previous &&
            owner->history_cursor() == previous_cursor,
            "private history residency must not publish its StoreProjection or move the cursor");
        require(owner->commit_history_transition(preflight, report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
            owner->current_page_baseline().archive == expected.archive,
            "region Page undo/redo did not restore the exact immutable value");
        paged = std::move(next);
    };
    for (uint32_t pass = 0u; pass < 4u; ++pass) {
        if (pass == 3u) {
            navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, published[0]);
            navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, original);
            require(paged->canonical_store_owner() == owner && owner->history_size() == 2u &&
                owner->history_cursor() == 0u, "origin residency must preserve Page redo history");
            navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, published[0]);
            navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, published[1]);
            navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, published[0]);
            navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, original);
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
        require(runtime.ready.dispatch_evidence_layout == GpuPaintDispatchEvidenceLayout::PageDirtyBitmap &&
            runtime.ready.publication_verified, "Page region must publish validated Page evidence");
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
        // The current renderer can move to the successor while the sealed
        // stroke is still displayed over its retained predecessor. Publication
        // must neither re-key that baseline nor masquerade it as the target.
        const auto display_lease = gpu_paint_persistent_hierarchy_working_source_residency(runtime);
        require(display_lease && display_lease != paged && display_lease->view().resident &&
            display_lease->page_baseline().receipt == predecessor.receipt &&
            display_lease->page_baseline().archive == predecessor.archive &&
            display_lease->revision() == predecessor.revision &&
            display_lease->revision() != current.revision &&
            display_lease->canonical_store_owner()->current_page_baseline().receipt == current.receipt,
            "Page publication replaced the sealed preview baseline or certified it as the target");
    }
    require(owner->history_size() == 1u && published.size() == 3u,
        "fill after Undo must replace the redo branch with one new Page transaction");
    navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, original);
    navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, published.back());
    require(glGetError() == GL_NO_ERROR, "region Page GL error");
}

static void test_compact_display_transfer(
    const std::shared_ptr<GpuPaintPagedStoreResidency>& original,
    const GpuPaintPagedStoreResidencyRequest& request)
{
    const auto canonical_baseline = original->page_baseline();
    uint32_t default_facet = 0u;
    while (default_facet < canonical_baseline.root_count &&
        canonical_baseline.archive->root(default_facet)) ++default_facet;
    require(default_facet < canonical_baseline.root_count, "transfer needs an implicit default facet");
    const auto expanded_archive = GpuPaintWorkingPageArchive::prepare(canonical_baseline.archive,
        canonical_baseline.root_count, canonical_baseline.archive->source_page_capacity,
        {{canonical_baseline.archive->source_page_capacity + canonical_baseline.archive->page_capacity(), {default_facet},
          {{0u, 1u, UINT32_MAX, 0u}}, {}}});
    auto transfer_request = request;
    ++transfer_request.revision.commit_revision;
    ++transfer_request.revision.stroke_id;
    auto expanded_receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_terminal_working_shadow(expanded_archive,
        request.receipt, transfer_request.revision, request.identity,
        canonical_baseline.root_count, canonical_baseline.default_state,
        canonical_baseline.revision.commit_revision, 1u,
        GpuPaintCanonicalPageAuthorityOperation::Brush, *expanded_receipt),
        "expanded transfer Page receipt needs complete Store-value verification");
    auto expanded_source = std::make_shared<GpuPaintPagedStoreResidency>();
    auto expanded_request = transfer_request;
    expanded_request.archive = expanded_archive;
    expanded_request.page_baseline = GpuPaintCanonicalPageBaseline::from_receipt(
        expanded_receipt, transfer_request.revision);
    require(expanded_archive && expanded_source->stage(expanded_request), "expanded transfer source stage");
    wait_page_source(expanded_source);
    const auto baseline = expanded_source->page_baseline();
    const auto before_view = expanded_source->view();
    auto restaged = std::make_shared<GpuPaintPagedStoreResidency>();
    require(restaged->stage(transfer_request), "compact transfer target stage");
    wait_page_source(restaged);
    const auto target_baseline = restaged->page_baseline();
    require(baseline.valid() && baseline.semantic_identity == target_baseline.semantic_identity &&
        baseline.archive->roots.size() == target_baseline.archive->roots.size() + 1u,
        "compact transfer needs equal values with different physical root counts");
    require(baseline.page_authority && !target_baseline.page_authority &&
        before_view.logical_hash == baseline.semantic_identity.visible_hash &&
        restaged->view().logical_hash == request.identity.visible_hash &&
        before_view.logical_hash != restaged->view().logical_hash,
        "compact transfer must exercise distinct Page-semantic and Store-compatibility hash lanes");

    // Compile and upload the fixture's real Mixed roots. The test exercises
    // ownership of valid GL data without needing GUI shaders or frame capture.
    SurfacePaintHostVector<uint32_t> words;
    words.reserve(4096u);
    std::vector<std::array<uint32_t, 2>> roots;
    std::vector<uint8_t> labels(baseline.root_count, uint8_t(baseline.default_state));
    GpuPaintArchiveReadCursor reader(*baseline.archive);
    std::atomic<bool> cancelled{false};
    uint32_t max_material = 0u;
    const char* reason = "none";
    GpuPaintCompactGroupDedup dedup;
    require(dedup.initialize(), "compact transfer shared-group fixture scratch");
    for (size_t root_index = 0u; root_index < baseline.archive->roots.size(); ++root_index) {
        const auto& root = baseline.archive->roots[root_index];
        if ((root.node[1] & 7u) == 1u) {
            labels[root.facet] = uint8_t(root.node[0]);
            max_material = std::max(max_material, root.node[0]);
            continue;
        }
        uint32_t token = UINT32_MAX;
        const size_t first_word = words.size();
        require(reader.append_canonical_compact_root(root, words, words.capacity(), token,
            max_material, cancelled, reason) == GpuPaintCanonicalCompactStatus::Complete,
            "compact transfer fixture compile");
        require(dedup.compact_root(words, first_word, token, cancelled) ==
            GpuPaintCompactGroupDedup::Result::Complete, "compact transfer exact shared groups");
        labels[root.facet] = 255u;
        roots.push_back({root.facet, token});
    }
    require(roots.size() > words.size() / 4u && words.size() == 4u &&
        std::all_of(roots.begin(), roots.end(), [&](const auto& root) { return root[1] == roots.front()[1]; }),
        "compact transfer must exercise complete Mixed roots sharing fewer actual groups");
    dedup.release();
    struct GlCleanup {
        GLuint buffers[6]{}, textures[6]{};
        ~GlCleanup() { glDeleteTextures(6, textures); glDeleteBuffers(6, buffers); }
    } names;
    glGenBuffers(6, names.buffers); glGenTextures(6, names.textures);
    const void* data[]{labels.data(), roots.data(), words.data()};
    const size_t bytes[]{labels.size(), roots.size() * sizeof(roots.front()), words.size() * 4u};
    const GLenum format[]{GL_R8UI, GL_RG32UI, GL_R32UI};
    for (size_t i = 0u; i < 3u; ++i) {
        glBindBuffer(GL_TEXTURE_BUFFER, names.buffers[i]);
        glBufferData(GL_TEXTURE_BUFFER, GLsizeiptr(bytes[i]), data[i], GL_STATIC_DRAW);
        glBindTexture(GL_TEXTURE_BUFFER, names.textures[i]);
        glTexBuffer(GL_TEXTURE_BUFFER, format[i], names.buffers[i]);
    }
    require(glGetError() == GL_NO_ERROR, "compact transfer fixture GL upload");
    GpuPaintMeshResources source, target;
    source.mesh_idx = target.mesh_idx = 0;
    source.mesh_revision = target.mesh_revision = baseline.revision.mesh_revision;
    source.domain_revision = target.domain_revision = baseline.revision.domain_revision;
    source.source_facet_count = target.source_facet_count = baseline.root_count;
    source.paged_store_residency = expanded_source; target.paged_store_residency = restaged;
    // A transferable display includes the real indexed source streams, not
    // only its compact labels. Repeated source triangles keep this fixture
    // small while exercising the production source-ownership admission.
    indexed_triangle_set source_mesh;
    source_mesh.vertices = {Vec3f(0.f, 0.f, 0.f), Vec3f(1.f, 0.f, 0.f), Vec3f(0.f, 1.f, 0.f)};
    source_mesh.indices.assign(baseline.root_count, Vec3i32(0, 1, 2));
    const std::array<float, 9> source_positions{0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f};
    std::vector<uint32_t> source_indices(size_t(baseline.root_count) * 3u);
    std::vector<float> source_normals(size_t(baseline.root_count) * 3u, 0.f);
    for (uint32_t facet = 0u; facet < baseline.root_count; ++facet) {
        for (uint32_t corner = 0u; corner < 3u; ++corner)
            source_indices[size_t(facet) * 3u + corner] = corner;
        source_normals[size_t(facet) * 3u + 2u] = 1.f;
    }
    const void* source_data[]{source_positions.data(), source_indices.data(), source_normals.data()};
    const size_t source_bytes[]{sizeof(source_positions), source_indices.size() * sizeof(uint32_t),
        source_normals.size() * sizeof(float)};
    const GLenum source_format[]{GL_R32F, GL_R32UI, GL_RGB32F};
    for (size_t i = 0u; i < 3u; ++i) {
        glBindBuffer(GL_TEXTURE_BUFFER, names.buffers[i + 3u]);
        glBufferData(GL_TEXTURE_BUFFER, GLsizeiptr(source_bytes[i]), source_data[i], GL_STATIC_DRAW);
        glBindTexture(GL_TEXTURE_BUFFER, names.textures[i + 3u]);
        glTexBuffer(GL_TEXTURE_BUFFER, source_format[i], names.buffers[i + 3u]);
    }
    source.source_position_buffer = names.buffers[3]; source.source_position_tbo_texture = names.textures[3];
    source.source_facet_index_buffer = names.buffers[4]; source.source_facet_index_tbo_texture = names.textures[4];
    source.source_facet_normal_ssbo = names.buffers[5]; source.source_facet_normal_tbo_texture = names.textures[5];
    source.source_position_bytes = source_bytes[0]; source.source_facet_index_bytes = source_bytes[1];
    source.source_facet_normal_bytes = source_bytes[2]; source.index_count = GLsizei(baseline.root_count * 3u);
    source.initialized = source.enabled_for_mesh = true;
    require(gpu_paint_build_indexed_source_visibility(source_mesh, source.indexed_source_visibility) &&
        glGetError() == GL_NO_ERROR, "compact transfer real indexed source fixture");
    auto projection = std::make_shared<GpuPaintRootDisplayProjection>();
    projection->archive = baseline.archive;
    projection->publication_serial = before_view.publication_serial;
    projection->working_revision = before_view.working_revision;
    projection->logical_hash = before_view.logical_hash;
    projection->compact_requested = projection->compact_build_complete = true;
    projection->uniform_roots = uint32_t(baseline.archive->roots.size() - roots.size());
    projection->mixed_roots = uint32_t(roots.size()); projection->max_material = max_material;
    projection->compact_build_actual_groups = words.size() / 4u;
    projection->compact_build_actual_mixed_roots = roots.size();
    projection->coverage.identity = baseline.semantic_identity;
    projection->coverage.source_roots = baseline.root_count;
    projection->coverage.explicit_roots = uint32_t(baseline.archive->roots.size());
    projection->coverage.uniform_roots = projection->uniform_roots;
    projection->coverage.mixed_roots = projection->mixed_roots;
    projection->coverage.groups = words.size() / 4u;
    projection->coverage.verified = true;
    projection->mixed_ranges.push_back({0u, uint32_t(baseline.archive->roots.size())});
    projection->ready.store(true, std::memory_order_release);
    source.root_display_projection = projection;
    source.root_display_buffer = names.buffers[0]; source.root_display_texture = names.textures[0];
    source.compact_mixed_root_buffer = names.buffers[1]; source.compact_mixed_root_texture = names.textures[1];
    source.compact_mixed_group_buffer = names.buffers[2]; source.compact_mixed_group_texture = names.textures[2];
    source.root_display_uploaded_bytes = bytes[0]; source.compact_mixed_roots_uploaded_bytes = bytes[1];
    source.compact_mixed_uploaded_bytes = source.compact_mixed_group_split_bytes = bytes[2];
    source.root_display_publication_serial = source.compact_mixed_publication_serial = before_view.publication_serial;
    source.root_display_working_revision = source.compact_mixed_working_revision = before_view.working_revision;
    source.root_display_logical_hash = source.compact_mixed_logical_hash = before_view.logical_hash;
    source.compact_mixed_ready = true;
    source.compact_display_value_key.archive = baseline.archive;
    source.compact_display_value_key.receipt = baseline.receipt;
    source.compact_display_value_key.canonical_source = baseline.canonical_source;
    source.compact_display_value_key.revision = baseline.revision;
    source.compact_display_value_key.identity = baseline.semantic_identity;
    source.compact_display_value_key.root_count = baseline.root_count;
    source.compact_display_value_key.default_state = baseline.default_state;
    source.compact_display_value_key.mesh_idx = source.mesh_idx;
    source.compact_display_value_key.valid = true;
    source.hover_frame_cache_valid = source.hover_frame_cache_archive_complete = true;
    source.hover_frame_cache_adoption_receipt.pending = source.pending_color_cache.valid = true;
    source.last_render_used_gpu = true;
    target.last_render_provisional = true;

    GpuPaintCompactDisplayTransfer transfer;
    projection->coverage.verified = false;
    require(!gpu_paint_take_compact_display(source, baseline, transfer) &&
        !transfer.valid() && source.root_display_buffer == names.buffers[0],
        "unsealed compact coverage became transferable");
    projection->coverage.verified = true;
    require(gpu_paint_take_compact_display(source, baseline, transfer) && transfer.valid() &&
        !source.root_display_projection && source.root_display_buffer == 0u &&
        source.compact_mixed_root_buffer == 0u && source.compact_mixed_group_buffer == 0u &&
        !source.compact_mixed_ready && !source.hover_frame_cache_valid &&
        !source.hover_frame_cache_adoption_receipt.pending,
        "compact transfer must move the sole active GL owner and retire its frame proof");
    require(!projection->archive && projection->mixed_ranges.empty() &&
        !projection->mixed_ranges_complete && transfer.display.key.archive.expired() &&
        transfer.display.key.receipt.expired() && transfer.display.key.canonical_source.expired(),
        "compact transfer retained old Page payload or old physical root indices");
    GpuPaintCompactDisplayTransfer failed_replacement;
    require(!gpu_paint_prepare_and_swap_compact_scene_handoff(transfer, failed_replacement,
            [&](GpuPaintCompactDisplayTransfer& candidate) noexcept {
                return gpu_paint_take_compact_display(source, baseline, candidate);
            }) && transfer.valid() && transfer.source_valid() &&
        transfer.display.projection == projection && transfer.page_residency == expanded_source &&
        transfer.display.root_display_buffer == names.buffers[0] && !failed_replacement.valid() &&
        glIsBuffer(names.buffers[0]) == GL_TRUE && glIsTexture(names.textures[0]) == GL_TRUE &&
        glIsBuffer(names.buffers[3]) == GL_TRUE && glIsTexture(names.textures[3]) == GL_TRUE,
        "failed duplicate transfer must preserve the staged native display and its live source names");
    require(gpu_paint_adopt_indexed_source(target, transfer) &&
        target.source_position_buffer == names.buffers[3] &&
        target.source_facet_index_buffer == names.buffers[4] &&
        target.source_facet_normal_ssbo == names.buffers[5] &&
        target.indexed_source_visibility.valid() && !transfer.source_valid(),
        "source adoption must move the qualified indexed streams without reuploading");
    const auto identity = transfer.display.key.identity;
    transfer.display.key.identity.visible_hash ^= 1u;
    require(!gpu_paint_adopt_compact_display(target, transfer) && transfer.valid() &&
        target.root_display_buffer == 0u && glIsBuffer(names.buffers[0]) == GL_TRUE,
        "compact transfer accepted a different Page value or consumed a rejection");
    transfer.display.key.identity = identity;
    ++transfer.display.key.revision.stroke_id;
    require(!gpu_paint_adopt_compact_display(target, transfer),
        "compact transfer ignored the full publication revision");
    transfer.display.key.revision = baseline.revision;

    // Policy boundary injection only: do not allocate a half-GiB buffer in the
    // default GL suite. An active ownership move is not an inactive history
    // cache admission, even when its declared retained size exceeds that cap.
    transfer.display.retained_bytes = kCompactHistoryBudgetBytes + 1u;
    require(gpu_paint_adopt_compact_display(target, transfer) && !transfer.valid() &&
        target.root_display_buffer == names.buffers[0] &&
        target.compact_mixed_root_buffer == names.buffers[1] &&
        target.compact_mixed_group_buffer == names.buffers[2] &&
        projection->archive == target_baseline.archive &&
        projection->publication_serial == restaged->view().publication_serial &&
        projection->logical_hash == restaged->view().logical_hash &&
        !target.last_render_used_gpu && target.last_render_provisional &&
        !target.hover_frame_cache_valid && !target.hover_frame_cache_archive_complete &&
        !target.hover_frame_cache_adoption_receipt.pending && !target.pending_color_cache.valid,
        "compact adoption duplicated GL names, rejected active bytes, or invented frame ACK");
    const auto& coverage = projection->coverage;
    require(coverage.explicit_roots != target_baseline.archive->roots.size() &&
        coverage.covers_draw(target_baseline.semantic_identity, target_baseline.root_count,
            roots.size(), bytes[0], bytes[1], bytes[2]),
        "same-value handoff failed complete coverage after physical root folding");
    require(!coverage.covers_draw(target_baseline.semantic_identity, target_baseline.root_count,
            roots.size() - 1u, bytes[0], bytes[1], bytes[2]) &&
        !coverage.covers_draw(target_baseline.semantic_identity, target_baseline.root_count,
            roots.size(), bytes[0] - 1u, bytes[1], bytes[2]) &&
        !coverage.covers_draw(target_baseline.semantic_identity, target_baseline.root_count,
            roots.size(), bytes[0], bytes[1], bytes[2] - 16u),
        "partial mixed draw or upload acquired complete value coverage");
    std::vector<uint32_t> observed(words.size());
    glBindBuffer(GL_TEXTURE_BUFFER, target.compact_mixed_group_buffer);
    glGetBufferSubData(GL_TEXTURE_BUFFER, 0, GLsizeiptr(bytes[2]), observed.data());
    require(std::equal(observed.begin(), observed.end(), words.begin()),
        "compact ownership move changed display tokens");
    // The production replacement helper must defer retirement of the old GL
    // allocation until a complete new display has been prepared and installed.
    GLuint retired_buffer = 0u;
    glGenBuffers(1, &retired_buffer);
    glBindBuffer(GL_TEXTURE_BUFFER, retired_buffer);
    const uint32_t retired_value = 17u;
    glBufferData(GL_TEXTURE_BUFFER, sizeof(retired_value), &retired_value, GL_STATIC_DRAW);
    transfer.source_position_buffer = retired_buffer;
    GpuPaintCompactDisplayTransfer retired_owner;
    require(gpu_paint_prepare_and_swap_compact_scene_handoff(transfer, retired_owner,
            [&](GpuPaintCompactDisplayTransfer& candidate) noexcept {
                return gpu_paint_take_compact_display(target, target_baseline, candidate);
            }) && transfer.valid() && transfer.source_valid() &&
        transfer.display.root_display_buffer == names.buffers[0] &&
        retired_owner.source_position_buffer == retired_buffer &&
        glIsBuffer(retired_buffer) == GL_TRUE && glIsBuffer(names.buffers[0]) == GL_TRUE,
        "replacement must install the complete new display before retiring the old GL owner");
    gpu_paint_release_compact_display_transfer(retired_owner);
    require(glIsBuffer(retired_buffer) == GL_FALSE && glIsBuffer(names.buffers[0]) == GL_TRUE,
        "old-owner retirement must preserve the installed replacement names");
    GpuPaintCompactDisplayTransfer moved(std::move(transfer));
    require(!transfer.valid() && moved.valid(), "compact transfer move duplicated ownership");
    gpu_paint_release_compact_display_transfer(moved);
    for (size_t i = 0u; i < 6u; ++i) {
        require(glIsBuffer(names.buffers[i]) == GL_FALSE && glIsTexture(names.textures[i]) == GL_FALSE,
            "compact transfer final owner did not release GL resources");
        names.buffers[i] = names.textures[i] = 0u;
    }
    require(glGetError() == GL_NO_ERROR, "compact transfer GL errors");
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
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(facets, false,
        kGpuPaintMemoryFallbackBudgetBytes, false, true);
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
    test_compact_display_transfer(paged, request);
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
            height_fixture.runtime.ready.dispatch_evidence_layout == GpuPaintDispatchEvidenceLayout::PageDirtyBitmap,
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
    begin_page_runtime(runtime, paged, 7u, options, program, report);
    const auto old_header = runtime.source.header_ssbo;
    {
        const auto display_lease = gpu_paint_persistent_hierarchy_working_source_residency(runtime);
        require(display_lease == paged && display_lease->view().resident &&
            display_lease->page_baseline().archive == page_baseline.archive,
            "display composition did not borrow the exact stroke-start owner");
    }
    auto begin = [&](uint64_t stroke) {
        return gpu_paint_persistent_hierarchy_working_begin_from_paged_store(runtime, paged,
            page_baseline.semantic_identity, identity, true, 1u, 1u, 1u, stroke, options, program, report);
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
            runtime.ready.hierarchy.logical_hash == page_baseline.semantic_identity.visible_hash &&
            runtime.ready.dispatch_evidence_layout == GpuPaintDispatchEvidenceLayout::PageDirtyBitmap,
            "paged seed lost canonical Store identity or Page evidence");
    };
    await_begin(8u);
    auto wrong_identity = identity;
    wrong_identity.structure_hash ^= 1u;
    const auto seeded_header = runtime.ready.hierarchy.header_ssbo;
    require(gpu_paint_persistent_hierarchy_working_begin_from_paged_store(runtime, paged,
        page_baseline.semantic_identity, wrong_identity, true, 1u, 1u, 1u, 9u, options, program, report) == Status::SourceNotReady &&
        runtime.ready.hierarchy.header_ssbo == seeded_header && runtime.stroke_id == 8u,
        "mismatched canonical identity replaced a verified baseline");

    // Compare the old incremental scan with facet-indexed traversal, root
    // batching and forced cursor continuation on identical canonical subtrees.
    // Each epoch cancels its private predecessor; Store/history stay unchanged.
    SurfacePaintHierarchySnapshot reference;
    uint64_t reference_cell_tests = 0u;
    for (uint32_t pass = 0u; pass < 10u; ++pass) {
        const uint32_t target = pass < 5u ? 22u : 0u;
        const uint32_t variant = pass % 5u;
        options = gpu_paint_persistent_hierarchy_working_options_for_source(
            facets, false, request.budget_bytes, variant >= 2u, true);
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
        if (variant == 4u) {
            // Regression for pid=34796 stroke 19: re-entry already owns a
            // shared committed Page parent, but the preferred empty frontier
            // exceeds the budget. Apply pressure after rearm has fenced and
            // retired the previous variant's private scratch allocation.
            options.frontier_capacity = 1u << 20;
            options.total_residency_budget_bytes = 64ull << 20;
        }
        const auto brush_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        uint64_t cell_tests = 0u;
        uint32_t cursor_pauses = 0u, confirmed_work_yields = 0u;
        bool startup_rebalanced = false;
        const auto seed_header = runtime.ready.hierarchy.header_ssbo;
        const auto seed_source = gpu_paint_persistent_hierarchy_working_source_residency(runtime);
        require(seed_source == paged, "startup seed must retain its exact committed source lease");
        const auto seed_view = seed_source->view();
        require(seed_view.resident &&
            !gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).resident,
            "update-zero working metadata must display through the committed source lease");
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
            const auto dispatched = gpu_paint_persistent_hierarchy_working_dispatch(
                runtime, wire, program, 1u, options, report);
            check_status(dispatched, "paged brush dispatch");
            if (dispatched == Status::Paused && runtime.ready.update_serial == 0u) {
                startup_rebalanced = true;
                const auto retained_source = gpu_paint_persistent_hierarchy_working_source_residency(runtime);
                require(retained_source == seed_source, "startup shrink lost its committed source lease");
                const auto retained = retained_source->view();
                require(runtime.ready.hierarchy.header_ssbo == seed_header && glIsBuffer(seed_header) &&
                    retained.resident && retained.header_ssbo == seed_view.header_ssbo &&
                    glIsBuffer(retained.header_ssbo) && retained.logical_hash == seed_view.logical_hash &&
                    retained.cow_parent_page_cache == seed_view.cow_parent_page_cache &&
                    retained_source->page_baseline().archive == page_baseline.archive &&
                    canonical_owner->current_page_baseline().receipt == owner_baseline.receipt &&
                    !gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).resident,
                    "startup shrink must retain the immutable Page seed and committed owner");
            }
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
            if (runtime.candidate.work_continuation_pending && !runtime.candidate.dispatch_pending) {
                // The fence already confirmed WORK and the next dispatch is
                // required. Windows may round sleep(1ms) to about 15ms; do not
                // add that delay after every deliberately tiny work quantum.
                ++confirmed_work_yields;
                std::this_thread::yield();
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
            runtime.ready.applied_segment_count != wire.segments.size() || runtime.candidate.dispatch_pending);
        std::cout << "PagedBrushWait pass=" << pass << " variant=" << variant
            << " segment_cell_quantum=" << options.max_segment_cell_tests
            << " continuation_segment_cell_quantum=" << options.continuation_max_segment_cell_tests
            << " cursor_pause_receipts=" << cursor_pauses
            << " confirmed_work_yields=" << confirmed_work_yields
            << " inflight_wait_policy=sleep_1ms deadline_seconds=60" << '\n';
        const auto ready = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        if (variant == 4u)
            require(startup_rebalanced && runtime.frontier_capacity_hint < options.frontier_capacity,
                "shared Page startup must recover by shrinking its empty window under the real budget");
        // Rearm shares the immutable committed parent; only a working archive
        // checkpoint may replace it. All mutation stays in the private COW.
        require(ready.resident && ready.cow_parent_page_cache &&
            (runtime.cow_checkpoint_count != 0u ||
             ready.cow_parent_page_cache == display.cow_parent_page_cache) &&
            ready.cow_override_ssbo != 0u &&
            ready.cow_override_ssbo != ready.cow_parent_override_ssbo &&
            ready.cow_override_ssbo != display.cow_parent_override_ssbo &&
            ready.cow_override_ssbo != display.cow_override_ssbo &&
            ready.cow_root_override_count != 0u && ready.cow_override_page_count != 0u,
            "working stroke must retain its immutable parent and separate private COW");
        const auto retained_source = gpu_paint_persistent_hierarchy_working_source_residency(runtime);
        const auto source_baseline = paged->page_baseline();
        const auto committed_baseline = canonical_owner->current_page_baseline();
        require(retained_source == paged &&
            source_baseline.receipt == page_baseline.receipt &&
            source_baseline.archive == page_baseline.archive &&
            source_baseline.revision == page_baseline.revision &&
            source_baseline.semantic_identity == page_baseline.semantic_identity &&
            committed_baseline.receipt == owner_baseline.receipt &&
            committed_baseline.archive == owner_baseline.archive &&
            committed_baseline.revision == owner_baseline.revision &&
            committed_baseline.semantic_identity == owner_baseline.semantic_identity &&
            committed_baseline.canonical_source == owner_baseline.canonical_source &&
            committed_baseline.compatibility_identity == owner_baseline.compatibility_identity &&
            paged->matches(revision, identity) && paged->receipt() != nullptr &&
            paged->receipt()->snapshot() == baseline,
            "private working COW must preserve the exact source and committed baseline");
        const auto result_receipt = seal_page_result(runtime, wire, program, options, canonical_owner,
            GpuPaintCanonicalPageAuthorityOperation::Brush);
        const auto result = page_snapshot(result_receipt);
        require(result != baseline && surface_paint_hierarchy_snapshot_is_valid(result),
            "paged brush lost its exact canonical baseline");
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
    auto display_lease = gpu_paint_persistent_hierarchy_working_source_residency(runtime);
    require(display_lease && !display_lease->view().resident,
        "history-revoked display lease must not qualify an old framebuffer");
    gpu_paint_persistent_hierarchy_working_release(runtime);
    require(!gpu_paint_persistent_hierarchy_working_source_residency(runtime) &&
        !owner.expired() && glIsBuffer(base.header_ssbo),
        "one-call display lease lost its physical owner across runtime cleanup");
    display_lease.reset();
    require(owner.expired() && !glIsBuffer(base.header_ssbo) && glGetError() == GL_NO_ERROR,
        "last GL owner release leaked the paged facade");
    std::cout << "Canonical paged Store: metadata, cancellation, next stroke, paint/erase and owner release passed\n";
}

// Exercise the actual receipt validation -> private maintenance publication
// boundary. Inject only the CPU root quantum and admission lookahead
// (the 145/118 log case), never a forged GPU receipt or relaxed validation.
static GpuPaintPageSemanticIdentityV2 test_private_pin_pressure(GLuint program, GLuint publish_program,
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
        auto options = gpu_paint_persistent_hierarchy_working_options_for_source(16u, true,
            kGpuPaintMemoryFallbackBudgetBytes, false, true);
        auto source = default_page_source(program, publish_program, 16u, 0u, options);
        begin_page_runtime(runtime, source, 7u, options, program, report);
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 1u;
        // Singleton height descriptors use the root quantum instead of the
        // generic segment cap. Keep this fixture's exact one-root seed.
        runtime.continuation_height_root_limit = 1u;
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
        if (required == 118u) {
            struct RestorePinHostLimit {
                uint64_t bytes = surface_paint_host_memory().stats().limit_bytes;
                uint64_t rejections = surface_paint_host_memory_thread_rejections();
                ~RestorePinHostLimit() {
                    surface_paint_host_memory().set_limit(bytes);
                    surface_paint_host_memory_thread_rejections() = rejections;
                }
            } restore_pin_limit;
            auto* cache = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).cow_parent_page_cache;
            require(cache && cache->archive && !runtime.cow_checkpoint_required,
                "page-cache host-pressure public runtime fixture");
            const auto original_archive = cache->archive;
            const auto original_buffer = cache->buffer;
            const auto original_pins = cache->pinned_block_count();
            const auto original_required = cache->last_pin_required_blocks;
            const auto ready_header = runtime.ready.hierarchy.header_ssbo;
            const auto ready_cow = runtime.ready.cow_override_ssbo;
            const auto ready_applied = runtime.ready.applied_segment_count;
            const auto publication = runtime.publication_serial;
            const auto used = surface_paint_host_memory().stats().used_bytes;
            surface_paint_host_memory().set_limit(used);
            bool escaped = false;
            Status refused = Status::InvalidArgument;
            try {
                refused = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                    1u, options, report);
            } catch (const std::bad_alloc&) { escaped = true; }
            require(!escaped && refused == Status::AdmissionRejected &&
                report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget &&
                report.previous_ready_preserved && !runtime.candidate.dispatch_pending &&
                !runtime.cow_checkpoint_required && runtime.publication_serial == publication &&
                runtime.ready.hierarchy.header_ssbo == ready_header && runtime.ready.cow_override_ssbo == ready_cow &&
                runtime.ready.applied_segment_count == ready_applied && cache->archive == original_archive &&
                cache->buffer == original_buffer && glIsBuffer(original_buffer) &&
                cache->pinned_block_count() == original_pins && cache->last_pin_required_blocks == original_required &&
                surface_paint_host_memory().stats().used_bytes == used &&
                surface_paint_host_memory_thread_rejections() > restore_pin_limit.rejections,
                "PAGE_CACHE_HOST_BUDGET_RED: public dispatch must report HostByteBudget and preserve exact READY/pins on admission OOM");
        }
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
                            glIsBuffer(source->base_view().header_ssbo) && !glIsBuffer(ready_buffer),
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
    require(report.dispatch_evidence_layout == GpuPaintDispatchEvidenceLayout::PageDirtyBitmap &&
        report.page_dirty_bitmap_word_capacity != 0u &&
        report.page_dirty_bitmap_bytes == std::max<uint64_t>(16u,
            uint64_t(report.page_dirty_bitmap_word_capacity) * sizeof(uint32_t)),
        "Page prewarm must account the allocated dirty bitmap bytes");
    for (const auto* set : {&runtime.ready, &runtime.candidate}) {
        require(set->dispatch_evidence_layout == GpuPaintDispatchEvidenceLayout::PageDirtyBitmap,
            "Page prewarm must use Page dirty bitmap evidence");
        std::vector<uint32_t> bitmap(set->dispatch_evidence_word_capacity, UINT32_MAX);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, set->dispatch_evidence_ssbo);
        GLint64 allocated_bytes = 0;
        glGetBufferParameteri64v(GL_SHADER_STORAGE_BUFFER, GL_BUFFER_SIZE, &allocated_bytes);
        require(allocated_bytes == GLint64(report.page_dirty_bitmap_bytes),
            "Page evidence admission must match the actual allocation");
        glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
            GLsizeiptr(bitmap.size() * sizeof(uint32_t)), bitmap.data());
        require(std::all_of(bitmap.begin(), bitmap.end(), [](uint32_t word) { return word == 0u; }),
            "Page dirty bitmap must start clear");
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // Missing Page qualification must reject before mutating an already prepared Page set.
    const auto ready_bitmap = runtime.ready.dispatch_evidence_ssbo;
    const auto candidate_bitmap = runtime.candidate.dispatch_evidence_ssbo;
    const auto owned_bytes = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
    options.page_native_fast_path = false;
    require(gpu_paint_persistent_hierarchy_working_prewarm(runtime, fixture.source.root_count,
        options, report, fixture.source.owner_resident_bytes) == Status::SourceNotReady &&
        runtime.ready.dispatch_evidence_ssbo == ready_bitmap &&
        runtime.candidate.dispatch_evidence_ssbo == candidate_bitmap &&
        gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == owned_bytes &&
        glGetError() == GL_NO_ERROR,
        "missing Page admission must preserve already allocated Page evidence");

}

static void test_cold_page_display_rebound()
{
    using HistoryStatus = GpuPaintCanonicalStoreShadowStatus;
    using ColdStatus = GpuPaintCanonicalStoreColdHistoryStatus;
    auto owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
    auto origin = CanonicalPageSource::create_default(4u, SurfacePaintState::Unpainted);
    const auto implicit = GpuPaintCanonicalPageBaseline::from_implicit_default(origin, {1u, 1u, 1u, 0u});
    GpuPaintCanonicalStoreShadowReport report;
    require(implicit.valid() && !owner->rebound_cold_page_baseline(implicit).valid() &&
        !owner->rebound_cold_page_baseline({}).valid() &&
        owner->seed_page_baseline(implicit, 8u, report) == HistoryStatus::Seeded &&
        !owner->rebound_cold_page_baseline(implicit).valid(),
        "default or empty Page acquired a cold display tuple");

    const uint32_t source = origin->source_page_capacity;
    GpuPaintArchivePage packed{};
    for (uint32_t c = 0u; c < 4u; ++c) {
        const GpuPaintArchiveNode child{c + 2u, 1u, UINT32_MAX, 0u};
        std::copy(child.begin(), child.end(), packed.begin() + c * 4u);
    }
    packed[16] = UINT32_MAX; packed[17] = 1u; packed[18] = 3u;
    auto raw = GpuPaintWorkingPageArchive::prepare(origin, 4u, source,
        {{source, {0u}, {{255u, 3u, source, 1u}}, {packed}}});
    require(raw && raw->has_page_payload(), "cold display raw fixture");
    const SurfacePaintRevision painted_revision{1u, 1u, 2u, 1u};
    const auto baseline_for_archive = [&](const std::shared_ptr<const GpuPaintWorkingPageArchive>& value) {
        auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
        require(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            value, painted_revision, 4u, SurfacePaintState::Unpainted, 1u, 1u,
            implicit.semantic_identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            *receipt) == GpuPaintTerminalPageCandidateStatus::Prepared,
            "cold display terminal fixture");
        const auto baseline = GpuPaintCanonicalPageBaseline::from_receipt(receipt, painted_revision);
        require(baseline.valid(), "cold display terminal baseline");
        return baseline;
    };
    const auto original = baseline_for_archive(raw);
    publish_page_result(owner, original.receipt);
    const auto history_size = owner->history_size();
    const auto history_cursor = owner->history_cursor();
    require(!owner->rebound_cold_page_baseline(original).valid(),
        "resident Page acquired an uncommitted cold display tuple");

    GpuPaintCanonicalStoreColdHistoryReport cold_report;
    const auto preparation = owner->prepare_cold_history(cold_report);
    require(preparation && !owner->rebound_cold_page_baseline(original).valid(),
        "private cold preparation became display authority");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    ColdStatus cold_status;
    do {
        cold_status = owner->poll_cold_history(preparation, cold_report);
        require(std::chrono::steady_clock::now() < deadline, "cold display preparation timeout");
        if (cold_status == ColdStatus::Pending)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (cold_status == ColdStatus::Pending);
    require(cold_status == ColdStatus::Ready &&
        !owner->rebound_cold_page_baseline(original).valid() &&
        owner->current_page_baseline().archive == original.archive &&
        owner->history_size() == history_size && owner->history_cursor() == history_cursor,
        "ready cold graph changed display or history before publication");

    auto cleared_receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    const SurfacePaintRevision cleared_revision{1u, 1u, 3u, 2u};
    require(GpuPaintCanonicalPageReceipt::prepare_clear_all(cleared_revision,
        original.semantic_identity, *cleared_receipt) == GpuPaintTerminalPageCandidateStatus::Prepared,
        "cold display clear fixture");
    const auto retention = owner->preflight_page_publication(cleared_receipt,
        cleared_revision, cleared_receipt->page_semantic_identity(), preparation);
    GpuPaintCanonicalStorePublicationToken transaction;
    require(retention.valid && retention.predecessor_available && retention.predecessor_fits_budget &&
        owner->publish_terminal_page_transaction(cleared_receipt, cleared_revision,
            cleared_receipt->page_semantic_identity(), 8u, retention, transaction, report,
            preparation) == HistoryStatus::Published &&
        !owner->rebound_cold_page_baseline(original).valid() &&
        owner->commit_page_publication(transaction),
        "cold display lookup escaped the atomic publication gate");

    const auto cleared = owner->current_page_baseline();
    const auto rebound = owner->rebound_cold_page_baseline(original);
    require(rebound.valid() && rebound.receipt != original.receipt &&
        rebound.archive != original.archive && rebound.archive->has_deferred_blocks() &&
        rebound.archive->cold_origin.lock() == original.archive &&
        rebound.receipt->page_semantic_tree() == original.receipt->page_semantic_tree() &&
        rebound.canonical_source == original.canonical_source &&
        rebound.revision == original.revision && rebound.semantic_identity == original.semantic_identity &&
        rebound.root_count == original.root_count && rebound.default_state == original.default_state &&
        rebound.page_authority == original.page_authority &&
        cleared.receipt == cleared_receipt &&
        owner->history_size() == history_size + 1u && owner->history_cursor() == history_cursor + 1u,
        "committed cold display lookup lost the exact retained predecessor");

    auto wrong = original;
    ++wrong.revision.commit_revision;
    require(wrong.valid() && !owner->rebound_cold_page_baseline(wrong).valid(),
        "cold display lookup ignored a different logical revision");
    wrong = original;
    wrong.canonical_source = CanonicalPageSource::create_default(4u, SurfacePaintState::Unpainted)->canonical_source;
    require(!owner->rebound_cold_page_baseline(wrong).valid(), "cold display lookup ignored a different source");
    wrong = original;
    wrong.semantic_identity.visible_hash ^= 1u;
    require(!owner->rebound_cold_page_baseline(wrong).valid(), "cold display lookup ignored a semantic mismatch");
    wrong = original;
    wrong.receipt.reset();
    require(!owner->rebound_cold_page_baseline(wrong).valid(), "cold display lookup accepted a missing receipt");

    const auto copied_raw = std::make_shared<GpuPaintWorkingPageArchive>(*raw);
    const auto other_origin = baseline_for_archive(copied_raw);
    require(other_origin.semantic_identity == original.semantic_identity &&
        other_origin.receipt->page_semantic_tree() == original.receipt->page_semantic_tree() &&
        !owner->rebound_cold_page_baseline(other_origin).valid(),
        "equal Page hashes replaced the verified cold origin proof");
    const auto copied_tree_raw = std::make_shared<GpuPaintWorkingPageArchive>(*raw);
    copied_tree_raw->page_semantic_tree = std::make_shared<GpuPaintPageSemanticChunkTree>(*raw->page_semantic_tree);
    const auto other_tree = baseline_for_archive(copied_tree_raw);
    require(other_tree.semantic_identity == original.semantic_identity &&
        other_tree.receipt->page_semantic_tree() != original.receipt->page_semantic_tree() &&
        !owner->rebound_cold_page_baseline(other_tree).valid(),
        "equal Page hashes admitted an unrelated semantic tree");
    require(owner->current_page_baseline().receipt == cleared.receipt &&
        owner->current_page_baseline().semantic_identity == cleared.semantic_identity &&
        owner->history_size() == history_size + 1u && owner->history_cursor() == history_cursor + 1u &&
        original.receipt->valid() && original.semantic_identity == raw->page_semantic_tree->identity,
        "read-only display lookups mutated current paint, history or the original receipt");
    GpuPaintCanonicalStoreHistoryPreflight history;
    GpuPaintCanonicalPageBaseline undo_target;
    require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        history, undo_target, report) == HistoryStatus::HistoryPrepared &&
        undo_target.archive == rebound.archive && undo_target.semantic_identity == original.semantic_identity &&
        owner->history_cursor() == history_cursor + 1u &&
        owner->current_page_baseline().receipt == cleared.receipt,
        "cold display lookup changed the exact Undo predecessor or moved its cursor");
}

// Exercise the painter's actual move/render loop against a mixed Page, including contour ownership.
static void test_connected_hover_leaf_motion(GpuPaintMeshResources& resources,
    const std::shared_ptr<const TriangleMesh>& mesh, const std::shared_ptr<SurfacePaintFacetTopology>& topology,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner, GLuint program, GLuint publish_program, bool connected_case=false)
{
    const auto origin = owner->current_page_baseline();
    const auto slot = origin.archive->source_page_capacity + origin.archive->page_capacity();
    const std::array<uint32_t,4> colors{4u, 4u, 2u, connected_case?4u:3u};
    GpuPaintArchivePage page{};
    for (unsigned i = 0; i < colors.size(); ++i) {
        page[4*i] = colors[i]; page[4*i+1] = 1u; page[4*i+2] = UINT32_MAX;
    }
    page[16] = UINT32_MAX; page[17] = 1u; page[18] = 3u;
    auto mixed = GpuPaintWorkingPageArchive::prepare(origin.archive, origin.root_count, origin.archive->source_page_capacity,
        {{slot, {0u}, {{255u, 3u, slot, 1u}}, {page}}});
    auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(mixed && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
        mixed, {1u, 1u, origin.revision.commit_revision + 1u, 1u}, origin.root_count,
        SurfacePaintState::Unpainted, origin.revision.commit_revision, 1u,
        origin.semantic_identity, GpuPaintCanonicalPageAuthorityOperation::Brush, *receipt)
        == GpuPaintTerminalPageCandidateStatus::Prepared, "mixed hover fixture");
    publish_page_result(owner, receipt);
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(origin.root_count, false,
        kGpuPaintMemoryFallbackBudgetBytes, false, true);
    resources.paged_store_residency = stage_current_page(owner, program, publish_program, options);
    const auto& face = mesh->its.indices[0];
    const auto point = [&](float b, float c) -> Vec3f {
        return (1.f-b-c)*mesh->its.vertices[face[0]] + b*mesh->its.vertices[face[1]] + c*mesh->its.vertices[face[2]];
    };
    Camera camera;
    camera.set_viewport(0, 0, 64, 64);
    PageFill::PageFillSession hover;
    float angle = 2.f;
    const auto draw = [&] {
        hover.render(0, &resources, mesh, topology, Transform3d::Identity(), Vec4f::Zero(), angle,
            0., true, camera);
        const auto obs = hover.observation();
        require(obs.status != PageFill::HoverStatus::Rejected, obs.error.data());
        return obs;
    };
    const auto await_draw = [&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        for (;;) {
            const auto obs = draw();
            if (obs.status == PageFill::HoverStatus::Ready) return obs;
            require(hover.pending() && std::chrono::steady_clock::now() < deadline, "hover never drew a contour");
            std::this_thread::yield();
        }
    };
    struct Evidence final : PageFill::DrawObserver {
        uint32_t buffer = 0, material = 0;
        std::array<uint32_t,4> seed{};
        Vec3f hit = Vec3f::Zero();
        bool cancelled = false;
        bool before_draw(const PageFill::DrawView& view) noexcept override {
            buffer = view.contour_buffer; material = view.material; seed = view.seed; hit = view.hit;
            return false;
        }
        void after_draw(const PageFill::DrawView&) noexcept override {}
        void cancel() noexcept override { cancelled = true; }
    };
    const auto inspect = [&] {
        auto evidence = std::make_shared<Evidence>();
        require(hover.observe_draw(hover.observation().request, evidence), "observe current hover");
        draw();
        return evidence;
    };
    const Vec3f start = point(.1f,.1f);
    hover.move(0, 0u, start);
    const auto submitted = draw();
    for (int i = 1; i <= 7; ++i) {
        hover.move(0, 0u, point(.1f + .005f*i, .1f));
        draw();
    }
    const auto ready = await_draw();
    // Three selected children leave a quadrilateral. Selection may already
    // union its two collinear child edges; either worker path must draw the
    // same four edges and retain the same selected members/request.
    require(ready.request == submitted.request && ready.selected == (connected_case?3u:1u) &&
        ready.raw_edges >= ready.edges && ready.raw_edges <= (connected_case?5u:3u) &&
        ready.edges == (connected_case?4u:3u),
        "same-leaf motion replaced the request or selected the wrong contour");
    const auto a = inspect();
    const auto old_buffer = a->buffer;
    require(old_buffer && a->seed == std::array<uint32_t,4>{0u,0u,0u,1u} && a->material == 4u && a->hit == start,
        "first mixed-leaf draw lost its submitted seed");
    hover.move(0, 0u, point(.2f,.08f));
    require(hover.pending(), "ready hover motion did not schedule the validation frame");
    const auto reused = draw();
    require(reused.request == ready.request && reused.draws > ready.draws && reused.cache_queries == ready.cache_queries &&
        a->buffer == old_buffer && !a->cancelled && a->hit == start, "ready hover did not reuse its contour");

    if(connected_case) {
        const auto other_point=point(.8f,.1f);
        hover.move(0,0u,other_point);
        const auto same_component=draw();
        require(same_component.status==PageFill::HoverStatus::Ready && same_component.request==ready.request &&
            same_component.cache_queries==ready.cache_queries && same_component.completed_selection_reuses>0u &&
            a->buffer==old_buffer && !a->cancelled && same_component.draws>reused.draws,
            "same-component other leaf replaced or retired the exact contour");
        auto click=std::make_shared<GpuPaintQueuedStroke>();
        click->id=91u;click->sealed=true;click->operation=GpuPaintOperationKind::Fill;click->target=2u;
        click->mesh_idx=0;click->mesh_revision=resources.mesh_revision;click->fill_angle=angle;
        GpuPaintStrokeBrushSample sample;sample.facet_hint=0;sample.p0=sample.p1=other_point;click->samples.push_back(sample);
        hover.prepare_fill(click);hover.cancel();
        std::shared_ptr<GpuPaintRegionEdit> cells;PageFill::FillStatus status;
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        do {
            status=hover.resolve_fill(click,resources,mesh,topology,cells);
            require(status!=PageFill::FillStatus::Rejected && std::chrono::steady_clock::now()<deadline,
                "click after completed selection motion rejected");
            if(status==PageFill::FillStatus::Pending)std::this_thread::yield();
        }while(status==PageFill::FillStatus::Pending);
        require(status==PageFill::FillStatus::Ready && cells && cells->cell_count()==3u &&
            hover.observation().fill_reused==1u && hover.observation().fill_queries==0u,
            "click after other-leaf hover lost the exact member handoff");
        for(size_t i=0;i<cells->cell_count();++i) {
            const auto cell=cells->cell_at(i);
            require(cell.key.facet_id==0u && cell.key.level==1u && cell.key.child_path!=2u && cell.target==2u,
                "completed hover handoff changed an unselected leaf");
        }
        std::cout<<"CompletedHover same_facet_other_leaf=passed retained_buffer=1 click_reused=1 lookup_us="
            <<same_component.last_reuse_lookup_us<<'\n';
        cells.reset();hover.release();
        require(resources.paged_store_residency->release(),"completed hover cleanup");
        return;
    }

    // The other corner has the same material but only touches this corner at one vertex.
    hover.move(0, 0u, point(.8f,.1f));
    const auto crossing = draw();
    require(crossing.request > ready.request && crossing.draws == reused.draws && a->cancelled,
        "a disconnected same-color leaf displayed the previous contour");
    await_draw();
    const auto b = inspect();
    require(b->seed == std::array<uint32_t,4>{0u,1u,0u,1u} && b->material == 4u, "wrong same-color sibling selected");
    hover.move(0, 0u, point(.1f,.8f));
    await_draw();
    const auto c = inspect();
    require(c->seed == std::array<uint32_t,4>{0u,2u,0u,1u} && c->material == 2u, "wrong leaf across color boundary");
    const auto previous = hover.observation();
    angle = 33.f;
    const auto changed = await_draw();
    require(changed.request > previous.request && changed.parameter_generation > previous.parameter_generation,
        "changed fill predicate reused an old request");
    hover.release();
    require(resources.paged_store_residency->release(), "mixed hover residency cleanup");
}

// Exercise the ordinary, unarmed production entry with no paint/Store receipt.
static void test_region_fill_schedule(GLuint program,GLuint publish_program)
{
    constexpr uint32_t facets=64u;
    auto owner=std::make_shared<GpuPaintCanonicalStoreOwner>();
    auto archive=CanonicalPageSource::create_default(facets,SurfacePaintState::Unpainted);
    const auto base=GpuPaintCanonicalPageBaseline::from_implicit_default(archive,{1u,1u,0u,0u});
    GpuPaintCanonicalStoreShadowReport seeded;
    require(owner->seed_page_baseline(base,8u,seeded)==GpuPaintCanonicalStoreShadowStatus::Seeded,"region schedule seed");
    auto options=gpu_paint_persistent_hierarchy_working_options_for_source(facets,true,kGpuPaintMemoryFallbackBudgetBytes,true,true,false);
    gpu_paint_configure_region_slices(options);
    auto source=stage_current_page(owner,program,publish_program,options);
    GpuPaintRegionEdit edit;edit.base_revision=base.revision;
    for(uint32_t root=0;root<facets;++root)for(uint32_t path=0;path<1024u;++path)
        if(path%4u!=1u)edit.cells.push_back({{root,5u,path},3u});
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
    require(gpu_paint_build_region_segments(edit,facets,segments),"region schedule spans");
    GpuPaintPersistentHierarchyWorkingWire wire;GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    for(const auto& segment:segments)require(gpu_paint_append_persistent_hierarchy_working_wire(segment,2u,facets,
        wire,append,wire_report)==GpuPaintPersistentHierarchyWorkingStatus::Success,"region schedule wire");
    uint64_t reference_dispatches=0;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> previous;
    for(unsigned pass=0;pass<2u;++pass) {
        auto policy=options;
        if(!pass){policy.max_single_root_segments_per_slice=4096u;policy.max_single_root_segments_per_catch_up_slice=8192u;}
        Fixture fixture(facets);auto& runtime=fixture.runtime;
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        const auto begin=[&]{return gpu_paint_persistent_hierarchy_working_begin_from_paged_store(runtime,source,
            base.semantic_identity,base.compatibility_identity,base.compatibility_identity_available,1u,1u,0u,77u,policy,program,report);};
        auto begun=begin();while(begun==Status::Pending){require(std::chrono::steady_clock::now()<deadline,"region schedule begin deadline");std::this_thread::yield();begun=begin();}
        require(begun==Status::Success,"region schedule begin");
        for(;;) {
            require(std::chrono::steady_clock::now()<deadline,"region schedule execution deadline");
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime,report),"region schedule poll");
            if(runtime.ready.publication_verified && !runtime.ready.continuation_pending && !runtime.candidate.dispatch_pending &&
               runtime.ready.applied_segment_count==wire.segments.size() && runtime.ready.update_serial==1u)break;
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime,wire,program,1u,policy,report),"region schedule dispatch");
            glFlush();std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const auto dispatches=runtime.completion_receipt_serial;
        const auto receipt=seal_page_result(runtime,wire,program,policy,owner,GpuPaintCanonicalPageAuthorityOperation::RegionCells);
        if(!pass)reference_dispatches=dispatches;
        else {
            require(dispatches<reference_dispatches,"Page region scheduling still pays the old dispatch count");
            require(receipt->page_semantic_identity()==previous->page_semantic_identity(),"region scheduling changed Page semantics");
            SurfacePaintSparseStructuralStore result;
            require(receipt->materialize_store(100000u,result),"region schedule materialization");
            for(uint32_t root=0;root<facets;++root)for(uint32_t path=0;path<1024u;++path) {
                SurfacePaintState actual;
                require(result.hierarchy().resolve_visible_state({root,5u,path},actual) && uint32_t(actual)==(path%4u==1u?0u:3u),
                    "region schedule lost a selected cell or changed its unselected sibling");
            }
            publish_page_result(owner,receipt);
            require(owner->history_size()==1u,"region schedule must publish one history entry");
            std::cout<<"RegionSchedule selected="<<edit.cells.size()<<" old_dispatches="<<reference_dispatches
                <<" new_dispatches="<<dispatches<<" exact_selected_and_unselected=65536\n";
        }
        previous=receipt;
    }
    require(source->release(),"region schedule release");
}

static void test_implicit_default_page_fill(GLuint program, GLuint publish_program, bool large_graph = false, bool upload_timeout = false)
{
    if (!large_graph) page_contour_buffers_replay::run();
    auto mesh = std::make_shared<const TriangleMesh>([&] {
        if (!large_graph) return make_cube(2., 2., 2.);
        // 393216 connected leaves and >1M contacts exceed both old graph dimensions.
        indexed_triangle_set grid;
        const int columns = upload_timeout ? 3 : 512, rows = upload_timeout ? 300000 : 384;
        for (int y = 0; y <= rows; ++y)
            for (int x = 0; x <= columns; ++x) grid.vertices.emplace_back(float(x), float(y), upload_timeout && (x==0 || x==3) ? 1.f : 0.f);
        for (int y = 0; y < rows; ++y) for (int x = 0; x < columns; ++x) {
            const int a = y*(columns+1)+x, b = a+1, c = a+columns+1, d = c+1;
            grid.indices.emplace_back(a,b,c); grid.indices.emplace_back(b,d,c);
        }
        return TriangleMesh(std::move(grid));
    }());
    auto topology = std::make_shared<SurfacePaintFacetTopology>();
    PaintTopologyBuildReport topology_report;
    require(surface_paint_build_facet_topology(mesh->its, *topology, topology_report) == PaintTopologyBuildResult::Success,
        "implicit Fill topology");
    const uint32_t facets = uint32_t(mesh->facets_count());
    auto owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
    auto archive = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
    const auto baseline = GpuPaintCanonicalPageBaseline::from_implicit_default(archive, {1u, 1u, 0u, 0u});
    GpuPaintCanonicalStoreShadowReport seeded;
    require(baseline.valid() && !baseline.receipt &&
        owner->seed_page_baseline(baseline, 8u, seeded) == GpuPaintCanonicalStoreShadowStatus::Seeded,
        "implicit Fill must use an authenticated receipt-free Page");
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(facets, false,
        kGpuPaintMemoryFallbackBudgetBytes, false, true);
    auto residency = stage_current_page(owner, program, publish_program, options);
    struct Buffers {
        GLuint names[2]{};
        ~Buffers() { glDeleteBuffers(2, names); }
    } buffers;
    glGenBuffers(2, buffers.names);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffers.names[0]);
    glBufferData(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(mesh->its.vertices.size()*sizeof(Vec3f)), mesh->its.vertices.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffers.names[1]);
    glBufferData(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(mesh->its.indices.size()*sizeof(stl_triangle_vertex_indices)), mesh->its.indices.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    require(glGetError() == GL_NO_ERROR, "implicit Fill mesh buffers");
    GpuPaintMeshResources resources;
    resources.paged_store_residency = residency;
    resources.source_position_buffer = buffers.names[0]; resources.source_facet_index_buffer = buffers.names[1];
    resources.source_facet_count = facets; resources.mesh_revision = 1u;
    require(PageFill::PageFillSession::supported(&resources), "implicit default Page fell back to full CPU selector");
    if(!large_graph) {
        PageFill::PageFillSession invalid;
        std::shared_ptr<GpuPaintRegionEdit> untouched;
        require(invalid.resolve_fill({},resources,mesh,topology,untouched)==PageFill::FillStatus::Rejected && !untouched &&
            owner->current_page_baseline().archive==archive && owner->history_size()==0u,
            "null click diagnostic must reject without touching paint");
    }
    if (upload_timeout) {
        const auto host_before=surface_paint_host_memory().stats().used_bytes;
        PageFill::PageFillSession hover;Camera camera;camera.set_viewport(0,0,64,64);
        const auto began=std::chrono::steady_clock::now();
        const auto draw=[&]{hover.render(0,&resources,mesh,topology,Transform3d::Identity(),
            Vec4f::Zero(),30.f,0.,true,camera);};
        hover.move(0,2u,Vec3f(1.25f,.25f,0.f));
        for (;;) {
            draw();const auto observed=hover.observation();
            require(observed.status!=PageFill::HoverStatus::Rejected,observed.error.data());
            require(observed.status!=PageFill::HoverStatus::Ready,"long folded contour did not span upload continuations");
            if(observed.selection_ready && observed.contour_chunks==1u)break;
            require(std::chrono::steady_clock::now()-began<std::chrono::seconds(29),"long contour selection timeout");
            std::this_thread::yield();
        }
        const auto partial=hover.observation();
        require(partial.contour_bytes==(16ull<<20) && partial.contour_data_bytes>(16ull<<20),
                "partial upload exceeded its per-frame cap or exposed incomplete Ready state");
        // Let the real request deadline expire between two actual upload frames.
        while(std::chrono::steady_clock::now()-began<std::chrono::milliseconds(30100))
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        draw();const auto expired=hover.observation();
        require(expired.status==PageFill::HoverStatus::Rejected && expired.selection_ready && expired.selected==partial.selected,
                "upload deadline discarded a completed exact selection");
        auto click=std::make_shared<GpuPaintQueuedStroke>();click->id=90u;click->sealed=true;
        click->operation=GpuPaintOperationKind::Fill;click->target=2u;click->mesh_idx=0;click->mesh_revision=resources.mesh_revision;
        click->fill_angle=30.f;
        GpuPaintStrokeBrushSample sample;sample.facet_hint=2;sample.p0=Vec3f(1.25f,.25f,0.f);click->samples.push_back(sample);
        hover.prepare_fill(click);std::shared_ptr<GpuPaintRegionEdit> cells;
        require(hover.observation().status==PageFill::HoverStatus::Rejected && hover.observation().selection_ready,
                "timeout recovery regression lost the rejected completed lease before cursor motion");
        // A retained exact selection must not trap subsequent cursor movement
        // in Rejected after its GL contour was retired by the real deadline.
        hover.move(0,8u,Vec3f(1.25f,1.25f,0.f));draw();
        require(hover.observation().request>expired.request &&
                hover.observation().status!=PageFill::HoverStatus::Rejected,
                "display timeout trapped a fresh member in the rejected hover request");
        const auto recovery_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        while(hover.observation().status!=PageFill::HoverStatus::Ready) {
            draw();require(hover.observation().status!=PageFill::HoverStatus::Rejected,hover.observation().error.data());
            require(std::chrono::steady_clock::now()<recovery_deadline,"fresh-member display recovery stalled");
            std::this_thread::yield();
        }
        require(hover.observation().selected==partial.selected && hover.observation().contour_chunks>1u,
                "recovered hover lost members or its complete contour");
        std::cout<<"ContourUploadDeadlineRecovery fresh_request=1 selected="<<partial.selected<<'\n';
        auto status=PageFill::FillStatus::Pending;const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        while(status==PageFill::FillStatus::Pending) {
            status=hover.resolve_fill(click,resources,mesh,topology,cells);
            require(std::chrono::steady_clock::now()<until,"upload timeout handoff stalled");std::this_thread::yield();
        }
        require(status==PageFill::FillStatus::Ready && cells && cells->cell_count()==partial.selected &&
                hover.observation().fill_reused==1u && hover.observation().fill_queries==0u,
                "upload deadline recomputed or changed completed members");
        std::cout<<"ContourUploadDeadline bytes="<<partial.contour_data_bytes<<" partial_bytes="<<partial.contour_bytes
                 <<" selected="<<partial.selected<<" handoff_reused=1\n";
        hover.release();cells.reset();
        require(surface_paint_host_memory().stats().used_bytes==host_before,"timeout contour retained Host ownership");
        require(residency->release() && glGetError()==GL_NO_ERROR,"timeout contour resource cleanup");
        return;
    }
    if (large_graph) {
        // This fixture verifies the expanded fallback graph and its retained
        // cache. The default direct Page path intentionally avoids that graph.
        // Other hover fixtures above continue to exercise the default route.
        struct DirectRouteOverride {
            const char* name = "CREALITY_PAINT_DIRECT_PAGE_PREVIEW";
            bool present = std::getenv(name) != nullptr;
            std::string saved = present ? std::getenv(name) : "";
            int set(const char* value) const {
#ifdef _WIN32
                return _putenv_s(name, value ? value : "");
#else
                return value ? setenv(name, value, 1) : unsetenv(name);
#endif
            }
            ~DirectRouteOverride() { set(present ? saved.c_str() : nullptr); }
        } direct_route;
        require(direct_route.set("0") == 0, "select the expanded graph path for its cache regression");
        const auto host_before = surface_paint_host_memory().stats().used_bytes;
        PageFill::PageFillSession hover;
        Camera camera; camera.set_viewport(0,0,64,64);
        const auto await_draw = [&] {
            const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(30);
            for (;;) {
                hover.render(0,&resources,mesh,topology,Transform3d::Identity(),
                    Vec4f(1.f,0.f,0.f,-256.f),30.f,.5,true,camera);
                const auto observed = hover.observation();
                require(observed.status!=PageFill::HoverStatus::Rejected,observed.error.data());
                if (observed.status==PageFill::HoverStatus::Ready && observed.draws) return observed;
                require(std::chrono::steady_clock::now()<deadline,"large graph hover timed out");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        };
        hover.move(0,0u,Vec3f(.25f,.25f,0.f));
        const auto cold = await_draw();
        require(cold.selected==196608u && cold.edges==384u && cold.contour_bytes>0u &&
            cold.cache_bytes>(32ull<<20) && cold.cache_bytes<=(256ull<<20) &&
            cold.host_peak_bytes<=(512ull<<20),"large production hover failed to retain the expanded graph");
        struct BufferEvidence final:PageFill::DrawObserver {
            GLuint buffer=0;bool cancelled=false,identity_consistent=true;
            bool before_draw(const PageFill::DrawView& view)noexcept override {
                buffer=view.contour_buffer;
                identity_consistent=identity_consistent && view.observation.facet==view.seed[0] &&
                    view.seed[0]==view.physical_seed[0];
                return false;
            }
            void after_draw(const PageFill::DrawView&)noexcept override{}
            void cancel()noexcept override{cancelled=true;}
        };
        auto evidence=std::make_shared<BufferEvidence>();
        require(hover.observe_draw(cold.request,evidence),"observe completed large selection");
        await_draw();const auto buffer=evidence->buffer;
        const auto warm_began=std::chrono::steady_clock::now();
        hover.move(0,2u,Vec3f(1.25f,.25f,0.f));
        const auto warm = await_draw();
        const auto warm_ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-warm_began).count();
        require(warm.request==cold.request && warm.cache_builds==cold.cache_builds &&
            warm.cache_queries==cold.cache_queries && warm.selected==cold.selected && warm.edges==cold.edges &&
            warm.page_reads==cold.page_reads,
            "completed same-component hover launched another selection query");
        require(buffer!=0u && evidence->buffer==buffer && !evidence->cancelled && warm.completed_selection_reuses>0u,
            "completed cross-facet reuse changed the contour buffer");
        require(evidence->identity_consistent,"cross-facet reuse changed the submitted draw identity");
        hover.move(0,512u,Vec3f(256.25f,.25f,0.f));
        const auto clipped_seed=await_draw();
        require(clipped_seed.request>warm.request && clipped_seed.selected==cold.selected+1u,
            "clipped-out seed exception missing from reference selection");
        hover.move(0,2u,Vec3f(1.25f,.25f,0.f));
        const auto inside=await_draw();
        require(inside.request>clipped_seed.request && inside.cache_queries>clipped_seed.cache_queries &&
            inside.selected==cold.selected && inside.edges==cold.edges,
            "completed reuse kept the clipped-out original seed after moving inside");
        require(owner->current_page_baseline().archive==archive && owner->history_size()==0u,
            "large hover changed paint authority");
        std::cout << "LargeHoverCache nodes=393216 cache_bytes=" << warm.cache_bytes
            << " host_peak=" << warm.host_peak_bytes << " cold_ms=" << cold.selection_ms
            << " warm_ms=" << warm_ms << " lookup_us=" << warm.last_reuse_lookup_us
            << " new_queries=" << (warm.cache_queries-cold.cache_queries) << '\n';
        hover.release();
        require(surface_paint_host_memory().stats().used_bytes==host_before,
            "large hover retained Host allocations after release");
        require(residency->release() && glGetError()==GL_NO_ERROR,"large hover resource cleanup");
        return;
    }
    auto stroke = std::make_shared<GpuPaintQueuedStroke>();
    stroke->id = 1u; stroke->sealed = true; stroke->operation = GpuPaintOperationKind::Fill; stroke->target = 2u;
    GpuPaintStrokeBrushSample sample;
    sample.facet_hint = 0;
    const auto& face = mesh->its.indices[0];
    sample.p0 = (mesh->its.vertices[face[0]] + mesh->its.vertices[face[1]] + mesh->its.vertices[face[2]]) / 3.f;
    stroke->samples.push_back(sample);
    PageFill::PageFillSession session;
    stroke->mesh_idx=0;stroke->mesh_revision=resources.mesh_revision;stroke->fill_angle=-1.f;
    Camera click_camera;click_camera.set_viewport(0,0,64,64);
    session.move(0,0u,sample.p0);
    const auto hover_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
    while(session.observation().status!=PageFill::HoverStatus::Ready) {
        session.render(0,&resources,mesh,topology,Transform3d::Identity(),Vec4f::Zero(),-1.f,0.,true,click_camera);
        require(session.observation().status!=PageFill::HoverStatus::Rejected,session.observation().error.data());
        require(std::chrono::steady_clock::now()<hover_deadline,"click handoff hover deadline");
        std::this_thread::yield();
    }
    // Same sequence as accepted painter input and the queue preparation cancel.
    session.prepare_fill(stroke);session.cancel();session.cancel();
    std::shared_ptr<GpuPaintRegionEdit> region;
    auto status = session.resolve_fill(stroke, resources, mesh, topology, region);
    require(status == PageFill::FillStatus::Pending, "implicit Fill did not enter production async selection");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (status == PageFill::FillStatus::Pending && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
        status = session.resolve_fill(stroke, resources, mesh, topology, region);
    }
    require(status == PageFill::FillStatus::Ready && region && region->base_revision == baseline.revision && region->cell_count() == facets,
        "implicit Fill did not return the complete connected cube");
    for (uint32_t i = 0u; i < facets; ++i)
        require(region->cell_at(i).key.facet_id == i && region->cell_at(i).key.level == 0u &&
            region->cell_at(i).key.child_path == 0u && region->cell_at(i).target == 2u, "implicit Fill exact root keys");
    const auto handoff=session.observation();
    require(handoff.fill_reused==1u && handoff.fill_queries==0u && handoff.fill_page_reads==0u &&
        handoff.fill_handoff_bytes>0u && handoff.fill_host_peak_bytes<=(128ull<<20),
        "ready hover was recomputed or retained foreign graph memory on click");
    // A production draw/upload failure must not discard a completed exact query.
    if (!large_graph) {
        PageFill::PageFillSession failed_display;
        auto click=std::make_shared<GpuPaintQueuedStroke>(*stroke);
        click->id=9u;click->fill_angle=30.f;
        failed_display.move(0,0u,sample.p0);
        const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        while(failed_display.observation().status!=PageFill::HoverStatus::Rejected) {
            // A driver error at the real GL inventory seam, consumed by upload.
            glEnable(GLenum(0xffffffffu));
            failed_display.render(0,&resources,mesh,topology,Transform3d::Identity(),Vec4f::Zero(),30.f,0.,true,click_camera);
            (void)glGetError();
            require(std::chrono::steady_clock::now()<until,"display failure fixture timed out");
            std::this_thread::yield();
        }
        require(std::string(failed_display.observation().error.data())=="hover memory inventory unavailable",
                "fixture did not reach production contour admission");
        const auto failed=failed_display.observation();
        require(failed.selection_ready && failed.selected==2u && failed.edges>0u,
                "display rejection lost exact selection readiness");
        const auto& face=mesh->its.indices[0];
        const Vec3f nearby=.98f*sample.p0+.02f*mesh->its.vertices[face[0]];
        failed_display.move(0,0u,nearby);
        require(failed_display.pending(),"rejected display did not validate the latest same-leaf hit");
        failed_display.render(0,&resources,mesh,topology,Transform3d::Identity(),Vec4f::Zero(),30.f,0.,true,click_camera);
        require(failed_display.observation().request==failed.request && failed_display.observation().selection_ready &&
                !failed_display.pending(),"same-leaf motion discarded the retained selection or retried failed display");
        failed_display.prepare_fill(click);failed_display.cancel();
        std::shared_ptr<GpuPaintRegionEdit> reused;
        auto state=PageFill::FillStatus::Pending;
        while(state==PageFill::FillStatus::Pending) {
            state=failed_display.resolve_fill(click,resources,mesh,topology,reused);
            require(std::chrono::steady_clock::now()<until,"display failure handoff timed out");
            std::this_thread::yield();
        }
        require(state==PageFill::FillStatus::Ready && reused && reused->cell_count()==2u &&
            failed_display.observation().fill_reused==1u && failed_display.observation().fill_queries==0u,
            "contour display failure discarded completed members and recomputed click");
        failed_display.release();
    }
    // The actual failed draw must schedule and retire its allocated GPU blocks.
    {
        PageFill::PageFillSession broken;
        auto click=std::make_shared<GpuPaintQueuedStroke>(*stroke);click->id=19u;click->fill_angle=30.f;
        const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        const auto draw=[&]{broken.render(0,&resources,mesh,topology,Transform3d::Identity(),Vec4f::Zero(),30.f,0.,true,click_camera);};
        broken.move(0,0u,sample.p0);
        while(broken.observation().status!=PageFill::HoverStatus::Ready) {
            draw();require(broken.observation().status!=PageFill::HoverStatus::Rejected,broken.observation().error.data());
            require(std::chrono::steady_clock::now()<until,"draw rejection fixture timeout");std::this_thread::yield();
        }
        struct BadDraw final:PageFill::DrawObserver {
            bool before_draw(const PageFill::DrawView&) noexcept override {glEnable(GLenum(0xffffffffu));return false;}
            void after_draw(const PageFill::DrawView&) noexcept override {}
            void cancel() noexcept override {}
        };
        require(broken.observe_draw(broken.observation().request,std::make_shared<BadDraw>()),"attach failing draw fixture");
        draw();
        const auto rejected=broken.observation();
        require(rejected.status==PageFill::HoverStatus::Rejected && rejected.selection_ready && rejected.contour_bytes>0u,
                "fixture did not reject an allocated production contour");
        require(broken.pending(),"rejected display stopped scheduling GPU retirement");
        glFinish();
        while(broken.pending()) {draw();require(std::chrono::steady_clock::now()<until,"failed contour retirement stalled");}
        require(broken.observation().contour_bytes==0u && broken.observation().selection_ready &&
                broken.observation().request==rejected.request,"retirement lost members or retained contour GPU data");
        broken.prepare_fill(click);broken.cancel();std::shared_ptr<GpuPaintRegionEdit> selected;
        auto state=PageFill::FillStatus::Pending;
        while(state==PageFill::FillStatus::Pending) {
            state=broken.resolve_fill(click,resources,mesh,topology,selected);
            require(std::chrono::steady_clock::now()<until,"retired display handoff timeout");std::this_thread::yield();
        }
        require(state==PageFill::FillStatus::Ready && selected->cell_count()==2u && broken.observation().fill_reused==1u,
                "retired display recomputed/lost click selection");
        broken.release();
    }
    // A captured member packet is only a candidate until every sealed sample
    // and the source/parameters are checked again. Exercise actual async jobs.
    for(unsigned mismatch=0;mismatch<6u;++mismatch) {
        session.cancel_fill();region.reset();
        stroke=std::make_shared<GpuPaintQueuedStroke>();stroke->id=10u+mismatch;
        stroke->sealed=true;stroke->operation=GpuPaintOperationKind::Fill;stroke->target=2u;
        stroke->mesh_idx=0;stroke->mesh_revision=resources.mesh_revision;stroke->fill_angle=-1.f;
        stroke->samples.push_back(sample);
        session.move(0,0u,sample.p0);
        const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        while(session.observation().status!=PageFill::HoverStatus::Ready) {
            session.render(0,&resources,mesh,topology,Transform3d::Identity(),Vec4f::Zero(),-1.f,0.,true,click_camera);
            require(session.observation().status!=PageFill::HoverStatus::Rejected,session.observation().error.data());
            require(std::chrono::steady_clock::now()<until,"handoff mismatch hover timeout");std::this_thread::yield();
        }
        session.prepare_fill(stroke);session.cancel();
        if(mismatch==0u)stroke->fill_angle=30.f;
        if(mismatch==1u)stroke->transform.translation().x()=1.;
        if(mismatch==2u) {
            auto another=sample;another.facet_hint=6;
            const auto& f=mesh->its.indices[6];
            another.p0=(mesh->its.vertices[f[0]]+mesh->its.vertices[f[1]]+mesh->its.vertices[f[2]])/3.f;
            stroke->samples.push_back(another); // Later drag leaves the captured canonical leaf.
        }
        if(mismatch==3u)stroke->clipping=TriangleSelector::ClippingPlane({1.f,0.f,0.f,1.f});
        if(mismatch==4u)stroke=std::make_shared<GpuPaintQueuedStroke>(*stroke); // Another queue owner.
        if(mismatch==5u) {
            GpuPaintCanonicalPageHistorySnapshot snapshot;
            require(owner->capture_page_history_snapshot(owner->current(),snapshot)==GpuPaintCanonicalStoreShadowStatus::HistoryPrepared,
                "history-only invalidation snapshot");
            const auto old=owner->current_page_baseline();
            owner->set_retained_budget(kGpuPaintCanonicalStoreShadowRetainedBudgetBytes+1u);
            const auto current=owner->current_page_baseline();
            require(!owner->page_history_snapshot_is_current(snapshot) && current.revision==old.revision &&
                current.archive==old.archive && current.receipt==old.receipt,
                "history-only invalidation must preserve the geometry/paint tuple");
        }
        auto complete=[&] {
            auto status=PageFill::FillStatus::Pending;
            while(status==PageFill::FillStatus::Pending) {
                require(std::chrono::steady_clock::now()<until,"handoff mismatch click timeout");
                status=session.resolve_fill(stroke,resources,mesh,topology,region);std::this_thread::yield();
            }
            require(status==PageFill::FillStatus::Ready,session.observation().error.data());
        };
        complete();
        require(session.observation().fill_reused==0u && session.observation().fill_queries>0u,
            "incompatible frozen click reused hover members");
        const auto expected=region;session.cancel_fill();region.reset();complete();
        require(region->cell_count()==expected->cell_count(),"mismatch fallback count differs from cold query");
        for(size_t i=0;i<region->cell_count();++i)require(region->cell_at(i).key==expected->cell_at(i).key &&
            region->cell_at(i).target==expected->cell_at(i).target,"mismatch fallback changed exact cells");
    }
    session.cancel_fill(); region.reset();
    require(session.resolve_fill(stroke, resources, mesh, topology, region) == PageFill::FillStatus::Pending,
        "implicit Fill stale-source setup");
    ++resources.mesh_revision;
    require(session.resolve_fill(stroke, resources, mesh, topology, region) == PageFill::FillStatus::Rejected && !region &&
        owner->history_size() == 0u && owner->current_page_baseline().archive == archive && !owner->current_page_baseline().receipt,
        "implicit Fill version change must reject without changing original paint/history");
    session.release();
    require(session.poll_contour_retirement() == PageFill::ContourRetirement::Ready && session.observation().contour_bytes == 0u,
        "implicit Fill cleanup retained GPU contour ownership");
    require(residency->release() && glGetError() == GL_NO_ERROR, "implicit Fill resource cleanup");
    resources.mesh_revision = 1u;
    test_connected_hover_leaf_motion(resources, mesh, topology, owner, program, publish_program);
    test_connected_hover_leaf_motion(resources, mesh, topology, owner, program, publish_program, true);
    test_implicit_default_page_fill(program, publish_program, true, true);
    test_implicit_default_page_fill(program, publish_program, true);
}

static void test_clear_all_page_history(GLuint program, GLuint publish_program)
{
    using HistoryStatus = GpuPaintCanonicalStoreShadowStatus;
    using Direction = GpuPaintCanonicalStoreHistoryDirection;
    auto owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
    auto archive = CanonicalPageSource::create_default(4u, SurfacePaintState::Inherited);
    const auto original = GpuPaintCanonicalPageBaseline::from_implicit_default(archive, {1u, 1u, 0u, 0u});
    GpuPaintCanonicalStoreShadowReport report;
    require(owner->seed_page_baseline(original, 8u, report) == HistoryStatus::Seeded, "clear history seed");
    auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    const SurfacePaintRevision target{1u, 1u, 1u, 1u};
    require(GpuPaintCanonicalPageReceipt::prepare_clear_all(target, original.semantic_identity, *receipt) ==
        GpuPaintTerminalPageCandidateStatus::Prepared, "clear history receipt");
    auto retention = owner->preflight_page_publication(receipt, target, receipt->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken transaction;
    require(owner->publish_terminal_page_transaction(receipt, target, receipt->page_semantic_identity(),
        8u, retention, transaction, report) == HistoryStatus::Published &&
        owner->abort_page_publication(transaction, report) && owner->current_page_baseline().archive == archive &&
        owner->history_size() == 0u, "aborted clear changed predecessor/history");
    publish_page_result(owner, receipt);
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(4u, false,
        kGpuPaintMemoryFallbackBudgetBytes, false, true);
    const auto cleared = stage_current_page(owner, program, publish_program, options);
    require(cleared->page_baseline().default_state == SurfacePaintState::Unpainted &&
        page_snapshot(receipt).nodes.empty(), "clear GPU residency/CPU consumer mismatch");
    GpuPaintCanonicalStoreHistoryPreflight history;
    GpuPaintCanonicalPageBaseline restored;
    require(owner->prepare_page_history_transition(Direction::Undo, history, restored, report) ==
        HistoryStatus::HistoryPrepared && restored.archive == archive &&
        restored.default_state == SurfacePaintState::Inherited &&
        owner->commit_history_transition(history, report) == HistoryStatus::HistorySwitched,
        "Undo must restore the Inherited baseline");
    require(owner->prepare_page_history_transition(Direction::Redo, history, restored, report) ==
        HistoryStatus::HistoryPrepared && restored.receipt == receipt &&
        owner->commit_history_transition(history, report) == HistoryStatus::HistorySwitched,
        "Redo must restore the empty receipt");
    const auto wrong_origin = CanonicalPageSource::create_default(4u, static_cast<SurfacePaintState>(2u));
    auto stale = std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_clear_all({1u, 1u, 2u, 2u},
        wrong_origin->page_semantic_tree->identity, *stale) == GpuPaintTerminalPageCandidateStatus::Prepared,
        "stale predecessor fixture");
    const auto invalid = owner->preflight_page_publication(stale, stale->revision(), stale->page_semantic_identity());
    require(!invalid.predecessor_available && owner->current_page_baseline().receipt == receipt,
        "clear must reject another value with the same predecessor revision");
}


static void test_unindexed_page_reject_preserves_input(GLuint program, GLuint publish_program)
{
    Fixture fixture(1u);
    auto& runtime = fixture.runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        1u, false, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    options.use_history_index = options.use_incremental_history_index = false;
    options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 2u;
    options.max_single_root_segments_per_slice = options.max_single_root_segments_per_catch_up_slice = 2u;
    options.frontier_capacity = 1024u;
    options.cow_override_page_minimum_capacity = 65'536u;
    options.cow_override_page_initial_capacity = 262'144u;
    options.cow_override_page_max_capacity = 1'048'576u;
    auto source = default_page_source(program, publish_program, 1u, 0u, options);
    auto owner = source->canonical_store_owner();
    const auto original = owner->current_page_baseline();
    begin_page_runtime(runtime, source, 19u, options, program, report);
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    for (uint32_t i = 0u; i < 2u; ++i) {
        GpuPaintPersistentHierarchyWorkingSegment segment;
        auto& fp = segment.fixed_point;
        fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 2;
        fp.max_lod = 6; fp.coordinate_error_q = 8; fp.inside_proof_enabled = 1;
        fp.inside_radius_q = 392; fp.outside_radius_q = 408; fp.precision_edge_limit_q = 128;
        segment.coverage.coverage_radius_q = 400;
        GpuPaintSparseFixedPointRootGpuRecord root{};
        // Same source triangle, two distinct frozen brush coordinate systems.
        // Footprints centred at source Y=0 and Y=600 cover its interior.
        const int32_t offset = i == 0u ? 0 : -600;
        root.facet_id = 0u; root.ax = -900; root.bx = 900;
        root.ay = root.by = offset; root.cy = 900 + offset;
        segment.roots.push_back(root);
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 2u, 1u,
            wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
            "unindexed whole-wire input");
    }
    // The public factory only exposes Page seeding. Its shared committed
    // metadata requires an indexed lineage seed; unindexed whole-wire replay
    // currently has no public raw-source factory and must reject this source.
    const auto ready_header = runtime.ready.hierarchy.header_ssbo;
    const auto source_view = source->view();
    uint64_t accepted_hash = 0u;
    require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire, 2u, accepted_hash),
        "unindexed rejected Page accepted wire hash");
    const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire,
        program, 1u, options, report);
    uint64_t retained_hash = 0u;
    require(status == Status::SourceStale && report.cpu_gl_command_submit_us == 0u &&
        runtime.ready.publication_verified && runtime.ready.update_serial == 0u &&
        runtime.ready.applied_segment_count == 0u && !runtime.candidate.dispatch_pending &&
        runtime.ready.hierarchy.header_ssbo == ready_header && glIsBuffer(ready_header) &&
        gpu_paint_persistent_hierarchy_working_source_residency(runtime) == source &&
        source->view().resident && source->view().header_ssbo == source_view.header_ssbo &&
        glIsBuffer(source_view.header_ssbo) &&
        owner->current_page_baseline().receipt == original.receipt &&
        owner->current_page_baseline().revision == original.revision &&
        owner->current_page_baseline().semantic_identity == original.semantic_identity &&
        owner->history_size() == 0u &&
        gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire, 2u, retained_hash) &&
        retained_hash == accepted_hash,
        "unindexed Page seed must reject before GPU mutation and retain READY, source, owner and accepted input");
    // Retry the identical accepted input through the supported indexed mode.
    // This checks recovery from the rejected entry without inventing a raw
    // source factory or treating unindexed Page completion as supported.
    options.use_history_index = options.use_incremental_history_index = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    do {
        require(std::chrono::steady_clock::now() < deadline, "indexed recovery after unindexed Page rejection timeout");
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
            1u, options, report), "indexed recovery dispatch");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "indexed recovery poll");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
        runtime.ready.applied_segment_count != 2u || runtime.candidate.dispatch_pending);
    require(owner->current_page_baseline().receipt == original.receipt && owner->history_size() == 0u &&
        gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire, 2u, retained_hash) &&
        retained_hash == accepted_hash, "rejected input must recover without loss or premature owner publication");
    const auto receipt = seal_page_result(runtime, wire, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::Brush);
    SurfacePaintSparseHierarchy tree;
    require(surface_paint_hierarchy_from_canonical_snapshot(page_snapshot(receipt), tree),
        "indexed recovery complete Page projection");
    // Source Y=50 and Y=750 are safely inside only the first and second
    // footprint respectively. Rational queries avoid floating tolerances.
    for (const auto point : {SurfacePaintRationalBarycentric{{17u, 17u, 2u}, 36u},
            SurfacePaintRationalBarycentric{{1u, 1u, 10u}, 12u}}) {
        SurfacePaintCellKey key;
        SurfacePaintState state;
        require(tree.query(0u, point, key, state) && state == static_cast<SurfacePaintState>(2u),
            "indexed recovery must retain colour from both footprints accepted before rejection");
    }
}


struct BrushSuffixProbe {
    SurfacePaintHierarchySnapshot snapshot;
    uint64_t steady_cell_tests = 0u, total_cell_tests = 0u;
    uint64_t total_visited_cells = 0u, tail_visited_cells = 0u;
    uint32_t submitted_batches = 0u, tail_submitted_batches = 0u, work_pauses = 0u;
    uint32_t gpu_submissions = 0u, tail_gpu_submissions = 0u;
    uint64_t max_published_delta = 0u;
    uint32_t private_completions = 0u, private_in_place_advances = 0u, private_cancellations = 0u;
    uint64_t carried_frontier_records = 0u, suspended_dispatches = 0u;
    uint32_t suspended_parities = 0u;
    bool upload_ahead = false, child_hint = false, full_old_cursor = false;
    bool ordered_birth_stage = false, ordered_new_stage = false, ordered_bit31 = false;
    bool ordered_mixed_mask = false, birth_before_packet_end = false;
    std::array<uint64_t, 3> ordered_stage_records{};
    std::array<uint64_t, 3> ordered_high_pending_records{}, ordered_high_child_records{};
    bool ordered_bit32 = false, ordered_bit63 = false, ordered_high_birth_to_new = false;
};

enum class BrushTailMode { LiveLegacy, LivePage, SealedPage, CancelSealedPage };
enum class OrderedWorkFault { None, RawBit6, Stage3, Residency2, HighTail, StaleAbi15 };

static BrushSuffixProbe probe_brush_suffix_cursor(GLuint program, GLuint publish_program, bool indexed_suffix,
    bool ordered_probe = false, bool fused_packet = false, BrushTailMode tail_mode = BrushTailMode::LiveLegacy,
    uint32_t packet_width = 32u, OrderedWorkFault fault = OrderedWorkFault::None,
    bool suspend_cursor = true, bool adaptive_facet = false)
{
    require(packet_width == 32u || (ordered_probe && packet_width == 64u),
        "ordered fixture supports only its original32 and explicit64 packets");
    require(fault == OrderedWorkFault::None || fault == OrderedWorkFault::RawBit6 ||
        fault == OrderedWorkFault::Stage3 || fault == OrderedWorkFault::Residency2 ||
        fault == OrderedWorkFault::HighTail || fault == OrderedWorkFault::StaleAbi15,
        "unknown ordered WORK fault");
    require(fault == OrderedWorkFault::None || (ordered_probe && fused_packet &&
        packet_width == (fault == OrderedWorkFault::HighTail ? 32u : 64u) &&
        tail_mode == BrushTailMode::LiveLegacy), "ordered WORK negative requires its fresh qualified fixture");
    const bool sealed_tail = tail_mode == BrushTailMode::SealedPage || tail_mode == BrushTailMode::CancelSealedPage;
    const bool cancel_private = tail_mode == BrushTailMode::CancelSealedPage;
    Fixture fixture(16u);
    auto& runtime = fixture.runtime;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        16u, false, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    options.use_incremental_history_index = indexed_suffix;
    options.suspend_work_cursor = suspend_cursor;
    options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 1u;
    options.max_single_root_segments_per_slice = options.max_single_root_segments_per_catch_up_slice = 1u;
    options.max_segment_cell_tests = options.continuation_max_segment_cell_tests = 128u;
    options.frontier_capacity = 1024u;
    options.cow_override_page_minimum_capacity = 65'536u;
    options.cow_override_page_initial_capacity = 262'144u;
    options.cow_override_page_max_capacity = 1'048'576u;
    auto source = default_page_source(program, publish_program, 16u, 0u, options);
    auto owner = source->canonical_store_owner();
    const auto original = owner->current_page_baseline();
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime, source, ordered_probe ? (fused_packet ? 40u : 39u) :
        (indexed_suffix ? 38u : 37u), options, program, report);
    GpuPaintPersistentHierarchyWorkingWire mutable_wire;
    std::shared_ptr<const GpuPaintPersistentHierarchyWorkingWire> frozen_wire;
    const auto input = [&]() -> const GpuPaintPersistentHierarchyWorkingWire& {
        return frozen_wire ? *frozen_wire : mutable_wire;
    };
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    const uint32_t prefix_count = ordered_probe ? 70u : 64u;
    const uint32_t total_count = ordered_probe ? prefix_count + packet_width : 129u;
    const auto append_footprint = [&](int32_t centre_y, int32_t centre_x) {
        GpuPaintPersistentHierarchyWorkingSegment segment;
        auto& fp = segment.fixed_point;
        fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 2;
        fp.max_lod = 6; fp.coordinate_error_q = 8; fp.inside_proof_enabled = 1;
        fp.inside_radius_q = 392; fp.outside_radius_q = 408; fp.precision_edge_limit_q = 128;
        segment.coverage.coverage_radius_q = 400;
        for (uint32_t facet : {1u, 7u, 15u}) {
            GpuPaintSparseFixedPointRootGpuRecord root{};
            root.facet_id = facet; root.ax = -900 - centre_x; root.bx = 900 - centre_x;
            root.cx = -centre_x; root.ay = root.by = -centre_y; root.cy = 900 - centre_y;
            segment.roots.push_back(root);
        }
        if (adaptive_facet) {
            // The live prefix misses this facet. Tail predicate zero births a
            // Trisect2 at limit 128; the later limit 96 also qualifies AB=110.
            if (mutable_wire.segments.size() > prefix_count) fp.precision_edge_limit_q = 96u;
            GpuPaintSparseFixedPointRootGpuRecord thin{};
            thin.facet_id=9u; thin.ax=-55-centre_x; thin.bx=55-centre_x; thin.cx=-55-centre_x;
            thin.ay=thin.by=950-centre_y; thin.cy=1400-centre_y;
            segment.roots.push_back(thin);
        }
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 2u, 16u,
            mutable_wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
            "long multi-root Brush history input");
    };
    for (unsigned i = 0u; i < prefix_count; ++i) append_footprint(0, 0);
    BrushSuffixProbe result;
    // Bind the same physical/generation-qualified cell and fixed birth to
    // its packet. A later NEW pause must retain a high bit seen in BIRTH.
    std::map<std::array<uint32_t, 11>, uint32_t> birth_high_masks;
    std::array<uint64_t, 8> birth_work_owner{};
    uint64_t serial = 1u, last_ready_prefix = 0u;
    bool sealed_armed = false, canceled_private = false, tail_mode_switch_checked = false;
    bool untrusted_dispatch_checked = false;
    bool tail_starvation_armed = false;
    GpuPaintPersistentHierarchyGlView live_ready_before_tail;
    GLuint live_source_header_before_tail = 0u;
    uint64_t live_source_epoch_before_tail = 0u, live_publication_before_tail = 0u;
    GLuint previous_private_arena = 0u;
    uint32_t previous_private_prefix = 0u;
    bool expect_uploaded_retry = false;
    uint32_t retry_growth_before = 0u;
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::seconds(60);
    bool work_negative_done = false;
    const auto reject_saved_work_fault = [&] {
        // Test-only synchronization and fault injection after a real WORK fence.
        // Restores both copy bindings even when an assertion throws.
        struct CopyBindingGuard {
            GLint read = 0, write = 0;
            CopyBindingGuard() {
                glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &read);
                glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &write);
            }
            ~CopyBindingGuard() {
                glBindBuffer(GL_COPY_READ_BUFFER, GLuint(read));
                glBindBuffer(GL_COPY_WRITE_BUFFER, GLuint(write));
            }
        } bindings;
        const auto read_buffer = [&](GLuint buffer) {
            require(buffer != 0u && glIsBuffer(buffer), "ordered WORK snapshot needs a live buffer");
            glBindBuffer(GL_COPY_READ_BUFFER, buffer);
            GLint64 bytes = 0;
            glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &bytes);
            require(bytes > 0 && uint64_t(bytes) <= (64ull << 20u),
                "ordered WORK snapshot exceeds the fixed64MiB test bound");
            std::vector<uint8_t> result_bytes(static_cast<size_t>(bytes));
            glGetBufferSubData(GL_COPY_READ_BUFFER, 0, GLsizeiptr(bytes), result_bytes.data());
            require(glGetError() == GL_NO_ERROR, "ordered WORK bounded buffer snapshot failed");
            return result_bytes;
        };
        require(serial == 2u && fault != OrderedWorkFault::None &&
            packet_width == (fault == OrderedWorkFault::HighTail ? 32u : 64u) && fused_packet &&
            runtime.candidate.work_continuation_pending && !runtime.candidate.dispatch_pending &&
            runtime.candidate.completion_fence == nullptr &&
            runtime.candidate.continuation_frontier_count != 0u &&
            runtime.candidate.continuation_frontier_count <= 4096u,
            "ordered WORK requires an actual joined cursor");
        const auto fault_name = [&]() -> const char* {
            switch (fault) {
            case OrderedWorkFault::RawBit6: return "rawbit6";
            case OrderedWorkFault::Stage3: return "stage3";
            case OrderedWorkFault::Residency2: return "residency2";
            case OrderedWorkFault::HighTail: return "high_tail";
            case OrderedWorkFault::StaleAbi15: return "stale_abi15";
            default: return "none";
            }
        };
        const uint32_t expected_error = fault == OrderedWorkFault::StaleAbi15 ? 1u : (1u << 26u);
        // Only the stale case changes a program uniform. Restore on every exit,
        // including exceptions, and explicitly before owner poll.
        struct AbiUniformGuard {
            GLuint program = 0u, saved_abi = 0u;
            GLint location = -1, previous = 0;
            bool armed = false;
            void arm(GLuint id) {
                program = id;
                glGetIntegerv(GL_CURRENT_PROGRAM, &previous);
                location = glGetUniformLocation(program, "u_working_abi_version");
                require(location >= 0, "ordered WORK stale ABI uniform missing");
                glGetUniformuiv(program, location, &saved_abi);
                require(saved_abi == kGpuPaintPersistentHierarchyWorkingAbiVersion && glGetError() == GL_NO_ERROR,
                    "ordered WORK stale ABI starts with the original16 initializer");
                armed = true;
                glUseProgram(program);
                glUniform1ui(location, 15u);
                require(glGetError() == GL_NO_ERROR, "ordered WORK stale ABI injection failed");
            }
            void restore() {
                if (!armed) return;
                glUseProgram(program);
                glUniform1ui(location, saved_abi);
                glUseProgram(GLuint(previous));
                armed = false;
            }
            ~AbiUniformGuard() { restore(); }
        } abi_guard;
        if (fault == OrderedWorkFault::HighTail)
            require(runtime.candidate.applied_segment_count - runtime.candidate.slice_base_segment_count == 32u,
                "ordered WORK high-tail must be outside an actual32 packet");
        const GLuint frontier = runtime.candidate.continuation_frontier_is_a ?
            runtime.frontier_a_ssbo : runtime.frontier_b_ssbo;
        const GLuint private_cow = runtime.candidate.cow_override_ssbo;
        const GLuint ready_cow = runtime.ready.cow_override_ssbo;
        const GLuint ready_header = runtime.ready.hierarchy.header_ssbo;
        const GLuint source_header = runtime.source_header_ssbo;
        require(private_cow != 0u && private_cow != ready_cow &&
            runtime.candidate.hierarchy.header_ssbo != ready_header,
            "ordered WORK needs private scratch distinct from immutable READY");
        const auto cow_before = read_buffer(private_cow);
        const auto ready_before = read_buffer(ready_cow);
        const auto ready_header_before = read_buffer(ready_header);
        const auto source_before = read_buffer(source_header);
        const auto ready_prefix = runtime.ready.applied_segment_count;
        const auto ready_update = runtime.ready.update_serial;
        const auto publication = runtime.publication_serial;
        const auto source_epoch = runtime.source_allocator_epoch;
        const auto source_identity = source->page_baseline().semantic_identity;
        const auto owner_receipt = owner->current_page_baseline().receipt;
        const auto history_size = owner->history_size();
        uint64_t hash_before = 0u;
        require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(input(),
            uint32_t(input().segments.size()), hash_before), "ordered WORK accepted input hash");
        std::vector<GpuPaintPersistentHierarchyWorkingFrontierGpuRecord> cells(
            runtime.candidate.continuation_frontier_count);
        glBindBuffer(GL_COPY_READ_BUFFER, frontier);
        GLint64 frontier_bytes = 0;
        glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &frontier_bytes);
        const auto active_bytes = cells.size() * sizeof(cells.front());
        require(frontier_bytes > 0 && uint64_t(frontier_bytes) <= (64ull << 20u) &&
            active_bytes <= uint64_t(frontier_bytes), "ordered WORK active frontier bounds");
        glGetBufferSubData(GL_COPY_READ_BUFFER, 0, GLsizeiptr(active_bytes), cells.data());
        require(glGetError() == GL_NO_ERROR, "ordered WORK saved frontier read");
        for (auto& cell : cells) {
            const auto stage = cell.ordered_classification_stage();
            const auto residency = cell.ordered_residency();
            require((cell.reserved & kGpuPaintPersistentHierarchyWorkingFrontierOrderedBrush) != 0u &&
                (cell.virtual_residency_and_progress & ~0x73fu) == 0u && stage <= 2u &&
                (stage == 0u ? residency == 0u : residency == 1u || residency == 3u),
                "ordered WORK fault requires legal actual ordered WORK only");
            // Poison every active record for a record fault, so no valid
            // peer can mutate COW. The stale-program case leaves records intact.
            switch (fault) {
            case OrderedWorkFault::RawBit6: cell.virtual_residency_and_progress |= 64u; break;
            case OrderedWorkFault::Stage3:
                cell.virtual_residency_and_progress = (cell.virtual_residency_and_progress & ~24u) | 24u; break;
            case OrderedWorkFault::Residency2:
                cell.virtual_residency_and_progress = (cell.virtual_residency_and_progress & ~7u) | 2u; break;
            case OrderedWorkFault::HighTail:
                require(cell.pending_new_mask_hi == 0u && cell.child_new_mask_hi == 0u,
                    "ordered WORK original32 has no legal high bits");
                cell.pending_new_mask_hi |= 1u; break;
            case OrderedWorkFault::StaleAbi15: break;
            default: require(false, "ordered WORK injection requires a selected fault");
            }
        }
        if (fault != OrderedWorkFault::StaleAbi15) {
            glBindBuffer(GL_COPY_WRITE_BUFFER, frontier);
            glBufferSubData(GL_COPY_WRITE_BUFFER, 0, GLsizeiptr(active_bytes), cells.data());
            glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
            require(glGetError() == GL_NO_ERROR, "ordered WORK saved frontier write");
        } else {
            abi_guard.arm(program);
        }
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, input(),
            program, serial, options, report), "ordered WORK public resume");
        require(runtime.candidate.dispatch_pending && runtime.candidate.completion_fence != nullptr &&
            runtime.candidate.completion_receipt_serial != 0u &&
            runtime.candidate.completion_receipt_serial == runtime.completion_receipt_serial &&
            runtime.candidate.cow_override_ssbo == private_cow,
            "ordered WORK fault must submit the same private WORK arena");
        // Read the exact frozen completion, before owner poll releases rejection.
        GpuPaintPersistentHierarchyGpuHeader frozen_header{};
        GpuPaintPersistentHierarchyWorkingControlGpuRecord frozen_control{};
        glBindBuffer(GL_COPY_READ_BUFFER, runtime.completion_receipt_ssbo);
        glGetBufferSubData(GL_COPY_READ_BUFFER, 0, sizeof(frozen_header), &frozen_header);
        glGetBufferSubData(GL_COPY_READ_BUFFER, sizeof(frozen_header),
            sizeof(frozen_control), &frozen_control);
        require(glGetError() == GL_NO_ERROR, "ordered WORK frozen completion read");
        abi_guard.restore(); // Frozen GPU result exists; owner poll still has not run.
        if (fault == OrderedWorkFault::StaleAbi15) {
            GLuint restored = 0u;
            GLint restored_program = 0;
            glGetUniformuiv(program, abi_guard.location, &restored);
            glGetIntegerv(GL_CURRENT_PROGRAM, &restored_program);
            require(restored == kGpuPaintPersistentHierarchyWorkingAbiVersion && restored_program == abi_guard.previous && glGetError() == GL_NO_ERROR,
                "ordered WORK stale ABI must restore16 and prior program before owner poll");
        }
        const bool cow_unchanged = read_buffer(private_cow) == cow_before;
        std::cout << "OrderedWorkNegative fault=" << fault_name() << " width=" << packet_width
            << " active=" << cells.size()
            << " error_flags=" << frozen_control.error_flags
            << " cow_unchanged=" << cow_unchanged
            << " allocation=" << frozen_control.allocation_count
            << " writes=" << frozen_control.state_write_count << '\n';
        require(cow_unchanged && frozen_control.error_flags == expected_error &&
            frozen_control.allocation_count == 0u && frozen_control.state_write_count == 0u &&
            frozen_control.uniform_override_count == 0u && frozen_control.visited_cell_count == 0u,
            fault == OrderedWorkFault::RawBit6 ?
                "RAWBIT6_PACKED_REJECT_BEFORE_COW: malformed rawbit6 must reject before paint/COW mutation" :
                "ORDERED_WORK_REJECT_BEFORE_COW: malformed state must reject before paint/COW mutation");
        Status rejected = Status::Pending;
        do {
            require(std::chrono::steady_clock::now() < deadline, "ordered WORK rejection timeout");
            rejected = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
            if (rejected == Status::Pending) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (rejected == Status::Pending);
        uint64_t hash_after = 0u;
        require(rejected == Status::PublicationRejected && report.previous_ready_preserved &&
            runtime.ready.hierarchy.header_ssbo == ready_header && runtime.ready.cow_override_ssbo == ready_cow &&
            runtime.ready.applied_segment_count == ready_prefix && runtime.ready.update_serial == ready_update &&
            runtime.publication_serial == publication && runtime.source_header_ssbo == source_header &&
            runtime.source_allocator_epoch == source_epoch &&
            source->page_baseline().semantic_identity == source_identity &&
            owner->current_page_baseline().receipt == owner_receipt && owner->history_size() == history_size &&
            read_buffer(ready_cow) == ready_before && read_buffer(ready_header) == ready_header_before &&
            read_buffer(source_header) == source_before &&
            gpu_paint_persistent_hierarchy_working_wire_prefix_hash(input(),
                uint32_t(input().segments.size()), hash_after) && hash_after == hash_before,
            "ordered WORK rejection must retain immutable READY/source/accepted input/history");
        work_negative_done = true;
    };

    const auto inspect_saved_frontier = [&] {
        if (!indexed_suffix) return;
        const std::array<uint64_t, 8> current_work_owner{runtime.observation_incarnation,
            runtime.candidate.hierarchy.header_ssbo, runtime.candidate.cow_override_ssbo,
            runtime.source_header_ssbo, runtime.source_allocator_epoch,
            runtime.frontier_capacity_grow_count, runtime.cow_override_page_capacity_hint,
            runtime.publication_serial};
        if (current_work_owner != birth_work_owner) {
            birth_high_masks.clear();
            birth_work_owner = current_work_owner;
        }
        const auto count = runtime.candidate.continuation_frontier_count;
        require(count != 0u && count <= 4096u, "small suffix probe must retain a bounded real WORK frontier");
        std::vector<GpuPaintPersistentHierarchyWorkingFrontierGpuRecord> cells(count);
        GLint previous = 0;
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, runtime.candidate.continuation_frontier_is_a ?
            runtime.frontier_a_ssbo : runtime.frontier_b_ssbo);
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
        glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
            GLsizeiptr(cells.size() * sizeof(cells.front())), cells.data());
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, GLuint(previous));
        require(glGetError() == GL_NO_ERROR, "fenced WORK frontier diagnostic readback");
        for (const auto& cell : cells) {
            if ((cell.reserved & kGpuPaintPersistentHierarchyWorkingFrontierIncrementalHistoryStart) == 0u)
                continue;
            require(cell.reserved1 < runtime.history_node_root.size() && cell.reserved1 < input().roots.size() &&
                runtime.history_node_root[cell.reserved1] == cell.reserved1 &&
                input().roots[cell.reserved1].facet_id == cell.facet_id,
                "real child/WORK frontier must preserve its qualified history-node index");
            if (cell.level != 0u) result.child_hint = true;
            if ((cell.reserved & kGpuPaintPersistentHierarchyWorkingFrontierOrderedBrush) != 0u) {
                // Keep the original32 literal contract. The wide RED may
                // observe two32 packets, but must later fail the publication64
                // requirement rather than an obsolete end102 expectation.
                const bool qualified_range = packet_width == 32u ?
                    runtime.candidate.slice_base_segment_count == 70u &&
                        runtime.candidate.applied_segment_count == 102u :
                    runtime.candidate.slice_base_segment_count >= prefix_count &&
                        runtime.candidate.applied_segment_count <= total_count &&
                        runtime.candidate.applied_segment_count > runtime.candidate.slice_base_segment_count &&
                        runtime.candidate.applied_segment_count - runtime.candidate.slice_base_segment_count <= packet_width;
                require(fused_packet && qualified_range && sizeof(cell) == 96u &&
                    cell.ordered_classification_stage() <= 2u && cell.ordered_needs_child_visit() <= 1u &&
                    cell.birth_replay_end <= runtime.candidate.applied_segment_count &&
                    cell.child_birth_replay_end <= runtime.candidate.applied_segment_count,
                    "ordered WORK must retain the complete qualified 96-byte absolute packet state");
                const auto stage = cell.ordered_classification_stage();
                ++result.ordered_stage_records[stage];
                if (packet_width == 64u) {
                    result.ordered_bit32 |= ((cell.pending_new_mask_hi | cell.child_new_mask_hi) & 1u) != 0u;
                    result.ordered_bit63 |= ((cell.pending_new_mask_hi | cell.child_new_mask_hi) & (1u << 31u)) != 0u;
                    if (cell.pending_new_mask_hi != 0u) ++result.ordered_high_pending_records[stage];
                    if (cell.child_new_mask_hi != 0u) ++result.ordered_high_child_records[stage];
                    const std::array<uint32_t, 11> key{cell.facet_id, cell.level, cell.path_lo, cell.path_hi,
                        cell.node_kind, cell.node_index, cell.node_generation, cell.birth_replay_end,
                        cell.reserved1, uint32_t(runtime.candidate.slice_base_segment_count),
                        uint32_t(runtime.candidate.applied_segment_count)};
                    if (stage == 1u && cell.pending_new_mask_hi != 0u)
                        birth_high_masks[key] |= cell.pending_new_mask_hi;
                    if (stage == 2u && cell.pending_new_mask_hi != 0u) {
                        const auto before = birth_high_masks.find(key);
                        result.ordered_high_birth_to_new |= before != birth_high_masks.end() &&
                            (before->second & cell.pending_new_mask_hi) != 0u;
                    }
                }
                result.ordered_bit31 |= ((cell.pending_new_mask | cell.child_new_mask) & (1u << 31u)) != 0u;
                result.ordered_birth_stage |= cell.ordered_classification_stage() == 1u;
                result.ordered_new_stage |= cell.ordered_classification_stage() == 2u;
                result.birth_before_packet_end |=
                    (cell.birth_replay_end > 70u && cell.birth_replay_end < total_count) ||
                    (cell.child_birth_replay_end > 70u && cell.child_birth_replay_end < total_count);
                if (cell.ordered_classification_stage() == 2u &&
                    cell.ordered_residency() == static_cast<uint32_t>(GpuPaintSparseResidency::Ready)) {
                    require(cell.virtual_coverage_mask == 0u,
                        "virtual Mixed parents cannot accumulate precise below-threshold masks");
                    result.ordered_mixed_mask = true;
                }
                if (cell.ordered_classification_stage() == 1u && cell.history_cursor != UINT32_MAX &&
                    cell.history_cursor < cell.reserved1) result.full_old_cursor = true;
            }
            if ((cell.reserved & kGpuPaintPersistentHierarchyWorkingFrontierFullReplay) != 0u &&
                (cell.reserved & kGpuPaintPersistentHierarchyWorkingFrontierContinuation) != 0u &&
                cell.history_cursor != UINT32_MAX && cell.history_cursor < cell.reserved1)
                result.full_old_cursor = true;
        }
    };
    const auto drain = [&](bool archive) {
        if (archive) {
            runtime.cow_checkpoint_required = true;
            runtime.cow_checkpoint_page_capacity_hint = 0u;
        }
        for (;;) {
            require(std::chrono::steady_clock::now() < deadline, "long Brush suffix cursor probe timeout");
            const auto ready_header_before_poll = runtime.ready.hierarchy.header_ssbo;
            const auto ready_arena_before_poll = runtime.ready.cow_override_ssbo;
            const auto ready_prefix_before_poll = runtime.ready.applied_segment_count;
            const auto publication_before_poll = runtime.publication_serial;
            if (sealed_armed) {
                const auto full_hashes = runtime.brush_input_full_hash_count;
                require(gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, input()),
                    "accepted frozen input must remain valid during progress polling");
                require(runtime.brush_input_full_hash_count == full_hashes,
                    "frozen Brush progress must not scan the complete input again");
            }
            const auto polled = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
            check_status(polled, "suffix probe poll");
            if (polled == Status::Success || polled == Status::Paused) {
                result.total_cell_tests += report.segment_cell_test_count;
                result.total_visited_cells += report.visited_cell_count;
                if (report.applied_segment_count > 1u && report.applied_segment_count <= 64u)
                    result.steady_cell_tests += report.segment_cell_test_count;
            }
            const bool newer_private_completion = polled == Status::Paused && !report.ready_prefix_published &&
                runtime.candidate.publication_verified && !runtime.candidate.dispatch_pending &&
                !runtime.candidate.work_continuation_pending &&
                runtime.candidate.applied_segment_count > runtime.ready.applied_segment_count;
            if (tail_mode == BrushTailMode::LivePage && serial == 2u &&
                (polled == Status::Success || polled == Status::Paused))
                require(!report.sealed_private_drain && !newer_private_completion,
                    "unsealed live Brush control cannot silently acquire sealed private advancement");
            if (sealed_tail && serial == 2u && report.sealed_private_drain && newer_private_completion) {
                ++result.private_completions;
                require(runtime.ready.hierarchy.header_ssbo == ready_header_before_poll &&
                    runtime.ready.cow_override_ssbo == ready_arena_before_poll &&
                    runtime.ready.applied_segment_count == ready_prefix_before_poll &&
                    runtime.publication_serial == publication_before_poll,
                    "sealed Brush private completion cannot replace its immutable displayed READY");
                require(runtime.candidate.cow_override_ssbo != 0u &&
                    runtime.candidate.cow_override_ssbo != runtime.ready.cow_override_ssbo &&
                    owner->current_page_baseline().receipt == original.receipt && owner->history_size() == 0u,
                    "sealed Brush newer private arena cannot mutate READY, source authority or history");
                if (runtime.candidate.cow_override_ssbo == previous_private_arena &&
                    runtime.candidate.applied_segment_count > previous_private_prefix)
                    ++result.private_in_place_advances;
                previous_private_arena = runtime.candidate.cow_override_ssbo;
                previous_private_prefix = runtime.candidate.applied_segment_count;
                if (cancel_private && !canceled_private) {
                    const auto private_header = runtime.candidate.hierarchy.header_ssbo;
                    const auto private_arena = runtime.candidate.cow_override_ssbo;
                    const auto source_header = source->base_view().header_ssbo;
                    const auto incarnation = runtime.observation_incarnation;
                    require(gpu_paint_persistent_hierarchy_working_release(runtime) &&
                        !glIsBuffer(private_header) && !glIsBuffer(private_arena) && glIsBuffer(source_header) &&
                        gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == 0u &&
                        owner->current_page_baseline().receipt == original.receipt && owner->history_size() == 0u &&
                        source->page_baseline().semantic_identity == original.semantic_identity,
                        "cancel after real sealed Brush progress must release private work and retain exact immutable source");
                    require(runtime.brush_frozen_wire_owner.expired(),
                        "cancellation must revoke the frozen owner identity");
                    std::weak_ptr<const GpuPaintPersistentHierarchyWorkingWire> canceled_owner = frozen_wire;
                    mutable_wire = *frozen_wire; // Rebuild accepted input for the existing cancel/rebegin oracle.
                    frozen_wire.reset();
                    require(canceled_owner.expired(), "cancelled payload must have no hidden runtime owner");
                    untrusted_dispatch_checked = false;
                    ++result.private_cancellations;
                    canceled_private = true;
                    begin_page_runtime(runtime, source, 47u, options, program, report);
                    require(runtime.observation_incarnation != incarnation,
                        "sealed Brush restart must not reuse the canceled physical observation incarnation");
                    sealed_armed = false;
                    last_ready_prefix = 0u;
                    previous_private_arena = 0u;
                    previous_private_prefix = 0u;
                    continue; // Rebuild the same complete accepted wire from the retained source.
                }
            }
            if (runtime.ready.publication_verified && !runtime.ready.dispatch_pending) {
                const auto ready_prefix = runtime.ready.wire_base_segment_count + runtime.ready.applied_segment_count;
                require(ready_prefix >= last_ready_prefix, "ordered probe READY cannot discard accepted geometry");
                if (serial == 2u && ready_prefix > last_ready_prefix)
                    result.max_published_delta = std::max(result.max_published_delta, ready_prefix - last_ready_prefix);
                last_ready_prefix = ready_prefix;
            }
            if (report.work_cursor_continuation) {
                ++result.work_pauses;
                result.carried_frontier_records += report.carried_frontier_count;
                result.suspended_dispatches += report.work_cursor_suspended;
                if (report.work_cursor_suspended != 0u)
                    result.suspended_parities |= 1u << ((runtime.candidate.continuation_max_lod + 1u -
                        report.level_pass_count) & 1u);
                require(runtime.candidate.continuation_history_mode == (indexed_suffix ? 2u : 1u),
                    "WORK must retain the exact linear/indexed continuation mode");
                inspect_saved_frontier();
                if (fault != OrderedWorkFault::None && serial == 2u) {
                    reject_saved_work_fault();
                    return; // Negative owns this fresh fixture; normal positives are unchanged.
                }
            }
            if (expect_uploaded_retry && runtime.frontier_capacity_grow_count > retry_growth_before) {
                birth_high_masks.clear();
                const bool uploaded_ahead = runtime.ready.applied_segment_count == prefix_count &&
                    runtime.history_uploaded_segment_count > runtime.ready.applied_segment_count &&
                    runtime.history_node_root.size() > prefix_count * 3u;
                if (!uploaded_ahead)
                    std::cerr << "Brush frontier context tail_mode=" << uint32_t(tail_mode)
                        << " serial=" << serial << " poll_status=" << uint32_t(polled)
                        << " report_update=" << report.update_serial << " report_applied=" << report.applied_segment_count
                        << " report_overflow=" << report.overflow_flags << " report_error=" << report.error_flags
                        << " ready_applied=" << runtime.ready.applied_segment_count
                        << " candidate_applied=" << runtime.candidate.applied_segment_count
                        << " history_uploaded=" << runtime.history_uploaded_segment_count
                        << " history_roots=" << runtime.history_node_root.size() << " expected_prefix=" << prefix_count
                        << " frontier_capacity=" << report.frontier_capacity << " frontier_hint=" << runtime.frontier_capacity_hint
                        << " growth_before=" << retry_growth_before << " growth_now=" << runtime.frontier_capacity_grow_count << '\n';
                require(uploaded_ahead, "real frontier rejection must leave uploaded history ahead of exact READY");
                if (tail_mode != BrushTailMode::LiveLegacy)
                    require(polled == Status::Paused && report.error_flags == 0u &&
                        (report.overflow_flags & kGpuPaintPersistentHierarchyWorkingOverflowFrontier) != 0u,
                        "new Brush tail needs an actual frozen GPU frontier overflow, not a scheduling hint alone");
                result.upload_ahead = true;
                expect_uploaded_retry = false;
                options.frontier_capacity = 1024u; // Retain the observed growth hint for the genuine retry.
            }
            const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
            const bool complete = runtime.ready.publication_verified && !runtime.ready.continuation_pending &&
                !runtime.candidate.dispatch_pending && runtime.ready.applied_segment_count == input().segments.size();
            if (complete && (!archive || (!runtime.cow_checkpoint_required && view.cow_parent_page_cache &&
                    runtime.ready.cow_root_override_count == 0u && runtime.ready.cow_override_page_count == 0u)))
                break;
            if (!runtime.candidate.dispatch_pending) {
                if (tail_mode != BrushTailMode::LiveLegacy && serial == 2u && !tail_starvation_armed &&
                    runtime.candidate.publication_verified && !runtime.candidate.work_continuation_pending &&
                    runtime.candidate.applied_segment_count >= prefix_count) {
                    // The retained live ping-pong image may first catch 63 up
                    // to 64. Starve only the first genuinely new suffix slice,
                    // whose uploaded history must advance beyond that READY.
                    options.frontier_capacity = runtime.frontier_capacity_hint = adaptive_facet ? 4u : 3u;
                    retry_growth_before = runtime.frontier_capacity_grow_count;
                    expect_uploaded_retry = true;
                    tail_starvation_armed = true;
                }
                // A new/retried candidate may recycle GLuint names and
                // slot generations. Never join its witness to a discarded
                // attempt; only an uninterrupted saved WORK resume can join.
                if (!runtime.candidate.work_continuation_pending)
                    birth_high_masks.clear();
                if (sealed_armed && !untrusted_dispatch_checked) {
                    auto changed = input();
                    changed.roots.back().ax ^= 1;
                    const auto ready_prefix = runtime.ready.applied_segment_count;
                    require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, changed,
                            program, serial, options, report) == Status::InvalidArgument &&
                        runtime.ready.applied_segment_count == ready_prefix,
                        "frozen dispatch must reject an untrusted mutated wire and retain READY");
                    require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, input(),
                            program, serial + 1u, options, report) == Status::InvalidArgument &&
                        runtime.ready.applied_segment_count == ready_prefix,
                        "owned immutable input must still reject another update serial");
                    untrusted_dispatch_checked = true;
                }
                const auto full_hashes = runtime.brush_input_full_hash_count;
                const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, input(),
                    program, serial, options, report);
                check_status(status, "suffix probe dispatch");
                if (sealed_armed)
                    require(runtime.brush_input_full_hash_count == full_hashes,
                        "frozen Brush dispatch must not scan the complete input again");
                if (tail_mode != BrushTailMode::LiveLegacy && serial == 2u && !tail_mode_switch_checked) {
                    require(runtime.source_header_ssbo == live_source_header_before_tail &&
                        runtime.source_allocator_epoch == live_source_epoch_before_tail &&
                        runtime.ready.hierarchy.header_ssbo == live_ready_before_tail.header_ssbo &&
                        runtime.ready.cow_override_ssbo == live_ready_before_tail.cow_override_ssbo &&
                        runtime.ready.applied_segment_count == prefix_count &&
                        runtime.publication_serial == live_publication_before_tail &&
                        owner->current_page_baseline().receipt == original.receipt && owner->history_size() == 0u,
                        "enabling archive after physical Up must retain the existing source, live COW and publication boundary");
                    tail_mode_switch_checked = true;
                }
                if (sealed_tail && serial == 2u && !sealed_armed &&
                    runtime.latest_requested_update_serial == serial) {
                    const auto* segments = mutable_wire.segments.data();
                    const auto* roots = mutable_wire.roots.data();
                    const auto* hashes = mutable_wire.prefix_payload_hashes.data();
                    const auto limit = surface_paint_host_memory().stats().limit_bytes;
                    const auto rejections = surface_paint_host_memory_thread_rejections();
                    surface_paint_host_memory().set_limit(0u);
                    const bool low_memory_sealed = gpu_paint_persistent_hierarchy_working_freeze_brush_input(
                        runtime, mutable_wire, frozen_wire);
                    surface_paint_host_memory().set_limit(limit);
                    surface_paint_host_memory_thread_rejections() = rejections;
                    require(low_memory_sealed && !frozen_wire && runtime.brush_frozen_wire_owner.expired() &&
                        mutable_wire.segments.data() == segments && mutable_wire.roots.data() == roots,
                        "owner allocation refusal must preserve accepted input and the validating slow path");
                    require(gpu_paint_persistent_hierarchy_working_freeze_brush_input(
                            runtime, mutable_wire, frozen_wire) && frozen_wire &&
                        runtime.brush_frozen_wire_owner.lock() == frozen_wire && mutable_wire.segments.empty() &&
                        mutable_wire.roots.empty() && frozen_wire->segments.data() == segments &&
                        frozen_wire->roots.data() == roots && frozen_wire->prefix_payload_hashes.data() == hashes,
                        "real accepted Brush input must transfer ownership without copying its payload");
                    const auto sealed_hashes = runtime.brush_input_full_hash_count;
                    for (unsigned repeat = 0; repeat < 1000u; ++repeat)
                        require(gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, input()),
                            "immutable repeated seal must remain valid");
                    require(runtime.brush_input_full_hash_count == sealed_hashes,
                        "repeated immutable seals must not scan payloads");
                    const auto source_epoch = runtime.source_allocator_epoch;
                    ++runtime.source_allocator_epoch;
                    require(!gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, input()),
                        "immutable input cannot excuse a stale source epoch");
                    runtime.source_allocator_epoch = source_epoch;
                    ++runtime.latest_requested_update_serial;
                    require(!gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, input()),
                        "immutable input cannot excuse a stale requested serial");
                    --runtime.latest_requested_update_serial;
                    auto changed = input();
                    changed.roots.back().ax ^= 1;
                    require(!gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, changed),
                        "untrusted in-place mutation with an unchanged prefix cache must be rejected");
                    auto shorter = input();
                    shorter.segments.pop_back();
                    require(!gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, {}) &&
                        !gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, shorter) &&
                        gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, input()),
                        "sealed Brush must reject empty or mismatched input even after an earlier successful seal");
                    sealed_armed = true;
                }
                if (runtime.candidate.dispatch_pending) ++result.gpu_submissions;
                if (runtime.candidate.dispatch_pending || status == Status::Paused)
                    require(++result.submitted_batches <= 5000u, "long Brush suffix work must remain finite");
            }
            if (!runtime.candidate.work_continuation_pending || runtime.candidate.dispatch_pending)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            else
                std::this_thread::yield();
        }
    };
    drain(false);
    require(result.steady_cell_tests != 0u && runtime.ready.cow_override_page_count != 0u,
        "repeated footprints must still traverse real Mixed ancestors and boundary cells");
    if (tail_mode == BrushTailMode::LiveLegacy) drain(true);
    require(runtime.ready.applied_segment_count == prefix_count && runtime.wire_base_segment_count == 0u,
        tail_mode == BrushTailMode::LiveLegacy ?
            "long Brush history must survive exact archive publication without retiring geometry" :
            "live Brush prefix must remain complete before physical Up without an artificial archive checkpoint");
    for (unsigned i = prefix_count; i < total_count; ++i) {
        const auto bit = i - prefix_count;
        if (!ordered_probe) append_footprint(600, 0);
        else if (bit == 31u) append_footprint(350, 500);
        else if (packet_width == 64u && bit == 32u) append_footprint(350, -500);
        else if (packet_width == 64u && bit == 63u) append_footprint(0, 800);
        else append_footprint(bit == 0u ? 600 : 480 + int32_t(bit % 7u) * 30,
            int32_t(bit % 3u) * 8 - 8);
    }
    serial = 2u;
    if (tail_mode != BrushTailMode::LiveLegacy) {
        require(!options.archive_page_checkpoints && runtime.ready.cow_override_page_count != 0u,
            "midstroke mode switch requires a real live Brush COW prefix, not an already archived empty tail");
        live_ready_before_tail = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        require(live_ready_before_tail.resident && live_ready_before_tail.cow_override_ssbo != 0u,
            "physical Up needs its existing qualified live display owner");
        live_source_header_before_tail = runtime.source_header_ssbo;
        live_source_epoch_before_tail = runtime.source_allocator_epoch;
        live_publication_before_tail = runtime.publication_serial;
        // Match the production transition: live Brush did not enable archives;
        // only the sealed tail does. Both comparison modes change the same two
        // options, leaving caps, startup reserves and shader budgets untouched.
        options.archive_page_checkpoints = true;
        options.archive_checkpoint_pages = options.cow_override_page_max_capacity;
    }
    if (fused_packet) {
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = packet_width;
        options.max_single_root_segments_per_slice = options.max_single_root_segments_per_catch_up_slice = packet_width;
        runtime.continuation_segment_batch_limit = packet_width;
    }
    const auto submitted_before_tail = result.submitted_batches;
    const auto gpu_submitted_before_tail = result.gpu_submissions;
    const auto visited_before_tail = result.total_visited_cells;
    if (tail_mode == BrushTailMode::LiveLegacy) {
        options.frontier_capacity = runtime.frontier_capacity_hint = adaptive_facet ? 4u : 3u;
        retry_growth_before = runtime.frontier_capacity_grow_count;
        expect_uploaded_retry = true;
    }
    drain(false);
    if (fault != OrderedWorkFault::None) {
        require(work_negative_done, "ordered WORK fault must reach actual joined WORK");
        return result; // Fixture RAII releases remaining resources; no malformed seal.
    }
    if (ordered_probe && packet_width == 64u && fused_packet) {
        std::cout << "Ordered64Publication actual=" << result.max_published_delta
            << " requested=64 ready_applied=" << runtime.ready.applied_segment_count << '\n';
        require(result.max_published_delta == 64u,
            "explicit ordered64 must publish all64 absolute predicates in one READY advance");
    }
    result.tail_submitted_batches = result.submitted_batches - submitted_before_tail;
    result.tail_gpu_submissions = result.gpu_submissions - gpu_submitted_before_tail;
    result.tail_visited_cells = result.total_visited_cells - visited_before_tail;
    if (tail_mode != BrushTailMode::LiveLegacy)
        require(tail_mode_switch_checked && tail_starvation_armed,
            "live-to-final Brush archive transition and genuinely new suffix rejection were not exercised");
    if (sealed_tail) {
        require(sealed_armed && result.private_completions > 1u && result.private_in_place_advances != 0u,
            "sealed Brush regression needs actual newer private prefixes advancing in the same physical COW arena");
        require(result.private_cancellations == (cancel_private ? 1u : 0u),
            "sealed Brush cancellation coverage must occur after validated private progress");
    }
    require(result.upload_ahead && result.work_pauses != 0u &&
        (!indexed_suffix || (result.child_hint && result.full_old_cursor)),
        "probe must exercise uploaded-ahead retry, child hints and FULL_REPLAY of old geometry during WORK");
    require(owner->current_page_baseline().receipt == original.receipt && owner->history_size() == 0u &&
        runtime.ready.applied_segment_count == total_count && runtime.ready.update_serial == serial,
        "suffix optimization cannot lose accepted input or publish private work");
    if (ordered_probe) {
        require(result.max_published_delta == (fused_packet ? packet_width : 1u),
            "ordered packet must really publish its full absolute range while its oracle remains single-step");
        if (fused_packet)
            std::cout << "OrderedCoverage birth_stage=" << result.ordered_birth_stage
                << " new_stage=" << result.ordered_new_stage << " bit31=" << result.ordered_bit31
                << " mixed_mask=" << result.ordered_mixed_mask << " fixed_birth_cutoff=" << result.birth_before_packet_end
                << " full_old_cursor=" << result.full_old_cursor
                << " stage0_records=" << result.ordered_stage_records[0]
                << " stage1_records=" << result.ordered_stage_records[1]
                << " stage2_records=" << result.ordered_stage_records[2]
                << " gpu_submissions=" << result.gpu_submissions << " tail_gpu_submissions=" << result.tail_gpu_submissions
                << " visited_cells=" << result.total_visited_cells << " tail_visited_cells=" << result.tail_visited_cells
                << " segment_cell_tests=" << result.total_cell_tests << " ready_applied="
                << runtime.ready.applied_segment_count << '\n';
    }
    const auto receipt = seal_page_result(runtime, input(), program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::Brush, serial);
    result.snapshot = page_snapshot(receipt);
    SurfacePaintSparseHierarchy tree;
    require(surface_paint_hierarchy_from_canonical_snapshot(result.snapshot, tree), "suffix exact Page lookup");
    for (uint32_t facet : {1u, 7u, 15u, 8u}) {
        SurfacePaintCellKey key;
        SurfacePaintState state;
        for (const auto point : {SurfacePaintRationalBarycentric{{17u, 17u, 2u}, 36u},
                SurfacePaintRationalBarycentric{{1u, 1u, 10u}, 12u}})
            require(tree.query(facet, point, key, state) &&
                state == static_cast<SurfacePaintState>(facet == 8u ? 0u : 2u),
                "suffix node/root mapping must retain both footprints and preserve untouched facets");
    }
    if (ordered_probe) {
        const SurfacePaintRationalBarycentric bit31_point = packet_width == 32u ?
            SurfacePaintRationalBarycentric{{1u, 13u, 4u}, 18u} :
            SurfacePaintRationalBarycentric{{1u, 21u, 14u}, 36u};
        for (uint32_t facet : {1u, 7u, 15u}) {
            SurfacePaintCellKey key;
            SurfacePaintState state;
            require(tree.query(facet, bit31_point, key, state) && state == static_cast<SurfacePaintState>(2u),
                "absolute descriptor 101/bit31 must contribute its unique interior colour");
            if (packet_width == 64u) {
                const SurfacePaintRationalBarycentric bit32_point{{21u, 1u, 14u}, 36u};
                const SurfacePaintRationalBarycentric bit63_point{{1u, 69u, 2u}, 72u};
                require(tree.query(facet, bit32_point, key, state) && state == static_cast<SurfacePaintState>(2u),
                    "absolute descriptor102/highbit0 must contribute its unique interior colour");
                require(tree.query(facet, bit63_point, key, state) && state == static_cast<SurfacePaintState>(2u),
                    "absolute descriptor133/highbit31 must contribute its unique interior colour");
            }
        }
    }
    std::cout << "BrushSuffixProbe mode=" << (indexed_suffix ? 2u : 1u)
        << " ordered_probe=" << ordered_probe << " fused_packet=" << fused_packet
        << " descriptors=" << total_count << " roots_per_descriptor=" << (adaptive_facet ? 4 : 3) << " segment_cell_quantum=128"
        << " steady_cell_tests=" << result.steady_cell_tests << " total_cell_tests=" << result.total_cell_tests
        << " total_visited_cells=" << result.total_visited_cells << " tail_visited_cells=" << result.tail_visited_cells
        << " submitted_batches=" << result.submitted_batches << " tail_submitted_batches=" << result.tail_submitted_batches
        << " gpu_submissions=" << result.gpu_submissions << " tail_gpu_submissions=" << result.tail_gpu_submissions
        << " max_published_delta=" << result.max_published_delta << " work_pauses=" << result.work_pauses
        << " upload_ahead=" << result.upload_ahead << " child_hint=" << result.child_hint
        << " full_old_cursor=" << result.full_old_cursor << " ordered_birth_stage=" << result.ordered_birth_stage
        << " ordered_new_stage=" << result.ordered_new_stage << " ordered_bit31=" << result.ordered_bit31
        << " ordered_mixed_mask=" << result.ordered_mixed_mask << " birth_before_packet_end=" << result.birth_before_packet_end
        << " tail_mode=" << uint32_t(tail_mode) << " private_completions=" << result.private_completions
        << " private_in_place_advances=" << result.private_in_place_advances
        << " private_cancellations=" << result.private_cancellations
        << " paint_host_accounted_bytes=" << surface_paint_host_memory().stats().used_bytes << " elapsed_ms="
        << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count() << '\n';
    if (frozen_wire) {
        require(untrusted_dispatch_checked, "owned continuation must exercise mutation rejection");
        const uint64_t expected_released =
            frozen_wire->segments.capacity() * sizeof(frozen_wire->segments.front()) +
            frozen_wire->roots.capacity() * sizeof(frozen_wire->roots.front()) +
            frozen_wire->initial_frontier.capacity() * sizeof(frozen_wire->initial_frontier.front()) +
            frozen_wire->initial_height_facets.capacity() * sizeof(uint32_t) +
            frozen_wire->prefix_payload_hashes.capacity() * sizeof(uint64_t);
        std::weak_ptr<const GpuPaintPersistentHierarchyWorkingWire> released_owner = frozen_wire;
        GpuPaintStrokeSession terminal_session;
        terminal_session.persistent_hierarchy_frozen_brush_wire = std::move(frozen_wire);
        const auto released = gpu_paint_release_frozen_height_host_inputs(terminal_session);
        require(released == expected_released && released_owner.expired() &&
            runtime.brush_frozen_wire_owner.expired() &&
            terminal_session.persistent_hierarchy_working_wire().segments.empty(),
            "terminal publication/no-change helper must release and account frozen Brush payload before display ack");
        require(gpu_paint_release_frozen_height_host_inputs(terminal_session) == 0u,
            "terminal host input release must remain idempotent");
    }
    return result;
}

static void test_brush_suffix_cursor(GLuint program, GLuint publish_program)
{
    const auto linear = probe_brush_suffix_cursor(program, publish_program, false);
    const auto indexed = probe_brush_suffix_cursor(program, publish_program, true);
    require(indexed.snapshot == linear.snapshot,
        "incremental history hint, child inheritance and WORK resume changed the exact complete Page");
    // The stable Mixed subtree tests the same newly accepted geometry in both
    // modes. Allow bounded atomic watchdog reservation overhead, but not the
    // previous O(old-history-length) charge on every incremental cell.
    require(indexed.steady_cell_tests <= linear.steady_cell_tests * 2u,
        "indexed suffix must avoid repeatedly charging READY-covered old history");
    const auto live_page = probe_brush_suffix_cursor(program, publish_program, true,
        false, false, BrushTailMode::LivePage);
    const auto sealed_page = probe_brush_suffix_cursor(program, publish_program, true,
        false, false, BrushTailMode::SealedPage);
    const auto restarted_page = probe_brush_suffix_cursor(program, publish_program, true,
        false, false, BrushTailMode::CancelSealedPage);
    require(live_page.snapshot == indexed.snapshot && sealed_page.snapshot == live_page.snapshot &&
        restarted_page.snapshot == live_page.snapshot,
        "sealed Brush scheduling and cancel/rebegin must preserve every old and new Page cell exactly");
    require(sealed_page.tail_gpu_submissions < live_page.tail_gpu_submissions &&
        sealed_page.tail_visited_cells < live_page.tail_visited_cells,
        "private Brush drain must reduce real physical submissions and visits, not merely relabel publication");
}


void test_brush_work_suspend(GLuint program, GLuint publish_program)
{
    const auto baseline = probe_brush_suffix_cursor(program, publish_program, true,
        false, false, BrushTailMode::SealedPage, 32u, OrderedWorkFault::None, false);
    const auto suspended = probe_brush_suffix_cursor(program, publish_program, true,
        false, false, BrushTailMode::SealedPage);
    require(baseline.snapshot == suspended.snapshot,
        "suspending WORK must preserve exact sealed Brush Page output");
    std::cout << "WORK queue baseline_records=" << baseline.carried_frontier_records
        << " suspended_records=" << suspended.carried_frontier_records
        << " suspended_dispatches=" << suspended.suspended_dispatches << '\n';
    require(baseline.carried_frontier_records > 0u && suspended.work_pauses > 0u,
        "fixture must exercise real quota exhaustion and redundant queue carries");
    require(suspended.carried_frontier_records == 0u && suspended.suspended_dispatches > 0u,
        "WORK still copies the frozen continuation queue through unused levels");
    require(suspended.suspended_parities == 3u,
        "exact Page comparison must cover both suspended frontier buffer parities");
}

void test_frozen_brush_input_runtime(GLuint program, GLuint publish_program)
{
    test_brush_suffix_cursor(program, publish_program);
    std::cout << "Frozen Brush validation, exact Page and cancellation regression passed\n";
}

static void test_ordered_brush_packet(GLuint program, GLuint publish_program)
{
    const auto oracle = probe_brush_suffix_cursor(program, publish_program, true, true, false);
    const auto ordered = probe_brush_suffix_cursor(program, publish_program, true, true, true);
    std::cout << "OrderedExact oracle_nodes=" << oracle.snapshot.nodes.size()
        << " ordered_nodes=" << ordered.snapshot.nodes.size()
        << " equal=" << (ordered.snapshot == oracle.snapshot) << '\n';
    require(ordered.snapshot == oracle.snapshot,
        "ordered32 virtual classification, fixed birth replay and resumed WORK changed the exact single-step Page");
    require(ordered.ordered_birth_stage && ordered.ordered_new_stage && ordered.ordered_bit31 &&
        ordered.ordered_mixed_mask && ordered.birth_before_packet_end,
        "real WORK must exercise ordered/birth stages, bit31, Mixed mask discard and fixed birth cutoff");
    require(ordered.tail_gpu_submissions < oracle.tail_gpu_submissions &&
        ordered.tail_visited_cells < oracle.tail_visited_cells,
        "ordered fusion must reduce real GPU submissions and tree visits rather than only rename the schedule");
}

void test_adaptive_ordered_brush(GLuint work, GLuint publish)
{
    const auto run = [&](bool fused) {
        return probe_brush_suffix_cursor(work,publish,true,true,fused,BrushTailMode::LiveLegacy,
                                         32u,OrderedWorkFault::None,true,true);
    };
    const auto sequential=run(false), fused=run(true);
    require(sequential.snapshot==fused.snapshot && fused.work_pauses && fused.ordered_birth_stage &&
        fused.ordered_new_stage, "adaptive ordered or suspended replay changed the sequential Page");
    const auto root=std::find_if(fused.snapshot.nodes.begin(),fused.snapshot.nodes.end(),[](const auto& node) {
        return node.key.facet_id==9u && node.key.level==0u;
    });
    require(root!=fused.snapshot.nodes.end() && root->kind==SurfacePaintHierarchyNodeKind::Mixed &&
        root->subdivision==SurfacePaintSubdivision::Trisect2, "later threshold replaced the first unresolved split");
    std::cout << "adaptive ordered exact logical_nodes=" << fused.snapshot.nodes.size()
        << " work_pauses=" << fused.work_pauses << " first_split=" << unsigned(root->subdivision) << '\n';
}

static void test_ordered64_brush_packet(GLuint program, GLuint publish_program)
{
    const auto oracle = probe_brush_suffix_cursor(program, publish_program, true,
        true, false, BrushTailMode::LiveLegacy, 64u);
    const auto ordered = probe_brush_suffix_cursor(program, publish_program, true,
        true, true, BrushTailMode::LiveLegacy, 64u);
    std::cout << "Ordered64Exact oracle_nodes=" << oracle.snapshot.nodes.size()
        << " ordered_nodes=" << ordered.snapshot.nodes.size() << " equal=" << (ordered.snapshot == oracle.snapshot)
        << " bit31=" << ordered.ordered_bit31 << " bit32=" << ordered.ordered_bit32
        << " bit63=" << ordered.ordered_bit63 << " high_birth_to_new=" << ordered.ordered_high_birth_to_new
        << " high_pending_stage1=" << ordered.ordered_high_pending_records[1]
        << " high_pending_stage2=" << ordered.ordered_high_pending_records[2]
        << " high_child_stage2=" << ordered.ordered_high_child_records[2] << '\n';
    require(ordered.snapshot == oracle.snapshot,
        "ordered64 WORK changed the complete canonical Page relative to identical single-step input");
    require(ordered.ordered_bit31 && ordered.ordered_bit32 && ordered.ordered_bit63 &&
        ordered.ordered_birth_stage && ordered.ordered_new_stage && ordered.ordered_mixed_mask &&
        ordered.birth_before_packet_end && ordered.ordered_high_pending_records[1] != 0u &&
        ordered.ordered_high_pending_records[2] != 0u && ordered.ordered_high_child_records[2] != 0u &&
        ordered.ordered_high_birth_to_new,
        "actual64 WORK must retain high-half predicates across the same cell birth-to-new continuation");
    require(ordered.tail_gpu_submissions < oracle.tail_gpu_submissions &&
        ordered.tail_visited_cells < oracle.tail_visited_cells,
        "ordered64 must reduce real submissions and visits relative to its exact single-step oracle");
}

// Test-local counterfactual: prove the rawbit6 negative detects removal
// of exactly its guard, then run the same negative against the original.
// No production shader file, normal program or application state is changed.
static void test_ordered64_rawbit6_guard(GLuint normal, GLuint publish_program)
{
    bool sensitive = false;
    {
        struct MutantProgram {
            GLuint program = 0u, shader = 0u;
            GLint previous = 0;
            MutantProgram() { glGetIntegerv(GL_CURRENT_PROGRAM, &previous); }
            ~MutantProgram() {
                glUseProgram(GLuint(previous));
                if (program) glDeleteProgram(program);
                if (shader) glDeleteShader(shader);
            }
        } mutant;
        GLint count = 0;
        glGetProgramiv(normal, GL_ATTACHED_SHADERS, &count);
        require(count == 1, "rawbit6 sensitivity needs the actual attached compute source");
        GLuint original = 0u;
        glGetAttachedShaders(normal, 1, nullptr, &original);
        GLint type = 0, length = 0;
        glGetShaderiv(original, GL_SHADER_TYPE, &type);
        glGetShaderiv(original, GL_SHADER_SOURCE_LENGTH, &length);
        require(type == GL_COMPUTE_SHADER && length > 1 && length <= 512 * 1024,
            "rawbit6 sensitivity bounded compute source");
        std::string text(size_t(length), char(0));
        GLsizei written = 0;
        glGetShaderSource(original, length, &written, text.data());
        require(written > 0 && written < length, "rawbit6 sensitivity actual source read");
        text.resize(size_t(written));
        const std::string clause = "(frontier.virtual_residency_and_progress & ~0x73fu) != 0u ||";
        const auto position = text.find(clause);
        require(position != std::string::npos && text.find(clause, position + clause.size()) == std::string::npos,
            "rawbit6 sensitivity must remove exactly one raw upper-bit guard");
        text.erase(position, clause.size());
        mutant.shader = glCreateShader(GL_COMPUTE_SHADER);
        require(mutant.shader != 0u, "rawbit6 sensitivity shader creation");
        const char* bytes = text.c_str();
        glShaderSource(mutant.shader, 1, &bytes, nullptr);
        glCompileShader(mutant.shader);
        GLint okay = GL_FALSE;
        glGetShaderiv(mutant.shader, GL_COMPILE_STATUS, &okay);
        require(okay == GL_TRUE, "rawbit6 sensitivity private shader compilation");
        mutant.program = glCreateProgram();
        require(mutant.program != 0u, "rawbit6 sensitivity program creation");
        glAttachShader(mutant.program, mutant.shader);
        glLinkProgram(mutant.program);
        glGetProgramiv(mutant.program, GL_LINK_STATUS, &okay);
        require(okay == GL_TRUE, "rawbit6 sensitivity private shader link");
        const GLint abi_location = glGetUniformLocation(mutant.program, "u_working_abi_version");
        GLuint abi = 0u;
        require(abi_location >= 0, "rawbit6 sensitivity ABI uniform must exist");
        glGetUniformuiv(mutant.program, abi_location, &abi);
        require(abi == kGpuPaintPersistentHierarchyWorkingAbiVersion && glGetError() == GL_NO_ERROR,
            "rawbit6 sensitivity keeps the same ABI16 initializer and interface");
        try {
            (void)probe_brush_suffix_cursor(mutant.program, publish_program, true,
                true, true, BrushTailMode::LiveLegacy, 64u, OrderedWorkFault::RawBit6);
        } catch (const std::runtime_error& error) {
            const std::string expected = "RAWBIT6_PACKED_REJECT_BEFORE_COW: malformed rawbit6 must reject before paint/COW mutation";
            if (error.what() != expected) throw;
            sensitive = true;
            std::cout << "Ordered64RawBit6 counterfactual_RED=1 exact_guard_removed=1 canonical_shader_unchanged=1\n";
        }
        require(sensitive, "rawbit6 negative must detect the private missing-guard counterfactual");
    } // Fresh fixture has unwound before its private program is deleted.
    (void)probe_brush_suffix_cursor(normal, publish_program, true,
        true, true, BrushTailMode::LiveLegacy, 64u, OrderedWorkFault::RawBit6);
    require(glGetError() == GL_NO_ERROR, "rawbit6 sensitivity pair GL cleanup");
    std::cout << "Ordered64RawBit6 canonical_GREEN=1 immutable_READY_source_history_preserved=1\n";
}

static void test_ordered_work_negative_controls(GLuint program, GLuint publish_program)
{
    // Four separate fresh real fixtures; rawbit6 sensitivity stays in its pair.
    for (const auto fault : {OrderedWorkFault::Stage3, OrderedWorkFault::Residency2,
            OrderedWorkFault::HighTail, OrderedWorkFault::StaleAbi15}) {
        const uint32_t width = fault == OrderedWorkFault::HighTail ? 32u : 64u;
        (void)probe_brush_suffix_cursor(program, publish_program, true,
            true, true, BrushTailMode::LiveLegacy, width, fault);
    }
    require(glGetError() == GL_NO_ERROR, "ordered WORK negative matrix GL cleanup");
}

// Use the real shader, fenced archive publication and receipt path. Only the
// CPU scheduling preference is injected; GPU data/receipts remain unmodified.
static void test_paged_store_patch_fallback_releases_predecessor(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt,
    GLuint program, GLuint publish_program, uint64_t fixture_external_bytes,
    const SurfacePaintHierarchySnapshot& expected_snapshot)
{
    const auto target = GpuPaintCanonicalPageBaseline::from_receipt(receipt, receipt->revision());
    const auto previous_archive = target.archive ? target.archive->checkpoint_base.lock() : nullptr;
    require(target.valid() && previous_archive &&
        !target.archive->checkpoint_changed_root_indices.empty(),
        "actual PagedStore fallback needs a genuine changed-root checkpoint successor");
    // This private factory header is copied from the verified terminal image;
    // it neither aliases nor mutates the runtime's public borrowed view.
    struct PrivateHeader {
        GLuint buffer = 0u;
        ~PrivateHeader() {
            if (buffer) {
                gpu_paint_track_buffer_retirement(buffer);
                glDeleteBuffers(1, &buffer);
            }
        }
    } header;
    glGenBuffers(1, &header.buffer);
    require(header.buffer != 0u, "PagedStore fallback private header name");
    glBindBuffer(GL_COPY_WRITE_BUFFER, header.buffer);
    glBufferData(GL_COPY_WRITE_BUFFER, sizeof(GpuPaintPersistentHierarchyGpuHeader), nullptr, GL_DYNAMIC_DRAW);
    gpu_paint_track_buffer_allocation("test.paged_fallback_factory_header", header.buffer,
        sizeof(GpuPaintPersistentHierarchyGpuHeader));
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
    glBindBuffer(GL_COPY_READ_BUFFER, runtime.ready.hierarchy.header_ssbo);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0,
        sizeof(GpuPaintPersistentHierarchyGpuHeader));
    auto predecessor = std::make_shared<GpuPaintWorkingPageCache>();
    require(predecessor->create(previous_archive, program, header.buffer),
        "actual PagedStore predecessor factory");
    const auto terminal_cache = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).cow_parent_page_cache;
    require(terminal_cache && predecessor->buffer != terminal_cache->buffer,
        "fallback predecessor must be an independent physical cache owner rather than a runtime alias");
    require(predecessor->prepare_draw(0u) != 0u && predecessor->uploaded_bytes != 0u,
        "actual predecessor needs uploaded payload to distinguish fresh from incremental reuse");
    const uint64_t predecessor_uploaded_bytes = predecessor->uploaded_bytes;
    const auto predecessor_buffer = predecessor->buffer;
    const std::weak_ptr<GpuPaintWorkingPageCache> weak_predecessor = predecessor;
    const uint32_t expected_blocks = std::min<uint32_t>(uint32_t(target.archive->blocks.size()),
        std::max(predecessor->cached_block_capacity, GpuPaintWorkingPageCache::capacity_blocks));
    const uint64_t cache_bytes = GpuPaintWorkingPageCache::estimate_resident_bytes(*target.archive, expected_blocks);
    const uint64_t local_bytes = sizeof(GpuPaintPersistentHierarchyGpuHeader) +
        uint64_t(target.root_count) * sizeof(uint32_t) + 20u + sizeof(GpuPaintArchivePage);
    const uint64_t base_bytes = sizeof(GpuPaintPersistentHierarchyGpuHeader) +
        sizeof(GpuPaintPersistentHierarchyRoot) + sizeof(GpuPaintSparseChildBlock) + sizeof(GpuPaintSparsePoolSlot);
    const uint64_t runtime_owned_bytes = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
    require(runtime_owned_bytes != UINT64_MAX,
        "actual caller requires a complete finite existing runtime ownership boundary");
    // owned_resident_bytes excludes its borrowed Phase-0 source. Count that
    // source once, plus Fixture's independent unused raw source, and keep the
    // runtime, predecessor, and private factory header alive through staging.
    const uint64_t external_bytes = runtime_owned_bytes + runtime.source.owner_resident_bytes +
        fixture_external_bytes + predecessor->resident_bytes + sizeof(GpuPaintPersistentHierarchyGpuHeader);
    const uint64_t persistent_peak = external_bytes + local_bytes + base_bytes + cache_bytes;
    const uint64_t patch_bytes = GpuPaintWorkingPageCache::incremental_scratch_bytes(*target.archive);
    const uint64_t gap_budget = persistent_peak + patch_bytes - 1u;
    uint64_t complete_peak = 0u;
    GLint64 driver_limit = 0;
    glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &driver_limit);
    require(patch_bytes == 1'572'864u && driver_limit > 0 &&
        !gpu_paint_working_cache_incremental_peak_fits(persistent_peak, patch_bytes,
            gap_budget, uint64_t(driver_limit), complete_peak) &&
        persistent_peak <= gap_budget && complete_peak == gap_budget + 1u,
        "actual caller budget must fit the complete fresh image and miss incremental patch by exactly one byte");
    GpuPaintPagedStoreResidencyRequest request;
    request.page_baseline = target;
    request.identity = target.compatibility_identity;
    request.revision = target.revision; request.root_count = target.root_count;
    request.default_state = target.default_state;
    request.working_program = program; request.publish_program = publish_program;
    request.external_resident_bytes = external_bytes; request.budget_bytes = gap_budget;
    request.reusable_page_cache = predecessor;
    auto staged = std::make_shared<GpuPaintPagedStoreResidency>();
    require(staged->stage(request), "actual caller must automatically fall back to fresh cache in the patch gap");
    wait_page_source(staged);
    const auto fresh = staged->page_cache_owner();
    require(fresh && fresh.get() != predecessor.get() && fresh->archive == target.archive &&
        fresh->cached_block_capacity == expected_blocks && fresh->uploaded_bytes == 0u &&
        staged->staged_page_baseline().receipt == receipt && staged->semantic_identity() == target.semantic_identity &&
        staged->resident_bytes() + external_bytes == persistent_peak && glIsBuffer(predecessor_buffer),
        "actual fresh caller must preserve capacity, Page identity and all charged residency while external predecessor is owned");
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
    glBindBuffer(GL_COPY_READ_BUFFER, fresh->buffer);
    std::vector<uint32_t> directory(target.root_count);
    glGetBufferSubData(GL_COPY_READ_BUFFER, 0, directory.size() * sizeof(uint32_t), directory.data());
    std::vector<GpuPaintArchiveNode> roots(target.archive->roots.size());
    glGetBufferSubData(GL_COPY_READ_BUFFER,
        (size_t(target.root_count) + fresh->root_capacity) * sizeof(uint32_t),
        roots.size() * sizeof(GpuPaintArchiveNode), roots.data());
    for (size_t i = 0u; i < roots.size(); ++i)
        require(directory[target.archive->roots[i].facet] == i && roots[i] == target.archive->roots[i].node,
            "actual fresh PagedStore GPU directory and changed/unchanged root colors must match the exact target archive");
    request.reusable_page_cache.reset();
    predecessor.reset();
    require(weak_predecessor.expired() && !glIsBuffer(predecessor_buffer) && glIsBuffer(fresh->buffer) &&
        staged->page_baseline().receipt == receipt && expected_snapshot == page_snapshot(staged->page_baseline().receipt),
        "fresh success must release the request predecessor lease while retaining the exact target Page");
    std::cout << "PagedStorePatchFallback runtime_owned_bytes=" << runtime_owned_bytes
        << " runtime_phase0_owner_bytes=" << runtime.source.owner_resident_bytes
        << " fixture_external_bytes=" << fixture_external_bytes << " total_external_bytes=" << external_bytes
        << " persistent_peak_bytes=" << persistent_peak << " patch_bytes=" << patch_bytes
        << " incremental_peak_bytes=" << complete_peak << " gap_budget_bytes=" << gap_budget
        << " selected_blocks=" << expected_blocks << " predecessor_uploaded_bytes=" << predecessor_uploaded_bytes
        << " fresh_uploaded_bytes=" << fresh->uploaded_bytes << " predecessor_expired=" << weak_predecessor.expired()
        << " exact_roots=" << roots.size() << '\n';
}

enum class CacheAdmissionProbe { None, Reference, RejectOwnedCache };
static SurfacePaintHierarchySnapshot test_checkpoint_resume_preference(
    GLuint program, GLuint publish_program, bool reduce_budget, bool compact_wire,
    bool scratch_pressure = false, bool repeated_facet = false, bool singleton_overflow_floor = false,
    CacheAdmissionProbe cache_probe = CacheAdmissionProbe::None)
{
    Fixture fixture(16u);
    auto& runtime = fixture.runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        16u, false, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    // Keep the independent-facet oracle explicit now that qualified mode 2
    // may fuse repeated facets. This fixture tests dependency singleton floors.
    if (repeated_facet) options.use_incremental_history_index = false;
    options.frontier_capacity = 1024u;
    options.cow_override_page_minimum_capacity = 65'536u;
    options.cow_override_page_initial_capacity = 262'144u;
    options.cow_override_page_max_capacity = 1'048'576u;
    options.archive_checkpoint_pages = 65'536u;
    const uint32_t first_prefix = compact_wire ? 2u : 1u;
    options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = first_prefix;
    auto source = default_page_source(program, publish_program, 16u, 0u, options);
    auto owner = source->canonical_store_owner();
    const auto original = owner->current_page_baseline();
    begin_page_runtime(runtime, source, 7u, options, program, report);
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    for (uint32_t i = 0u; i < 3u; ++i) {
        GpuPaintPersistentHierarchyWorkingSegment segment;
        segment.operation = GpuPaintWorkingOperation::Brush;
        auto& fp = segment.fixed_point;
        fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 2;
        fp.max_lod = 6; fp.coordinate_error_q = 8; fp.inside_proof_enabled = 1;
        fp.inside_radius_q = 392; fp.outside_radius_q = 408; fp.precision_edge_limit_q = 128;
        segment.coverage.coverage_radius_q = 400;
        GpuPaintSparseFixedPointRootGpuRecord root;
        root.facet_id = repeated_facet ? 0u : i; root.ax = -900; root.bx = 900; root.cy = 900;
        if (cache_probe != CacheAdmissionProbe::None && i != 0u) {
            // Future roots are proven interior and need no child page, so a
            // legitimate one-page COW window can isolate owned-cache cost.
            root.ax = -10; root.bx = 10; root.cy = 10;
        }
        segment.roots.push_back(root);
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 2u, 16u,
            wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
            "checkpoint-resume input");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!runtime.ready.publication_verified || runtime.ready.applied_segment_count != first_prefix) {
        require(std::chrono::steady_clock::now() < deadline, "checkpoint-resume first prefix timeout");
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
            1u, options, report), "checkpoint-resume first dispatch");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "checkpoint-resume first poll");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    require(runtime.ready.cow_override_page_count != 0u && runtime.ready.continuation_pending,
        "checkpoint-resume fixture must preserve a painted prefix and a pending suffix");
    const auto carried = gpu_paint_persistent_hierarchy_checkpoint_growth_preference(
        runtime.ready.cow_override_page_capacity, runtime.ready.cow_override_page_capacity + 1u,
        runtime.cow_override_page_capacity_hint, options.cow_override_page_max_capacity);
    require(carried == 524'288u, "checkpoint-resume fixture must request a larger child");
    runtime.cow_override_page_capacity_hint = carried;
    runtime.cow_checkpoint_required = true;
    runtime.checkpoint_admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::CowCapacity;
    check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
        1u, options, report), "checkpoint-resume archive start");
    do {
        require(std::chrono::steady_clock::now() < deadline, "checkpoint-resume archive timeout");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "checkpoint-resume archive poll");
        if (!report.cow_checkpoint_published) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (!report.cow_checkpoint_published);
    require(runtime.cow_override_page_capacity_hint == carried && runtime.cow_override_page_growth_floor == 0u &&
        runtime.ready.publication_verified && runtime.ready.cow_root_override_count == 0u &&
        runtime.ready.cow_override_page_count == 0u,
        "archive publication must retain the growth preference without turning it into a floor");
    require(runtime.continuation_segment_batch_limit == 0u,
        "verified advancing checkpoint must rearm Brush batching independently of wire retirement");
    if (compact_wire) {
        constexpr uint32_t removed = 1u;
        GpuPaintPersistentHierarchyWorkingWire suffix;
        GpuPaintPersistentHierarchyWorkingWireAppendState suffix_append;
        require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(wire, append,
            removed, 16u, suffix, suffix_append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
            "checkpoint-resume suffix input");
        const auto removed_roots = wire.segments[removed].root_offset;
        require(gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(runtime,
            wire, suffix, removed, removed_roots, 1u, report) == Status::Success,
            "checkpoint-resume wire rebase");
        wire = std::move(suffix);
        append = std::move(suffix_append);
        require(runtime.wire_base_segment_count == removed && runtime.ready.applied_segment_count == 1u,
            "checkpoint-resume compaction must retain an exact overlapping prefix in the next wire epoch");
    }
    options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 1u;
    const auto ready_header = runtime.ready.hierarchy.header_ssbo;
    const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
    const auto parent_cache = view.cow_parent_page_cache;
    // Host-only ancestor lifetime makes the genuine terminal checkpoint_base
    // observable for the public PagedStore fallback fixture; it leases no GL.
    const auto parent_archive = parent_cache ? parent_cache->archive : nullptr;
    const auto parent_buffer = parent_cache ? parent_cache->buffer : 0u;
    const auto prefix = runtime.ready.applied_segment_count;
    const auto wire_base = runtime.wire_base_segment_count;
    uint64_t accepted_hash = 0u;
    require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire,
        uint32_t(wire.segments.size()), accepted_hash), "checkpoint-resume accepted wire hash");
    const auto require_retained_prefix = [&] {
        uint64_t current_hash = 0u;
        require(runtime.ready.hierarchy.header_ssbo == ready_header && glIsBuffer(ready_header) &&
            parent_buffer && glIsBuffer(parent_buffer) &&
            runtime.ready.applied_segment_count == prefix && runtime.wire_base_segment_count == wire_base &&
            gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).cow_parent_page_cache == parent_cache &&
            owner->current_page_baseline().revision == original.revision &&
            gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire,
                uint32_t(wire.segments.size()), current_hash) && current_hash == accepted_hash,
            "frontier retry must retain exact READY, archived parent, accepted wire and owner baseline");
    };
    const GLuint retained_segment_buffer = runtime.segment_ssbo, retained_root_buffer = runtime.fixed_root_ssbo;
    const GLuint retained_head_buffer = runtime.history_facet_head_ssbo, retained_node_buffer = runtime.history_node_ssbo;
    const auto retained_uploaded_segments = runtime.uploaded_segment_count, retained_uploaded_roots = runtime.uploaded_root_count;
    const auto retained_history_segments = runtime.history_node_segment, retained_history_roots = runtime.history_node_root;
    const auto retained_history_next = runtime.history_node_next;
    const auto require_retained_gpu_input = [&] {
        require(runtime.segment_ssbo == retained_segment_buffer && runtime.fixed_root_ssbo == retained_root_buffer &&
            runtime.history_facet_head_ssbo == retained_head_buffer && runtime.history_node_ssbo == retained_node_buffer &&
            (!retained_segment_buffer || glIsBuffer(retained_segment_buffer)) &&
            (!retained_root_buffer || glIsBuffer(retained_root_buffer)) &&
            (!retained_head_buffer || glIsBuffer(retained_head_buffer)) &&
            (!retained_node_buffer || glIsBuffer(retained_node_buffer)) &&
            runtime.uploaded_segment_count == retained_uploaded_segments && runtime.uploaded_root_count == retained_uploaded_roots &&
            runtime.history_node_segment == retained_history_segments && runtime.history_node_root == retained_history_roots &&
            runtime.history_node_next == retained_history_next,
            "budget recovery must preserve the actual accepted GPU input prefix and complete CPU history arenas");
    };
    if (cache_probe != CacheAdmissionProbe::None) {
        require(parent_cache && parent_cache != source->page_cache_owner().get() && parent_cache->resident_bytes != 0u,
            "cache admission fixture must own a newly checkpointed physical parent");
        options.cow_override_page_minimum_capacity = options.cow_override_page_initial_capacity =
            options.cow_override_page_max_capacity = 1u;
        runtime.cow_override_page_capacity_hint = 1u;
        // The local root directory is priced from frontier capacity. Retain
        // room for all three accepted facets even though each new root is
        // wholly inside and the COW child-page window still needs only one.
        options.frontier_capacity = runtime.frontier_capacity_hint = 3u;
        if (cache_probe == CacheAdmissionProbe::RejectOwnedCache) {
            const auto scratch_budget = options.scratch_budget_bytes;
            const auto residency_budget = options.total_residency_budget_bytes;
            // Even an impossible one-byte grant cannot revoke accepted GPU
            // history. It may retire idle frontier/patch storage, then must
            // reject finitely while retaining the exact private prefix.
            options.scratch_budget_bytes = 1u;
            bool scratch_rejected = false;
            for (unsigned retry = 0u; retry < 3u && !scratch_rejected; ++retry) {
                const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                    1u, options, report);
                require((status == Status::Paused || status == Status::AdmissionRejected) &&
                    !runtime.candidate.dispatch_pending && report.cpu_gl_command_submit_us == 0u &&
                    !runtime.cow_checkpoint_required && !report.cow_checkpoint_requested,
                    "one-byte scratch denial must enqueue no GPU work or empty archive");
                scratch_rejected = status == Status::AdmissionRejected;
                require_retained_prefix(); require_retained_gpu_input();
            }
            require(scratch_rejected, "impossible scratch grant must terminate without rebuilding its accepted prefix");
            options.scratch_budget_bytes = scratch_budget;
            const auto cache_bytes = parent_cache->resident_bytes;
            // Independently price the retained checkpoint parent and both
            // planned child windows. Deriving only a gap from the admission
            // report itself would also pass if that report omitted the cache.
            const auto independently_priced_peak = [&]() -> uint64_t {
                require(parent_cache->buffer && glIsBuffer(parent_cache->buffer) &&
                    view.cow_parent_override_ssbo == parent_cache->buffer,
                    "owned-cache price requires the actual checkpoint parent buffer, not an unrelated allocation");
                GLint64 actual_cache_bytes = 0;
                glBindBuffer(GL_COPY_READ_BUFFER, parent_cache->buffer);
                glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &actual_cache_bytes);
                const auto error = glGetError();
                glBindBuffer(GL_COPY_READ_BUFFER, 0u);
                require(error == GL_NO_ERROR && actual_cache_bytes > 0 && uint64_t(actual_cache_bytes) == cache_bytes,
                    "owned-cache contract must match its actual GL allocation byte size");
                const uint64_t cow_bytes = uint64_t(runtime.source.root_count) * sizeof(uint32_t) +
                    uint64_t(report.cow_root_override_capacity) *
                        (sizeof(uint32_t) + sizeof(GpuPaintPersistentHierarchyRoot)) +
                    uint64_t(report.cow_override_page_capacity) *
                        (sizeof(GpuPaintSparseChildBlock) + sizeof(GpuPaintSparsePoolSlot));
                const uint64_t evidence_words = (uint64_t(report.cow_root_override_capacity) + 31u) / 32u +
                    (uint64_t(report.cow_override_page_capacity) + 31u) / 32u;
                const uint64_t evidence_bytes = std::max<uint64_t>(16u, evidence_words * sizeof(uint32_t));
                // A checkpoint parent owns one scalar header plus its one-word
                // dirty evidence allocation. The cache owns all parent pages.
                const uint64_t parent_metadata_bytes = sizeof(GpuPaintPersistentHierarchyGpuHeader) + 16u;
                require(report.phase0_owner_resident_bytes == runtime.source.owner_resident_bytes &&
                    view.owner_resident_bytes == runtime.source.owner_resident_bytes +
                        runtime.ready.hierarchy.resident_bytes + sizeof(GpuPaintPersistentHierarchyGpuHeader) + cache_bytes &&
                    report.cow_root_override_capacity > 0u && report.cow_override_page_capacity == 1u &&
                    report.cow_override_bytes == cow_bytes && report.page_dirty_bitmap_bytes == evidence_bytes &&
                    report.scratch_exact_bytes > 0u,
                    "owned-cache fixture must independently identify source, parent and bounded planned COW/evidence shape");
                const uint64_t expected_peak = runtime.source.owner_resident_bytes + parent_metadata_bytes +
                    uint64_t(actual_cache_bytes) + 2u *
                        (sizeof(GpuPaintPersistentHierarchyGpuHeader) + cow_bytes + evidence_bytes) + report.scratch_exact_bytes;
                require(report.total_residency_exact_bytes == expected_peak,
                    "OWNED_CACHE_RESIDENCY_ACCOUNTING_RED: actual cache and checkpoint parent must each enter exact peak once");
                return expected_peak;
            };
            options.total_residency_budget_bytes = 1u;
            // Probe the actual retained-prefix shape, then place the budget
            // strictly between omitted-cache and complete peaks. The previous
            // cache/2 choice depended on deleting all uploaded scratch first.
            bool probe_rejected = false;
            uint32_t residency_probe_calls = 0u;
            for (; residency_probe_calls < 3u && !probe_rejected; ++residency_probe_calls) {
                const auto measured = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire,
                    program, 1u, options, report);
                require((measured == Status::Paused || measured == Status::AdmissionRejected) &&
                    report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget &&
                    report.total_residency_exact_bytes > cache_bytes && cache_bytes > 1u &&
                    !runtime.candidate.dispatch_pending && report.cpu_gl_command_submit_us == 0u &&
                    !runtime.cow_checkpoint_required && !report.cow_checkpoint_requested,
                    "owned-cache residency probe must retain logical paint without GPU work or empty archives");
                // Residency may retire idle high-water input allocations. Its
                // immutable READY/parent/wire contract differs from Scratch,
                // whose accepted CPU/GPU arenas were checked above unchanged.
                require_retained_prefix();
                probe_rejected = measured == Status::AdmissionRejected;
            }
            require(probe_rejected, "owned-cache complete-peak probe must reject finitely within three preserving calls");
            const auto independent_complete_peak = independently_priced_peak();
            const auto omitted_peak = independent_complete_peak - cache_bytes;
            options.total_residency_budget_bytes = omitted_peak + cache_bytes / 2u;
            bool rejected = false;
            for (unsigned retry = 0u; retry < 3u && !rejected; ++retry) {
                const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire,
                    program, 1u, options, report);
                require(status == Status::Paused || status == Status::AdmissionRejected,
                    "owned-cache keeper cannot dispatch an unbudgeted private successor");
                rejected = status == Status::AdmissionRejected;
                require(!runtime.candidate.dispatch_pending && report.cpu_gl_command_submit_us == 0u &&
                    !runtime.cow_checkpoint_required && !report.cow_checkpoint_requested,
                    "owned-cache rejection must enqueue no GPU work or redundant empty archive");
                require_retained_prefix();
            }
            require(rejected && report.admission_reason ==
                    GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget &&
                report.total_residency_exact_bytes >= cache_bytes &&
                report.total_residency_exact_bytes - cache_bytes <= options.total_residency_budget_bytes &&
                options.total_residency_budget_bytes < report.total_residency_exact_bytes,
                "real budget gap must admit the former omitted-cache peak and reject the complete owned-cache peak");
            const auto verified_complete_peak = independently_priced_peak();
            std::cout << "OwnedCacheAdmission cache_bytes=" << cache_bytes
                << " independently_priced_complete_peak_bytes=" << verified_complete_peak
                << " finite_residency_probe_calls=" << residency_probe_calls
                << " omitted_cache_peak_bytes=" << report.total_residency_exact_bytes - cache_bytes
                << " complete_peak_bytes=" << report.total_residency_exact_bytes
                << " gap_budget_bytes=" << options.total_residency_budget_bytes << '\n';
            options.total_residency_budget_bytes = residency_budget;
        }
    }
    if (scratch_pressure) {
        // The cone log retained one already-materialized archive segment, so
        // overlap compaction cannot retire another wire record. Its empty
        // child plus a large inherited frontier used to request another empty
        // checkpoint on every retry rather than reduce the pending slice.
        require(prefix == 1u && runtime.ready.cow_root_override_count == 0u &&
            runtime.ready.cow_override_page_count == 0u,
            "scratch-pressure fixture must have an empty archived prefix");
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 2u;
        runtime.continuation_segment_batch_limit = 2u;
        runtime.frontier_capacity_hint = 8192u;
        // Preserve mandatory accepted arenas and leave 256 KiB for bounded
        // traversal/patch work. This still rejects the injected 8192 frontier;
        // an absolute 256 KiB grant cannot retain 1.5 MiB append chunks.
        const auto owned_bytes = [](GLuint buffer) -> uint64_t {
            if (!buffer) return 0u; // A retired/absent owner contributes no resident allocation.
            GLint64 bytes = 0;
            glBindBuffer(GL_COPY_READ_BUFFER, buffer);
            glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &bytes);
            const auto error = glGetError();
            if (bytes <= 0 || error != GL_NO_ERROR)
                std::cerr << "ScratchOwnedMeasurement buffer=" << buffer << " bytes=" << bytes << " gl_error=" << error << '\n';
            require(bytes > 0 && error == GL_NO_ERROR, "actual owned scratch buffer measurement");
            return uint64_t(bytes);
        };
        const auto head_bytes = owned_bytes(runtime.history_facet_head_ssbo);
        const auto control_bytes = owned_bytes(runtime.control_ssbo);
        const auto receipt_bytes = owned_bytes(runtime.completion_receipt_ssbo);
        const uint64_t fixed_input_bytes = owned_bytes(runtime.segment_ssbo) + owned_bytes(runtime.fixed_root_ssbo) +
            owned_bytes(runtime.history_node_ssbo) + head_bytes + control_bytes + receipt_bytes;
        // completion_receipt_header_ssbo is a borrowed image-header identity,
        // not owned scratch; checkpoint retirement may leave its name stale.
        const uint64_t required_heads = std::max<uint64_t>(16u, uint64_t(runtime.source.root_count) * sizeof(uint32_t));
        const uint64_t required_control = sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord);
        const uint64_t required_receipt = sizeof(GpuPaintPersistentHierarchyGpuHeader) +
            sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord);
        const uint64_t future_fixed_reserve = (required_heads > head_bytes ? required_heads - head_bytes : 0u) +
            (required_control > control_bytes ? required_control - control_bytes : 0u) +
            (required_receipt > receipt_bytes ? required_receipt - receipt_bytes : 0u);
        glBindBuffer(GL_COPY_READ_BUFFER, 0u);
        options.scratch_budget_bytes = fixed_input_bytes + future_fixed_reserve + (256ull << 10u);
        std::cout << "ScratchPrefixBudget resident_owned_prefix_bytes=" << fixed_input_bytes
            << " future_required_reserve_bytes=" << future_fixed_reserve
            << " transient_allowance_bytes=" << (256ull << 10u) << " budget=" << options.scratch_budget_bytes << '\n';
        bool frontier_recovered = false;
        for (unsigned retry = 0u; retry < 3u && !frontier_recovered; ++retry) {
            const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire,
                program, 1u, options, report);
            require(status == Status::Paused && !report.cow_checkpoint_requested &&
                !runtime.cow_checkpoint_required && !runtime.candidate.dispatch_pending && report.cpu_gl_command_submit_us == 0u,
                "idle seed reselection/frontier recovery must preserve the prefix without GPU work or an empty checkpoint");
            require_retained_prefix(); require_retained_gpu_input();
            frontier_recovered = runtime.frontier_capacity_hint < 8192u;
        }
        require(frontier_recovered &&
            runtime.continuation_segment_batch_limit >= 1u && runtime.continuation_segment_batch_limit <= 2u &&
            runtime.ready.hierarchy.header_ssbo == ready_header && glIsBuffer(ready_header) &&
            parent_buffer && glIsBuffer(parent_buffer) &&
            runtime.ready.applied_segment_count == prefix && runtime.wire_base_segment_count == wire_base &&
            gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).cow_parent_page_cache == parent_cache &&
            owner->current_page_baseline().revision == original.revision &&
            report.checkpoint_recovery_selected_peak_bytes > 0u &&
            report.checkpoint_recovery_selected_peak_bytes <= options.total_residency_budget_bytes,
            "empty archived prefix must fit budget by shrinking its idle frontier while preserving the accepted slice/prefix");
        require_retained_prefix(); require_retained_gpu_input();
    }
    if (singleton_overflow_floor) {
        require(repeated_facet && !scratch_pressure,
            "known-singleton frontier fixture needs an independent repeated-facet stroke");
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 2u;
        runtime.continuation_segment_batch_limit = 2u;
        options.frontier_capacity = 1u;
        runtime.frontier_capacity_hint = 1u;
        const auto grown_before = runtime.frontier_capacity_grow_count;
        while (runtime.frontier_capacity_grow_count == grown_before) {
            require(std::chrono::steady_clock::now() < deadline, "real singleton frontier overflow timeout");
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                1u, options, report), "singleton overflow dispatch");
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "singleton overflow poll");
            require_retained_prefix();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(report.slice_segment_count == 1u &&
            (report.overflow_flags & kGpuPaintPersistentHierarchyWorkingOverflowFrontier) != 0u &&
            runtime.frontier_capacity_hint > 1u && !runtime.candidate.dispatch_pending,
            "known frontier floor must originate from a real GPU overflow in a singleton slice");
        const auto observed_frontier = runtime.frontier_capacity_hint;
        const auto scratch_budget = options.scratch_budget_bytes;
        options.frontier_capacity = 1024u;
        options.scratch_budget_bytes = 256ull << 10u;
        bool rejected = false;
        for (unsigned retry = 0u; retry < 3u && !rejected; ++retry) {
            const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire,
                program, 1u, options, report);
            require(status == Status::Paused || status == Status::AdmissionRejected,
                "a known singleton floor that exceeds the budget cannot dispatch a smaller frontier");
            rejected = status == Status::AdmissionRejected;
            require(runtime.frontier_capacity_hint == observed_frontier &&
                runtime.frontier_capacity_grow_count == grown_before + 1u &&
                !runtime.candidate.dispatch_pending && !runtime.cow_checkpoint_required &&
                runtime.cow_checkpoint_count == 1u && !report.cow_checkpoint_requested,
                "dependency truncation cannot revoke the same singleton's observed frontier requirement");
            require_retained_prefix();
        }
        require(rejected, "same singleton budget pressure must terminate after real scratch release, not pause forever");
        options.scratch_budget_bytes = scratch_budget;
    }
    if (reduce_budget) {
        options.total_residency_budget_bytes = 64ull << 20u;
        const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire,
            program, 1u, options, report);
        require(status == Status::Paused && report.initial_capacity_rebalanced &&
            runtime.cow_override_page_capacity_hint == report.initial_cow_selected_page_capacity &&
            runtime.cow_override_page_capacity_hint >= options.cow_override_page_minimum_capacity &&
            runtime.cow_override_page_capacity_hint < carried &&
            runtime.ready.hierarchy.header_ssbo == ready_header && glIsBuffer(ready_header) &&
            parent_buffer && glIsBuffer(parent_buffer) && !runtime.candidate.dispatch_pending &&
            runtime.ready.applied_segment_count == prefix && runtime.wire_base_segment_count == wire_base &&
            report.applied_segment_count == prefix &&
            gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).cow_parent_page_cache == parent_cache &&
            owner->current_page_baseline().revision == original.revision,
            "budget downgrade must retain the exact archived paint, READY and parent before retry");
    }
    uint32_t suffix_scheduled_batches = 0u;
    do {
        require(std::chrono::steady_clock::now() < deadline, "checkpoint-resume suffix timeout");
        const bool previously_pending = runtime.candidate.dispatch_pending;
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
            1u, options, report), "checkpoint-resume suffix dispatch");
        if (scratch_pressure && !previously_pending && runtime.candidate.dispatch_pending)
            require(++suffix_scheduled_batches <= 32u && report.scratch_bytes > 0u &&
                report.scratch_bytes <= options.scratch_budget_bytes && report.total_residency_bytes > 0u &&
                report.total_residency_bytes <= options.total_residency_budget_bytes,
                "scratch-pressure suffix must make bounded GPU progress within actual positive allocation budgets");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "checkpoint-resume suffix poll");
        if (scratch_pressure)
            require(!report.cow_checkpoint_requested && runtime.cow_checkpoint_count == 1u,
                "scratch recovery must not seal redundant empty checkpoints");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
        runtime.ready.applied_segment_count != wire.segments.size() || runtime.candidate.dispatch_pending);
    const auto receipt = seal_page_result(runtime, wire, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::Brush);
    const auto snapshot = page_snapshot(receipt);
    if (cache_probe == CacheAdmissionProbe::Reference) {
        require(parent_archive && fixture.source.header_ssbo != runtime.source.header_ssbo &&
            fixture.source.root_ssbo != runtime.source.root_ssbo &&
            fixture.source.child_block_ssbo != runtime.source.child_block_ssbo &&
            fixture.source.pool_slot_ssbo != runtime.source.pool_slot_ssbo &&
            glIsBuffer(fixture.source.header_ssbo) && glIsBuffer(fixture.source.root_ssbo) &&
            glIsBuffer(fixture.source.child_block_ssbo) && glIsBuffer(fixture.source.pool_slot_ssbo),
            "external Fixture source must be physically independent of the runtime Phase-0 owner");
        test_paged_store_patch_fallback_releases_predecessor(runtime, receipt, program, publish_program,
            fixture.source.owner_resident_bytes, snapshot);
    }
    if (cache_probe != CacheAdmissionProbe::None) {
        publish_page_result(owner, receipt);
        const auto painted = owner->current_page_baseline();
        GpuPaintCanonicalStoreHistoryPreflight history;
        GpuPaintCanonicalPageBaseline target;
        GpuPaintCanonicalStoreShadowReport history_report;
        require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
            history, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            target.semantic_identity == original.semantic_identity &&
            owner->commit_history_transition(history, history_report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
            "owned-cache budget recovery Undo must restore the exact original");
        require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
            history, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            target.semantic_identity == painted.semantic_identity &&
            owner->commit_history_transition(history, history_report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
            owner->current_page_baseline().receipt == receipt,
            "owned-cache Redo must restore the exact receipt after a valid parent replacement");
        const auto terminal_cache = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).cow_parent_page_cache;
        require(terminal_cache && glIsBuffer(terminal_cache->buffer),
            "owned-cache recovery must leave the current verified terminal parent alive");
    }
    return snapshot;
}

#include "ConePenupMeshReplay.hpp"
#include "BrushPageFillReplay.hpp"
#include "CpuSparsePageReplay.hpp"
#include "HeightTriangleReplay.hpp"
#include "page_hover/PageParentRenderReplay.hpp"
#include "HeightPrivateScratchReplay.hpp"
#include "ClippedFillReplay.hpp"
#include "ImportedOriginHistoryReplay.hpp"
#include "ActualImportedOriginHistoryReplay.hpp"
#include "ActualSourceCameraReplay.ipp"
#include "RegionSpanPerformanceReplay.hpp"
#include "LargeBrushPerformanceReplay.hpp"
#include "ActualLargeBrushReplay.hpp"
#include "CurrentPageLargeCostReplay.hpp"
#include "OriginalPagePredicateCostReplay.hpp"
#include "ActualLargeHeightEraseReplay.hpp"

namespace {
constexpr uint32_t copy_birth_schema = 0x43420001u;
struct CopyBirthFrozenReceipt {
    GpuPaintPersistentHierarchyGpuHeader header;
    GpuPaintPersistentHierarchyWorkingControlGpuRecord control;
    std::array<uint32_t, 4> tail{};
};
static_assert(offsetof(CopyBirthFrozenReceipt, tail) == 192u);
static_assert(sizeof(CopyBirthFrozenReceipt) == 208u);

template<class T> T copy_birth_read(GLuint buffer, GLintptr offset = 0)
{
    T value{};
    GLint saved = 0;
    glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &saved);
    glBindBuffer(GL_COPY_READ_BUFFER, buffer);
    glGetBufferSubData(GL_COPY_READ_BUFFER, offset, sizeof(value), &value);
    glBindBuffer(GL_COPY_READ_BUFFER, GLuint(saved));
    require(glGetError() == GL_NO_ERROR, "copy/birth independent frozen read");
    return value;
}

uint64_t copy_birth_buffer_size(GLuint buffer)
{
    GLint saved = 0;
    GLint64 bytes = 0;
    glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &saved);
    glBindBuffer(GL_COPY_READ_BUFFER, buffer);
    glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &bytes);
    glBindBuffer(GL_COPY_READ_BUFFER, GLuint(saved));
    require(bytes > 0 && glGetError() == GL_NO_ERROR, "copy/birth actual GL buffer size");
    return uint64_t(bytes);
}

GLint copy_birth_linked_control_bytes(GLuint program)
{
    const GLuint index = glGetProgramResourceIndex(program, GL_SHADER_STORAGE_BLOCK, "ControlBuffer");
    require(index != GL_INVALID_INDEX, "copy/birth linked ControlBuffer missing");
    const GLenum property = GL_BUFFER_DATA_SIZE;
    GLint bytes = 0;
    glGetProgramResourceiv(program, GL_SHADER_STORAGE_BLOCK, index, 1, &property, 1, nullptr, &bytes);
    require(glGetError() == GL_NO_ERROR, "copy/birth linked block layout query");
    return bytes;
}

GLuint copy_birth_compile_program(GLuint normal)
{
    GLint count = 0;
    glGetProgramiv(normal, GL_ATTACHED_SHADERS, &count);
    require(count == 1, "copy/birth needs the actual attached work compute shader");
    GLuint original = 0;
    glGetAttachedShaders(normal, 1, nullptr, &original);
    GLint type = 0, length = 0;
    glGetShaderiv(original, GL_SHADER_TYPE, &type);
    glGetShaderiv(original, GL_SHADER_SOURCE_LENGTH, &length);
    require(type == GL_COMPUTE_SHADER && length > 1, "copy/birth original compute source");
    std::string text(size_t(length), '\0');
    GLsizei written = 0;
    glGetShaderSource(original, length, &written, text.data());
    text.resize(size_t(written));
    require(text.find("#version") == 0 && text.find('\n') != std::string::npos,
        "copy/birth source version must precede diagnostic define");
    text.insert(text.find('\n') + 1u, "#define GPU_PAINT_COPY_BIRTH_DIAGNOSTIC\n");
    const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    const char* source = text.c_str();
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint okay = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &okay);
    if (!okay) {
        std::array<char, 8192> message{};
        glGetShaderInfoLog(shader, GLsizei(message.size()), nullptr, message.data());
        glDeleteShader(shader);
        throw std::runtime_error(message.data());
    }
    const GLuint result = glCreateProgram();
    glAttachShader(result, shader);
    glLinkProgram(result);
    glDeleteShader(shader);
    glGetProgramiv(result, GL_LINK_STATUS, &okay);
    if (!okay) {
        std::array<char, 8192> message{};
        glGetProgramInfoLog(result, GLsizei(message.size()), nullptr, message.data());
        glDeleteProgram(result);
        throw std::runtime_error(message.data());
    }
    return result;
}

SurfacePaintHierarchySnapshot copy_birth_literal_snapshot(bool mixed, bool edited, bool second = false)
{
    SurfacePaintHierarchySnapshot snapshot;
    if (!mixed && !edited) return snapshot;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    const auto root = surface_paint_root_cell_key(0u);
    nodes.push_back({root, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
    for (uint32_t child = 0; child != 4; ++child) {
        SurfacePaintCellKey key;
        require(surface_paint_child_cell_key(root, SurfacePaintChild(child), key), "copy/birth literal child key");
        const uint32_t state = edited && child == 0 ? 9u : second && child == 1 ? 10u : mixed ? child + 1u : 0u;
        nodes.push_back({key, SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(state)});
    }
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    return snapshot;
}

std::array<uint32_t, 4> copy_birth_ready_children(const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
    require(view.cow_override_ssbo != 0 && view.root_count == 1, "copy/birth one-root READY image");
    const auto index = copy_birth_read<uint32_t>(view.cow_override_ssbo);
    require(index < view.cow_root_override_capacity, "copy/birth READY root directory");
    const uint64_t root_word = 1u + view.cow_root_override_capacity + uint64_t(index) * 4u;
    const auto node = copy_birth_read<std::array<uint32_t, 4>>(view.cow_override_ssbo, GLintptr(root_word * 4u));
    require((node[1] & 7u) == 3u && node[2] >= view.cow_base_page_capacity &&
        node[2] - view.cow_base_page_capacity < view.cow_override_page_capacity, "copy/birth READY Mixed page");
    const uint64_t page_word = 1u + uint64_t(view.cow_root_override_capacity) * 5u +
        uint64_t(node[2] - view.cow_base_page_capacity) * 20u;
    const auto page = copy_birth_read<std::array<uint32_t, 20>>(view.cow_override_ssbo, GLintptr(page_word * 4u));
    require(page[17] == node[3] && (page[18] & 7u) == 3u && page[19] == 0,
        "copy/birth actual READY page generation");
    std::array<uint32_t, 4> states{};
    for (uint32_t c = 0; c != 4; ++c) {
        require((page[c * 4u + 1u] & 7u) == 1u && page[c * 4u + 2u] == UINT32_MAX &&
            page[c * 4u + 3u] == 0, "copy/birth oracle unexpectedly refined below one level");
        states[c] = page[c * 4u];
    }
    return states;
}

GpuPaintArchivePage copy_birth_source_gpu_page(const GpuPaintPersistentHierarchyGlView& view,
    const GpuPaintWorkingPageArchive& archive, uint32_t address)
{
    const auto* cache = view.cow_parent_page_cache;
    require(cache && cache->buffer && address >= archive.source_page_capacity,
        "copy/birth immutable source GPU Page cache");
    const uint32_t local = address - archive.source_page_capacity;
    const uint64_t map = uint64_t(archive.source_root_count) + uint64_t(cache->root_capacity) * 5u;
    const auto slot = copy_birth_read<uint32_t>(cache->buffer,
        GLintptr((map + local / kGpuPaintArchivePagesPerBlock) * 4u));
    require(slot < cache->cached_block_capacity, "copy/birth source Page is not actually resident");
    const uint64_t word = map + cache->block_directory_capacity + uint64_t(slot) * kGpuPaintArchiveBlockWords +
        uint64_t(local % kGpuPaintArchivePagesPerBlock) * 20u;
    return copy_birth_read<GpuPaintArchivePage>(cache->buffer, GLintptr(word * 4u));
}

enum class CopyBirthFault { None, LiveTail, Schema, Wrap, Reserved, Count };
struct CopyBirthOracleResult {
    SurfacePaintHierarchySnapshot snapshot;
    std::array<uint32_t, 4> first_children{};
    uint64_t owned_bytes = 0;
};

CopyBirthOracleResult copy_birth_region_oracle(GLuint program, GLuint wrong_program, GLuint publish,
    bool mixed, GpuPaintWorkingDiagnosticVariant variant, CopyBirthFault fault = CopyBirthFault::None,
    bool second_dispatch = false, bool cancel_first = false, bool check_pairing = false)
{
    const bool diagnostic = variant == GpuPaintWorkingDiagnosticVariant::CopyBirthV1;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        1u, true, kGpuPaintMemoryFallbackBudgetBytes, false, true, false);
    options.diagnostic_variant = variant;
    options.archive_checkpoint_pages = UINT32_MAX;
    options.frontier_capacity = 32u;
    options.cow_override_page_initial_capacity = options.cow_override_page_minimum_capacity =
        options.cow_override_page_max_capacity = 8u;
    // The second cumulative edit replays from the immutable shared baseline.
    // Admit its two descriptors in one bounded physical dispatch, not a retry.
    options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = second_dispatch ? 2u : 1u;
    const auto original_snapshot = copy_birth_literal_snapshot(mixed, false);
    std::shared_ptr<GpuPaintPagedStoreResidency> paged;
    if (!mixed) paged = default_page_source(program, publish, 1u, 0u, options);
    else {
        SurfacePaintSparseStructuralSnapshotReceipt verified;
        require(SurfacePaintSparseStructuralSnapshotReceipt::validate(original_snapshot, verified), "copy/birth literal source grammar");
        SurfacePaintRevision revision;
        revision.mesh_revision = revision.domain_revision = revision.commit_revision = 1u;
        SurfacePaintSparseStructuralStore store;
        require(SurfacePaintSparseStructuralStore::build_shared_verified(revision, 16u, verified.hierarchy_shared(),
            verified.identity(), store) == SurfacePaintSparseStructuralStoreStatus::Applied, "copy/birth literal Mixed Store");
        GpuPaintPagedStoreResidencyRequest request;
        request.receipt = store.snapshot_receipt(); request.revision = revision; request.identity = store.identity();
        request.root_count = 1u; request.default_state = SurfacePaintState::Unpainted;
        request.working_program = program; request.publish_program = publish;
        request.budget_bytes = options.total_residency_budget_bytes;
        paged = std::make_shared<GpuPaintPagedStoreResidency>();
        require(paged->stage(request), "copy/birth literal Mixed Page stage");
        wait_page_source(paged);
    }
    const auto original = paged->page_baseline();
    const auto source_archive = original.archive;
    require(original.valid() && source_archive != nullptr, "copy/birth immutable source Page baseline");
    std::array<uint32_t, 4> source_node{};
    GpuPaintArchivePage source_page{};
    if (mixed) {
        const auto* root = source_archive->root(0u);
        require(root && source_archive->read_page(root->node[2], source_page), "copy/birth actual immutable source Page");
        source_node = root->node;
        require(source_page[17] == source_node[3], "copy/birth immutable source generation");
        for (uint32_t c = 0; c != 4; ++c) require(source_page[c * 4u] == c + 1u, "copy/birth source literal siblings");
        require(paged->view().cow_parent_page_cache && paged->view().cow_parent_page_cache->prepare_draw(0u) == 1u,
            "copy/birth source Page prewarm");
        require(copy_birth_source_gpu_page(paged->view(), *source_archive, source_node[2]) == source_page,
            "copy/birth actual source GPU bytes differ before refinement");
    }
    Fixture fixture(1u);
    auto& runtime = fixture.runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime, paged, 700u, options, program, report);
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    const auto add_edit = [&](uint32_t child, uint32_t state) {
        SurfacePaintCellKey key;
        require(surface_paint_child_cell_key(surface_paint_root_cell_key(0u), SurfacePaintChild(child), key), "copy/birth edit key");
        GpuPaintRegionEdit edit;
        edit.base_revision = original.revision; edit.cells = {{key, state}};
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
        require(gpu_paint_build_region_segments(edit, 1u, segments, 1u) && segments.size() == 1,
            "copy/birth exactly one RegionCells descriptor");
        require(gpu_paint_append_persistent_hierarchy_working_wire(segments.front(), 9u, 1u, wire,
            append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success, "copy/birth actual edit wire");
    };
    add_edit(0u, 9u);
    if (check_pairing) {
        const auto ready_header = runtime.ready.hierarchy.header_ssbo;
        const auto owned = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
        const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, wrong_program, 1u, options, report);
        require(status != Status::Success && status != Status::Pending && status != Status::Paused &&
            status != Status::Busy && !runtime.candidate.dispatch_pending &&
            runtime.ready.hierarchy.header_ssbo == ready_header &&
            gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == owned,
            "copy/birth wrong linked layout must reject before dispatch without replacing READY");
    }
    const auto dispatch = [&](uint64_t serial) {
        require(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, serial, options, report) ==
            Status::Success && runtime.candidate.dispatch_pending, "copy/birth intended single physical refinement");
    };
    if (cancel_first) {
        dispatch(1u);
        const auto control = runtime.control_ssbo, receipt = runtime.completion_receipt_ssbo;
        const auto incarnation = runtime.observation_incarnation;
        require(gpu_paint_persistent_hierarchy_working_release(runtime) && !glIsBuffer(control) &&
            !glIsBuffer(receipt) && gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == 0u &&
            paged->page_baseline().semantic_identity == original.semantic_identity,
            "copy/birth cancellation must release pending private evidence and preserve source");
        begin_page_runtime(runtime, paged, 701u, options, program, report);
        require(runtime.observation_incarnation != incarnation, "copy/birth rebegin reused a canceled receipt incarnation");
    }
    CopyBirthOracleResult result;
    GLuint first_control = 0, first_receipt = 0;
    for (uint32_t pass = 0; pass != (second_dispatch ? 2u : 1u); ++pass) {
        if (pass) add_edit(1u, 10u);
        dispatch(pass + 1u);
        require(copy_birth_buffer_size(runtime.control_ssbo) == (diagnostic ? 112u : 96u) &&
            copy_birth_buffer_size(runtime.completion_receipt_ssbo) == (diagnostic ? 208u : 192u),
            "copy/birth exact normal/private diagnostic GPU allocations");
        if (!pass) {
            first_control = runtime.control_ssbo; first_receipt = runtime.completion_receipt_ssbo;
            result.owned_bytes = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
        } else require(runtime.control_ssbo == first_control && runtime.completion_receipt_ssbo == first_receipt,
            "copy/birth reset must reuse live scratch rather than replace it");
        // This test-only read completes the already queued copy. Ordinary poll
        // must consume it, never the subsequently poisoned LIVE control tail.
        CopyBirthFrozenReceipt frozen{};
        GLint saved = 0;
        glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &saved);
        glBindBuffer(GL_COPY_READ_BUFFER, runtime.completion_receipt_ssbo);
        glGetBufferSubData(GL_COPY_READ_BUFFER, 0, diagnostic ? 208u : 192u, &frozen);
        glBindBuffer(GL_COPY_READ_BUFFER, GLuint(saved));
        require(glGetError() == GL_NO_ERROR && frozen.control.overflow_flags == 0u &&
            frozen.control.error_flags == 0u, "copy/birth clean frozen refinement receipt");
        if (!pass) require(frozen.control.allocation_count == 1u, "copy/birth literal oracle must allocate exactly one Page");
        if (diagnostic) {
            require(frozen.tail[1] == 0u && frozen.tail[2] == copy_birth_schema && frozen.tail[3] == 0u &&
                frozen.tail[0] <= frozen.control.allocation_count, "copy/birth dispatch must reset all private tail words");
            if (!pass) require(frozen.tail[0] == (mixed ? 1u : 0u), "copy/birth literal inherited-copy oracle");
            if (!pass && fault != CopyBirthFault::None) {
                auto poison = frozen.tail;
                if (fault == CopyBirthFault::LiveTail) poison = {UINT32_MAX, 1u, 0u, 1u};
                if (fault == CopyBirthFault::Schema) poison[2] ^= 1u;
                if (fault == CopyBirthFault::Wrap) poison[1] = 1u;
                if (fault == CopyBirthFault::Reserved) poison[3] = 1u;
                if (fault == CopyBirthFault::Count) poison[0] = frozen.control.allocation_count + 1u;
                glBindBuffer(GL_COPY_WRITE_BUFFER, fault == CopyBirthFault::LiveTail ? runtime.control_ssbo : runtime.completion_receipt_ssbo);
                glBufferSubData(GL_COPY_WRITE_BUFFER, fault == CopyBirthFault::LiveTail ? 96u : 192u, 16u, poison.data());
                glBindBuffer(GL_COPY_WRITE_BUFFER, 0u);
                require(glGetError() == GL_NO_ERROR, "copy/birth test poison upload");
            }
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        uint32_t observations = 0;
        while (runtime.candidate.dispatch_pending) {
            require(std::chrono::steady_clock::now() < deadline, "copy/birth production poll timeout");
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "copy/birth poll");
            if (report.copy_birth_diagnostic_observed) {
                ++observations;
                const bool malformed = !pass && fault != CopyBirthFault::None && fault != CopyBirthFault::LiveTail;
                require(report.copy_birth_diagnostic_valid == !malformed, "copy/birth malformed measurement must be unknown");
                if (!malformed) require(report.accounted_inherited_copy_events == frozen.tail[0] &&
                    report.accounted_uniform_birth_events + report.accounted_inherited_copy_events == frozen.control.allocation_count,
                    "copy/birth report must derive C/B from the same frozen dispatch");
            }
            if (runtime.candidate.dispatch_pending) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const bool single_refinement_complete = observations == (diagnostic ? 1u : 0u) &&
            runtime.ready.publication_verified && runtime.ready.update_serial == pass + 1u &&
            runtime.ready.applied_segment_count == wire.segments.size() && !runtime.ready.continuation_pending;
        if (!single_refinement_complete) {
            std::cerr << "copy/birth completion context variant=" << uint32_t(variant)
                << " mixed=" << mixed << " pass=" << pass << " observations=" << observations
                << " publication_verified=" << runtime.ready.publication_verified
                << " ready_serial=" << runtime.ready.update_serial
                << " ready_applied=" << runtime.ready.applied_segment_count << " wire_size=" << wire.segments.size()
                << " ready_continuation=" << runtime.ready.continuation_pending
                << " ready_work_continuation=" << runtime.ready.work_continuation_pending
                << " candidate_continuation=" << runtime.candidate.continuation_pending
                << " candidate_work_continuation=" << runtime.candidate.work_continuation_pending
                << " report_status=" << uint32_t(report.status) << '\n';
        }
        require(single_refinement_complete, "copy/birth single refinement must complete without retry or WORK");
        const std::array<uint32_t, 4> expected{9u, pass ? 10u : mixed ? 2u : 0u, mixed ? 3u : 0u, mixed ? 4u : 0u};
        const auto actual = copy_birth_ready_children(runtime);
        require(actual == expected, "copy/birth actual READY children differ from literal oracle");
        if (!pass) result.first_children = actual;
    }
    const auto receipt = seal_page_result(runtime, wire, program, options, paged->canonical_store_owner(),
        GpuPaintCanonicalPageAuthorityOperation::RegionCells, second_dispatch ? 2u : 1u);
    result.snapshot = page_snapshot(receipt);
    require(result.snapshot == copy_birth_literal_snapshot(mixed, true, second_dispatch),
        "copy/birth final Page must equal the independent categorical tree");
    require(paged->page_baseline().semantic_identity == original.semantic_identity &&
        paged->page_baseline().revision == original.revision, "copy/birth diagnostic published over its immutable source");
    if (mixed) {
        GpuPaintArchivePage after{};
        require(source_archive->root(0u)->node == source_node && source_archive->read_page(source_node[2], after) &&
            after == source_page && paged->receipt() && paged->receipt()->snapshot() == original_snapshot &&
            copy_birth_source_gpu_page(paged->view(), *source_archive, source_node[2]) == source_page,
            "copy/birth edited an immutable CPU/GPU source Page, generation or siblings");
    }
    const auto control = runtime.control_ssbo, completion = runtime.completion_receipt_ssbo;
    require(gpu_paint_persistent_hierarchy_working_release(runtime) && !glIsBuffer(control) && !glIsBuffer(completion) &&
        gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == 0u,
        "copy/birth release must retire complete selected layouts exactly once");
    return result;
}

// OUT-only candidate. First execution must distinguish a setup failure from
// the final SEALED_BRUSH_RUNTIME_COPYLESS_RED; nothing has been run here.
static void test_sealed_brush_runtime_copyless(GLuint program, GLuint publish_program)
{
    struct Result {
        SurfacePaintHierarchySnapshot snapshot;
        GpuPaintPageSemanticIdentityV2 page;
        uint32_t touched_blocks = 0u;
        uint64_t copied_inherited_pages = 0u;
    };
    const uint64_t ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        const auto run = [&](bool sealing, bool tight_budget = false) {
            constexpr uint32_t facets = 3u, source_pages = 1u, block_count = 193u;
            constexpr std::array<uint32_t, facets> counts{{80u, 80u, 33u}};
            const auto mixed_node = [](uint32_t slot) { return GpuPaintArchiveNode{{255u, 3u, slot, 7u}}; };
            auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted, source_pages);
            require(bool(origin), "runtime layout source origin");
            std::vector<GpuPaintArchiveInput> inputs;
            std::array<GpuPaintArchivePage, block_count> source_words{};
            uint32_t base_block = 0u;
            for (uint32_t facet = 0u; facet < facets; ++facet) {
                for (uint32_t local = 0u; local < counts[facet]; ++local) {
                    GpuPaintArchiveInput part;
                    part.base_page_capacity = source_pages + (base_block + local) * kGpuPaintArchivePagesPerBlock;
                    GpuPaintArchivePage words{};
                    for (uint32_t child = 0u; child < 4u; ++child) {
                        const uint32_t ordinal = local * 4u + 1u + child;
                        const auto node = ordinal < counts[facet] ? mixed_node(source_pages +
                            (base_block + ordinal) * kGpuPaintArchivePagesPerBlock) :
                            GpuPaintArchiveNode{{child + 1u, 1u, UINT32_MAX, 0u}};
                        std::copy(node.begin(), node.end(), words.begin() + child * 4u);
                    }
                    words[16u] = UINT32_MAX; words[17u] = 7u; words[18u] = 3u;
                    source_words[base_block + local] = words;
                    part.pages.push_back(words);
                    if (local == 0u) { part.facets = {facet}; part.roots = {mixed_node(part.base_page_capacity)}; }
                    inputs.push_back(std::move(part));
                }
                base_block += counts[facet];
            }
            GpuPaintArchivePrepareOptions archive_options;
            archive_options.addressing = GpuPaintArchiveAddressing::BlockPaged;
            archive_options.stable_page_addresses = true;
            const auto captured = GpuPaintWorkingPageArchive::prepare(origin, facets, source_pages,
                std::move(inputs), archive_options);
            require(captured && captured->roots.size() == facets, "runtime layout captured scatter source");
            GpuPaintArchiveInput retain;
            retain.base_page_capacity = source_pages + captured->page_capacity();
            for (uint32_t facet = 0u; facet < facets; ++facet) {
                retain.facets.push_back(facet);
                retain.roots.push_back(captured->root(facet)->node);
            }
            GpuPaintArchivePrepareOptions finalized;
            finalized.addressing = GpuPaintArchiveAddressing::BlockPaged;
            const auto source_archive = GpuPaintWorkingPageArchive::prepare(captured, facets, source_pages,
                {retain}, finalized);
            require(source_archive && source_archive->blocks.size() == block_count &&
                source_archive->max_root_block_references == 80u && source_archive->stable_page_end == 0u &&
                source_archive->compacted_inherited_pages == 0u && source_archive->page_visit_counts_valid &&
                source_archive->page_semantic_tree->identity.valid() &&
                source_archive->page_semantic_tree->identity.logical_node_count == 775u,
                "runtime layout needs the real193-block shallow mixed source");
            for (uint32_t facet = 0u; facet < facets; ++facet)
                require(source_archive->root(facet) && source_archive->root(facet)->blocks &&
                    source_archive->root(facet)->blocks->size() == counts[facet], "runtime layout source dependencies");
            auto initial_receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
            const SurfacePaintRevision initial_revision{1u, 1u, 2u, 1u};
            require(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(source_archive,
                initial_revision, facets, SurfacePaintState::Unpainted, 1u, 1u,
                origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
                *initial_receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "runtime layout initial Page receipt");
            const auto baseline = GpuPaintCanonicalPageBaseline::from_receipt(initial_receipt, initial_revision);
            auto owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
            GpuPaintCanonicalStoreShadowReport shadow;
            const auto implicit = GpuPaintCanonicalPageBaseline::from_implicit_default(origin,
                SurfacePaintRevision{1u, 1u, 1u, 0u});
            require(implicit.valid() && owner->seed_page_baseline(implicit, 8u, shadow) ==
                GpuPaintCanonicalStoreShadowStatus::Seeded, "runtime layout implicit owner seed");
            publish_page_result(owner, initial_receipt);
            const auto initial_history_size = owner->history_size();
            require(baseline.valid() && owner->current_page_baseline().receipt == initial_receipt &&
                owner->current_page_baseline().archive == source_archive,
                "runtime layout painted Page must be genuinely published before beginning private work");
            auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
                facets, false, kGpuPaintMemoryFallbackBudgetBytes, false, true);
            options.use_history_index = options.use_incremental_history_index = true;
            options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 1u;
            options.max_single_root_segments_per_slice = options.max_single_root_segments_per_catch_up_slice = 1u;
            options.archive_page_checkpoints = true;
            options.archive_checkpoint_pages = UINT32_MAX; // Support a real Brush seal without archiving the first slice.
            auto paged = stage_current_page(owner, program, publish_program, options);
            const auto old_view = paged->view();
            const auto old_node = source_archive->root(0u)->node;
            const auto old_page_identity = source_archive->page_semantic_tree->identity;
            const auto old_snapshot = page_snapshot(initial_receipt);
            require(paged->page_baseline().archive == source_archive && old_view.cow_parent_page_cache &&
                old_view.cow_parent_page_cache->prepare_draw(0u) != 0u &&
                copy_birth_source_gpu_page(old_view, *source_archive, old_node[2u]) == source_words[0u],
                "runtime layout original CPU/GPU Page qualification");
            Fixture fixture(facets);
            auto& runtime = fixture.runtime;
            GpuPaintPersistentHierarchyWorkingRuntimeReport report;
            begin_page_runtime(runtime, paged, tight_budget ? 703u : sealing ? 702u : 701u, options, program, report);
            GpuPaintPersistentHierarchyWorkingWire wire;
            GpuPaintPersistentHierarchyWorkingWireAppendState append;
            GpuPaintPersistentHierarchyWorkingReport wire_report;
            for (uint32_t sample = 0u; sample < 2u; ++sample) {
                GpuPaintPersistentHierarchyWorkingSegment segment;
                segment.operation = GpuPaintWorkingOperation::Brush;
                auto& fp = segment.fixed_point;
                fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 2;
                fp.max_lod = 6; fp.coordinate_error_q = 8; fp.inside_proof_enabled = 1;
                fp.inside_radius_q = 56; fp.outside_radius_q = 72; fp.precision_edge_limit_q = 128;
                segment.coverage.coverage_radius_q = 64;
                GpuPaintSparseFixedPointRootGpuRecord root{};
                root.facet_id = 0u; root.ax = -2048; root.bx = 2048; root.cy = 4096;
                segment.roots.push_back(root);
                require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 9u, facets,
                    wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                    "runtime layout accepts actual Brush descriptors");
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            do {
                require(std::chrono::steady_clock::now() < deadline, "runtime layout first real prefix timeout");
                if (!runtime.candidate.dispatch_pending)
                    check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                        1u, options, report), "runtime layout first prefix dispatch");
                check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "runtime layout first prefix poll");
                if (runtime.candidate.dispatch_pending) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (runtime.candidate.dispatch_pending || !runtime.ready.publication_verified ||
                runtime.ready.applied_segment_count == 0u);
            require(runtime.ready.applied_segment_count == 1u && runtime.ready.continuation_pending &&
                runtime.ready.cow_root_override_count == 1u && runtime.ready.cow_override_page_count != 0u &&
                runtime.brush_private_drain_supported &&
                runtime.cow_checkpoint_count == 0u && wire.segments.size() == 2u,
                "runtime layout setup needs one real changed prefix and one pending Brush descriptor");
            if (sealing)
                require(gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, wire),
                    "runtime layout must seal the actual registered complete Brush wire");
            if (tight_budget) {
                const auto retained = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
                const auto* const protected_cache = retained.cow_parent_page_cache;
                require(!runtime.candidate.dispatch_pending && protected_cache &&
                    protected_cache == paged->page_cache_owner().get(),
                    "once replay needs the original paged parent and settled prefix");
                const uint64_t owned = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
                const uint64_t evidence = runtime.candidate.dispatch_evidence_word_capacity == 0u ? 0u :
                    std::max<uint64_t>(16u, uint64_t(runtime.candidate.dispatch_evidence_word_capacity) * sizeof(uint32_t));
                require(owned != UINT64_MAX && runtime.candidate.hierarchy.resident_bytes <= owned &&
                    evidence <= owned - runtime.candidate.hierarchy.resident_bytes,
                    "once replay needs a finite exact ownership inventory");
                const uint64_t candidate_bytes = runtime.candidate.hierarchy.resident_bytes + evidence;
                require(runtime.source.owner_resident_bytes <= UINT64_MAX - (owned - candidate_bytes),
                    "once replay existing residency overflow");
                const uint64_t existing = runtime.source.owner_resident_bytes + owned - candidate_bytes;
                const uint64_t packet = sizeof(GpuPaintPersistentHierarchyGpuHeader) +
                    uint64_t(runtime.ready.cow_root_override_count) * (sizeof(uint32_t) + sizeof(GpuPaintArchiveNode)) +
                    uint64_t(runtime.ready.cow_override_page_count) * sizeof(GpuPaintArchivePage);
                const uint64_t cache_floor = uint64_t(GpuPaintWorkingPageCache::capacity_blocks) *
                    kGpuPaintArchiveBlockWords * sizeof(uint32_t);
                require(packet != 0u && packet < cache_floor && existing <= UINT64_MAX - packet &&
                    source_archive->root(1u)->blocks->size() == 80u &&
                    source_archive->root(2u)->blocks->size() == 33u &&
                    source_archive->root(2u)->blocks->back().block == 192u,
                    "once replay needs the untouched tail and packet below the original cache floor");
                const auto protected_baseline = owner->current_page_baseline();
                const auto protected_cache_buffer = protected_cache->buffer;
                const auto protected_cache_texture = protected_cache->texture;
                const auto protected_incarnation = runtime.observation_incarnation;
                const auto protected_update = runtime.ready.update_serial;
                const auto protected_wire_base = runtime.ready.wire_base_segment_count;
                const auto protected_pages = runtime.ready.cow_override_page_count;
                const std::vector<uint32_t> protected_facets{0u};
                const auto protected_pins = protected_cache->pinned_block_count();
                const auto ready_ids = [&]() {
                    std::vector<GLuint> ids;
                    for (const auto id : {runtime.ready.hierarchy.header_ssbo, runtime.ready.hierarchy.root_ssbo,
                        runtime.ready.hierarchy.child_block_ssbo, runtime.ready.hierarchy.pool_slot_ssbo,
                        runtime.ready.cow_override_ssbo, runtime.ready.dispatch_evidence_ssbo})
                        if (id != 0u && std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
                    return ids;
                };
                const auto read_buffers = [&](const std::vector<GLuint>& ids) {
                    std::vector<std::vector<unsigned char>> bytes;
                    GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
                    for (const auto id : ids) {
                        require(id && glIsBuffer(id), "once replay retained actual READY buffer");
                        glBindBuffer(GL_COPY_READ_BUFFER, id);
                        GLint64 size = 0; glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &size);
                        require(size > 0 && size <= 64 * 1024 * 1024, "once replay bounded test-only READY readback");
                        bytes.emplace_back(size_t(size));
                        glGetBufferSubData(GL_COPY_READ_BUFFER, 0, GLsizeiptr(size), bytes.back().data());
                    }
                    glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
                    require(glGetError() == GL_NO_ERROR, "once replay actual READY byte readback");
                    return bytes;
                };
                const auto protected_ids = ready_ids();
                const auto protected_bytes = read_buffers(protected_ids);
                const auto retained_unchanged = [&]() {
                    const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
                    const auto current = owner->current_page_baseline();
                    return runtime.observation_incarnation == protected_incarnation &&
                        runtime.ready.publication_verified && runtime.ready.update_serial == protected_update &&
                        runtime.ready.applied_segment_count == 1u && runtime.ready.continuation_pending &&
                        runtime.ready.wire_base_segment_count == protected_wire_base &&
                        runtime.ready.cow_root_override_count == 1u && runtime.ready.cow_override_page_count == protected_pages &&
                        !runtime.candidate.dispatch_pending && runtime.cow_checkpoint_count == 0u &&
                        ready_ids() == protected_ids && read_buffers(protected_ids) == protected_bytes &&
                        view.cow_parent_page_cache == protected_cache && protected_cache->archive == source_archive &&
                        protected_cache->buffer == protected_cache_buffer && glIsBuffer(protected_cache_buffer) &&
                        protected_cache->texture == protected_cache_texture && glIsTexture(protected_cache_texture) &&
                        protected_pins != 0u && protected_cache->pinned_block_count() == protected_pins &&
                        protected_cache->required_pin_blocks(protected_facets, false) == protected_pins &&
                        protected_cache->required_pin_blocks(protected_facets, true) == protected_pins &&
                        current.revision == protected_baseline.revision && current.receipt == initial_receipt &&
                        current.archive == source_archive && current.canonical_source == protected_baseline.canonical_source &&
                        current.semantic_identity == protected_baseline.semantic_identity &&
                        owner->history_size() == initial_history_size;
                };
                // |P| = |U0| = |P union U0| proves the exact pin set, not just its cardinality.
                require(retained_unchanged(), "once replay exact original READY/Page/pins precondition");
                options.total_residency_budget_bytes = existing + packet; // Exactly one budget point; no search.
                options.archive_checkpoint_pages = 1u;
                const auto marker = [&](const char* result) {
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_test_sealed_brush_once_replay schema=sealed_brush_once_replay_v1"
                            << " result=" << result << " stroke_id=" << runtime.stroke_id
                            << " runtime_id=" << reinterpret_cast<uintptr_t>(&runtime)
                            << " runtime_incarnation=" << protected_incarnation
                            << " source_header=" << runtime.source.header_ssbo
                            << " source_update=" << protected_update << " source_applied=1"
                            << " wire_hash=" << runtime.latest_requested_wire_hash << " wire_base=" << protected_wire_base
                            << " requested=" << wire.segments.size() << " checkpoint=1"
                            << " existing_bytes=" << existing << " packet_bytes=" << packet
                            << " budget_bytes=" << options.total_residency_budget_bytes
                            << " old_blocks=193 expected_workers=2 expected_replays=1 expected_copies=1";
                    });
                };
                marker("begin");
                check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                    1u, options, report), "once replay public checkpoint request");
                require(report.cow_checkpoint_requested && !report.cow_checkpoint_published && retained_unchanged(),
                    "once replay budget must admit the real original packet, preserving READY");
                const auto replay_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                Status status;
                do {
                    require(std::chrono::steady_clock::now() < replay_deadline, "once replay must terminate without redispatch");
                    status = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
                    require(!report.cow_checkpoint_published && retained_unchanged(),
                        "once replay pending/rejection changed exact READY/Page/owner or P=U0");
                    if (status == Status::AdmissionRejected) break;
                    check_status(status, "once replay checkpoint poll");
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                } while (true);
                require(report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget &&
                    gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) != UINT64_MAX,
                    "once replay must finitely reject under the original hard residency budget");
                marker("end");
                require(source_archive->page_semantic_tree->identity == old_page_identity &&
                    source_archive->root(0u)->node == old_node && page_snapshot(initial_receipt) == old_snapshot &&
                    copy_birth_source_gpu_page(paged->view(), *source_archive, old_node[2u]) == source_words[0u],
                    "once replay rejection changed original CPU/GPU Page");
                for (uint32_t block = 0u; block < block_count; ++block) {
                    GpuPaintArchivePage words;
                    require(source_archive->read_page(source_pages + block * kGpuPaintArchivePagesPerBlock, words) &&
                        words == source_words[block], "once replay rejection mutated immutable source words");
                }
                require(retained_unchanged(), "once replay final protection oracle must precede ordinary release");
                require(gpu_paint_persistent_hierarchy_working_release(runtime) &&
                    gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == 0u &&
                    glIsBuffer(old_view.header_ssbo) && paged->page_cache_owner()->prepare_draw(0u) != 0u &&
                    copy_birth_source_gpu_page(paged->view(), *source_archive, old_node[2u]) == source_words[0u] &&
                    page_snapshot(initial_receipt) == old_snapshot && glGetError() == GL_NO_ERROR,
                    "once replay cleanup must release private resources and preserve original Page owner");
                std::cout << "SealedBrushRuntimeOnceReplay finite_rejection=1 source_unchanged=1 exact_pins=1"
                    << " budget_bytes=" << options.total_residency_budget_bytes << " packet_bytes=" << packet << '\n';
                return Result{};
            }
            const auto old_ready_header = runtime.ready.hierarchy.header_ssbo;
            const auto old_ready_cow = runtime.ready.cow_override_ssbo;
            options.archive_checkpoint_pages = 1u; // Legal nonzero threshold; real first-prefix pages trigger it.
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                1u, options, report), "runtime layout public checkpoint request");
            require(report.cow_checkpoint_requested && runtime.cow_checkpoint_count == 0u,
                "runtime layout must start a real unpublished checkpoint");
            do {
                require(std::chrono::steady_clock::now() < deadline, "runtime layout checkpoint timeout");
                check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "runtime layout checkpoint poll");
                if (!report.cow_checkpoint_published) {
                    require(runtime.ready.hierarchy.header_ssbo == old_ready_header &&
                        runtime.ready.cow_override_ssbo == old_ready_cow && glIsBuffer(old_ready_header) &&
                        glIsBuffer(old_ready_cow) && runtime.ready.applied_segment_count == 1u &&
                        owner->current_page_baseline().archive == source_archive && owner->history_size() == initial_history_size,
                        "private checkpoint must preserve the exact old READY and committed owner until publication");
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            } while (!report.cow_checkpoint_published);
            const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
            require(runtime.cow_checkpoint_count == 1u && runtime.ready.applied_segment_count == 1u &&
                runtime.ready.continuation_pending && view.cow_parent_page_cache &&
                view.cow_root_override_count == 0u && view.cow_override_page_count == 0u,
                "runtime layout must publish exactly the first prefix, not consume the pending unit");
            const auto prefix_archive = view.cow_parent_page_cache->archive;
            require(prefix_archive && prefix_archive->root(0u) && prefix_archive->root(0u)->blocks &&
                prefix_archive->root(1u) && prefix_archive->root(1u)->blocks &&
                prefix_archive->root(1u)->blocks->size() == 80u &&
                prefix_archive->root(2u) && prefix_archive->root(2u)->blocks &&
                prefix_archive->root(2u)->blocks->size() == 33u &&
                prefix_archive->blocks.size() > 192u &&
                prefix_archive->max_root_block_references >= 80u &&
                prefix_archive->max_root_block_references <= 96u,
                "runtime layout prefix must retain untouched roots and the original default-cache hard bound");
            auto prefix_receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
            auto revision = initial_revision;
            ++revision.commit_revision; revision.stroke_id = runtime.stroke_id;
            require(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(prefix_archive,
                revision, facets, SurfacePaintState::Unpainted, initial_revision.commit_revision, 1u,
                old_page_identity, GpuPaintCanonicalPageAuthorityOperation::Brush, *prefix_receipt) ==
                GpuPaintTerminalPageCandidateStatus::Prepared, "runtime layout read-only prefix materialization receipt");
            Result result{page_snapshot(prefix_receipt), prefix_archive->page_semantic_tree->identity,
                uint32_t(prefix_archive->root(0u)->blocks->size()), prefix_archive->compacted_inherited_pages};
            require(result.snapshot != old_snapshot && owner->current_page_baseline().receipt == initial_receipt &&
                owner->history_size() == initial_history_size && source_archive->page_semantic_tree->identity == old_page_identity &&
                source_archive->root(0u)->node == old_node, "private Brush prefix must not overwrite committed Page/history");
            for (uint32_t block = 0u; block < block_count; ++block) {
                GpuPaintArchivePage words;
                require(source_archive->read_page(source_pages + block * kGpuPaintArchivePagesPerBlock, words) &&
                    words == source_words[block], "runtime layout mutated immutable source Page words");
            }
            require(gpu_paint_persistent_hierarchy_working_release(runtime) &&
                gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == 0u &&
                glIsBuffer(old_view.header_ssbo) && paged->page_cache_owner()->prepare_draw(0u) != 0u &&
                copy_birth_source_gpu_page(paged->view(), *source_archive, old_node[2u]) == source_words[0u] &&
                page_snapshot(initial_receipt) == old_snapshot && glGetError() == GL_NO_ERROR,
                "runtime layout cleanup must retain original CPU/GPU Page owner and release private resources");
            std::cout << "SealedBrushRuntimeLayout sealed=" << sealing << " checkpoint=1 suffix_units=1"
                << " touched_blocks=" << result.touched_blocks << " copied_inherited_pages="
                << result.copied_inherited_pages << " source_unchanged=1\n";
            return result;
        };
        const auto reference = run(false);
        require(reference.touched_blocks == 1u && reference.copied_inherited_pages != 0u,
            "runtime layout legacy control must actually pack the touched scattered root before qualifying RED");
        const auto sealed = run(true);
        require(sealed.snapshot == reference.snapshot && sealed.page == reference.page,
            "runtime layout qualified path must preserve the exact canonical first-prefix Page");
        run(true, true); // Independent one-point admission/replay safety vertical.
        require(sealed.touched_blocks > kGpuPaintArchiveRootLocalityTarget &&
            sealed.copied_inherited_pages == 0u,
            "SEALED_BRUSH_RUNTIME_COPYLESS_RED: public sealed suffix checkpoint must reach the copy-less Archive seam");
    }
    require(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "runtime layout regression retained tracked owners or worker scratch");
}

// A densely packed source root really needs 98 blocks; repacking cannot turn
// it into the default 96-block pin unit. Exercise the production checkpoint,
// not only its byte planner, with no optional multi-segment growth lookahead.
static void test_large_root_checkpoint_impl(GLuint program, GLuint publish_program, unsigned mode)
{
    {
        constexpr uint32_t facets = 3u, source_pages = 1u;
        constexpr uint32_t pages_per_root = 98u * kGpuPaintArchivePagesPerBlock;
        const auto mixed = [](uint32_t page) { return GpuPaintArchiveNode{{255u, 3u, page, 7u}}; };
        auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted, source_pages);
        require(bool(origin), "large root implicit origin");
        GpuPaintArchiveInput input;
        input.base_page_capacity = source_pages;
        input.pages.resize(2u * pages_per_root);
        for (uint32_t facet = 0u; facet < 2u; ++facet) {
            const uint32_t start = source_pages + facet * pages_per_root;
            input.facets.push_back(facet); input.roots.push_back(mixed(start));
            for (uint32_t page = 0u; page < pages_per_root; ++page) {
                auto& words = input.pages[facet * pages_per_root + page];
                for (uint32_t child = 0u; child < 4u; ++child) {
                    const uint32_t ordinal = page * 4u + 1u + child;
                    const auto node = ordinal < pages_per_root ? mixed(start + ordinal) :
                        GpuPaintArchiveNode{{child + 1u, 1u, UINT32_MAX, 0u}};
                    std::copy(node.begin(), node.end(), words.begin() + child * 4u);
                }
                words[16u] = UINT32_MAX; words[17u] = 7u; words[18u] = 3u;
            }
        }
        GpuPaintArchivePrepareOptions archive_options;
        archive_options.addressing = GpuPaintArchiveAddressing::BlockPaged;
        std::vector<GpuPaintArchiveInput> inputs; inputs.push_back(std::move(input));
        const auto archive = GpuPaintWorkingPageArchive::prepare(origin, facets, source_pages,
            std::move(inputs), archive_options);
        require(archive && archive->blocks.size() == 196u && archive->max_root_block_references == 98u &&
            archive->page_semantic_tree && archive->page_semantic_tree->identity.valid(),
            "large root fixture must be a real densely packed 196-block archive");
        const auto original_identity = archive->page_semantic_tree->identity;
        auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
        const SurfacePaintRevision initial_revision{1u, 1u, 2u, 1u};
        require(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(archive,
            initial_revision, facets, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            *receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "large root initial Page receipt");
        auto owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
        GpuPaintCanonicalStoreShadowReport shadow;
        const auto implicit = GpuPaintCanonicalPageBaseline::from_implicit_default(origin,
            SurfacePaintRevision{1u, 1u, 1u, 0u});
        require(owner->seed_page_baseline(implicit, 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded,
            "large root owner seed");
        publish_page_result(owner, receipt);
        const auto history_size = owner->history_size();
        auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
            facets, false, kGpuPaintMemoryFallbackBudgetBytes, false, true);
        options.use_history_index = options.use_incremental_history_index = true;
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 1u;
        options.max_single_root_segments_per_slice = options.max_single_root_segments_per_catch_up_slice = 1u;
        options.archive_page_checkpoints = true; options.archive_checkpoint_pages = UINT32_MAX;
        auto source = stage_current_page(owner, program, publish_program, options);
        Fixture fixture(facets);
        auto& runtime = fixture.runtime;
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        begin_page_runtime(runtime, source, 704u, options, program, report);
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport wire_report;
        for (uint32_t sample = 0u; sample < 2u; ++sample) {
            GpuPaintPersistentHierarchyWorkingSegment segment;
            segment.operation = GpuPaintWorkingOperation::Brush;
            auto& fp = segment.fixed_point;
            fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 2;
            fp.max_lod = 6; fp.coordinate_error_q = 8; fp.inside_proof_enabled = 1;
            fp.inside_radius_q = 56; fp.outside_radius_q = 72; fp.precision_edge_limit_q = 128;
            segment.coverage.coverage_radius_q = 64;
            GpuPaintSparseFixedPointRootGpuRecord root{};
            root.facet_id = 2u; root.ax = -2048; root.bx = 2048; root.cy = 4096;
            segment.roots.push_back(root);
            require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 9u, facets,
                wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                "large root real Brush descriptor");
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
        do {
            require(std::chrono::steady_clock::now() < deadline, "large root first prefix timeout");
            if (!runtime.candidate.dispatch_pending)
                check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                    1u, options, report), "large root first dispatch");
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "large root first poll");
            if (runtime.candidate.dispatch_pending) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (runtime.candidate.dispatch_pending || !runtime.ready.publication_verified ||
            runtime.ready.applied_segment_count == 0u);
        require(runtime.ready.applied_segment_count == 1u && runtime.ready.continuation_pending &&
            runtime.ready.cow_override_page_count != 0u && runtime.cow_checkpoint_count == 0u,
            "large root needs a genuine changed prefix before the forced checkpoint");
        const auto old_header = runtime.ready.hierarchy.header_ssbo;
        options.archive_checkpoint_pages = 1u;
        // Admit the readback, but deny the checkpoint/next-dispatch overlap.
        if (mode == 1u) options.total_residency_budget_bytes = 384u * 1024u * 1024u;
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
            1u, options, report), "large root checkpoint request");
        require(report.cow_checkpoint_requested, "large root must request a real checkpoint");
        const auto check_retained = [&] {
            require(owner->current_page_baseline().receipt == receipt && owner->history_size() == history_size &&
                archive->page_semantic_tree->identity == original_identity && glIsBuffer(old_header),
                "rejected/cancelled large-root checkpoint changed old authority or READY");
        };
        if (mode == 2u) {
            check_retained();
            require(gpu_paint_persistent_hierarchy_working_release(runtime) && !glIsBuffer(old_header) &&
                source->page_cache_owner()->prepare_draw(0u) != 0u,
                "large-root cancellation must release private resources and preserve old paint");
            std::cout << "LargeRootCheckpoint pending_cancel=passed published_Page_unchanged=1\n";
            return;
        }
        do {
            require(std::chrono::steady_clock::now() < deadline, "large root checkpoint timeout");
            const auto status = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
            if (mode == 1u && status == Status::AdmissionRejected) {
                require(report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget,
                    "large-root low budget must reach byte admission, not a fixed pin veto");
                check_retained();
                require(gpu_paint_persistent_hierarchy_working_release(runtime) && !glIsBuffer(old_header) &&
                    gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == 0u &&
                    source->page_cache_owner()->prepare_draw(0u) != 0u,
                    "large-root budget rejection must release private resources and preserve old paint");
                std::cout << "LargeRootCheckpoint budget_384_MiB=refused old_READY_and_Page=retained finite_cleanup=passed\n";
                return;
            }
            check_status(status, "large root 98-block production checkpoint");
            require(owner->current_page_baseline().receipt == receipt && owner->history_size() == history_size &&
                archive->page_semantic_tree->identity == original_identity,
                "private checkpoint must not publish or mutate old Page/history");
            if (!report.cow_checkpoint_published) {
                require(runtime.ready.hierarchy.header_ssbo == old_header && glIsBuffer(old_header),
                    "pending checkpoint must keep the exact old READY");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        } while (!report.cow_checkpoint_published);
        require(mode == 0u, "insufficient large-root budget unexpectedly published a checkpoint");
        auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        auto* cache = view.cow_parent_page_cache;
        require(cache && cache->archive->max_root_block_references >= 98u &&
            cache->cached_block_capacity > 192u && cache->pin_limit_blocks() >= 98u &&
            cache->prepare_draw(0u) != 0u && cache->pin_roots({0u}),
            "admitted checkpoint must actually draw and pin the large root");
        cache->clear_pins();
        const auto final_receipt = seal_page_result(runtime, wire, program, options, owner,
            GpuPaintCanonicalPageAuthorityOperation::Brush, 1u);
        require(final_receipt->page_semantic_identity() != original_identity,
            "continued Brush must change the canonical Page");
        for (uint32_t facet = 0u; facet < 2u; ++facet)
            require(final_receipt->archive()->root(facet)->logical_digest == archive->root(facet)->logical_digest,
                "large-root checkpoint changed untouched root semantics");
        publish_page_result(owner, final_receipt);
        require(owner->history_size() == history_size + 1u && owner->current_page_baseline().receipt == final_receipt &&
            archive->page_semantic_tree->identity == original_identity,
            "continued Brush must publish exactly once and retain its previous Page");
        require(gpu_paint_persistent_hierarchy_working_release(runtime) &&
            gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == 0u &&
            source->page_cache_owner()->prepare_draw(0u) != 0u && glGetError() == GL_NO_ERROR,
            "large root cleanup must release private resources and retain the old drawable source");
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalPageBaseline target;
        require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
            preflight, target, shadow) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            target.semantic_identity == original_identity &&
            owner->commit_history_transition(preflight, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
            "large-root exact Page Undo");
        require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
            preflight, target, shadow) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            target.semantic_identity == final_receipt->page_semantic_identity() &&
            owner->commit_history_transition(preflight, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
            "large-root exact Page Redo");
        std::cout << "LargeRootCheckpoint max_root_blocks=98 production_checkpoint=passed continued_brush=passed untouched_roots=exact undo_redo=passed\n";
    }
}

void test_copy_birth_diagnostic(GLuint normal, GLuint publish)
{
    struct Program { GLuint id; ~Program() { glDeleteProgram(id); } } diagnostic{copy_birth_compile_program(normal)};
    require(copy_birth_linked_control_bytes(normal) == 96 && copy_birth_linked_control_bytes(diagnostic.id) == 112,
        "copy/birth normal and macro-defined linked layouts");
    for (bool mixed : {false, true}) {
        const auto reference = copy_birth_region_oracle(normal, diagnostic.id, publish, mixed,
            GpuPaintWorkingDiagnosticVariant::None, CopyBirthFault::None, false, false, true);
        const auto measured = copy_birth_region_oracle(diagnostic.id, normal, publish, mixed,
            GpuPaintWorkingDiagnosticVariant::CopyBirthV1, CopyBirthFault::None, false, false, true);
        require(measured.snapshot == reference.snapshot && measured.first_children == reference.first_children &&
            measured.owned_bytes == reference.owned_bytes + 32u,
            "copy/birth paired output or independently measured +32-byte residency differs");
        const auto repeated = copy_birth_region_oracle(normal, diagnostic.id, publish, mixed,
            GpuPaintWorkingDiagnosticVariant::None, CopyBirthFault::None, true);
        const auto poisoned = copy_birth_region_oracle(diagnostic.id, normal, publish, mixed,
            GpuPaintWorkingDiagnosticVariant::CopyBirthV1, CopyBirthFault::LiveTail, true);
        require(poisoned.snapshot == repeated.snapshot && poisoned.first_children == reference.first_children,
            "copy/birth frozen isolation or next physical-dispatch tail reset changed paint");
        const auto restarted = copy_birth_region_oracle(diagnostic.id, normal, publish, mixed,
            GpuPaintWorkingDiagnosticVariant::CopyBirthV1, CopyBirthFault::None, false, true);
        require(restarted.snapshot == reference.snapshot, "copy/birth canceled incarnation contaminated restart");
    }
    for (auto fault : {CopyBirthFault::Schema, CopyBirthFault::Wrap, CopyBirthFault::Reserved, CopyBirthFault::Count})
        (void)copy_birth_region_oracle(diagnostic.id, normal, publish, true, GpuPaintWorkingDiagnosticVariant::CopyBirthV1, fault);
    (void)copy_birth_region_oracle(normal, diagnostic.id, publish, false, GpuPaintWorkingDiagnosticVariant::None);
    require(glGetError() == GL_NO_ERROR, "copy/birth complete paired runtime GL oracle");
    std::cout << "CopyBirthV1 literal Uniform/Mixed, frozen isolation, reset, malformed evidence, pairing, cancel and +32-byte residency passed\n";
}
} // namespace

void test_page_fill_session_implicit_default(GLuint program, GLuint publish_program)
{
    test_implicit_default_page_fill(program, publish_program);
    test_region_fill_schedule(program,publish_program);
}

#include "CowRootRecoveryReplay.hpp"

void test_large_root_checkpoint(GLuint program, GLuint publish_program)
{
    for (unsigned mode = 0u; mode < 3u; ++mode) {
        const auto before = surface_paint_host_memory().stats().used_bytes;
        test_large_root_checkpoint_impl(program, publish_program, mode);
        require(surface_paint_host_memory().stats().used_bytes == before,
            "large-root regression leaked tracked host ownership");
    }
}

// Replays a committed Page seed with no current-stroke publication. The
// budget fits fewer pages than the dispatch floor, as in the post-slice stall.
#include "test_sealed_brush_residency.ipp"

void test_cow_admission_floor(GLuint program, GLuint publish_program)
{
    for (const uint32_t minimum_pages : {65'536u, 4'096u}) {
        Fixture fixture(1u);
        auto& runtime = fixture.runtime;
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
            1u, false, kGpuPaintMemoryFallbackBudgetBytes, false, true);
        // Keep traversal large enough for this split brush so the fitting
        // branch tests COW admission, not an unrelated frontier overflow.
        options.frontier_capacity = 1024u;
        options.cow_root_override_initial_capacity = options.cow_root_override_max_capacity = 1u;
        options.cow_override_page_initial_capacity = 65'536u;
        options.cow_override_page_minimum_capacity = minimum_pages;
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 1u;
        auto source = default_page_source(program, publish_program, 1u, 0u, options);
        auto owner = source->canonical_store_owner();
        const auto baseline = owner->current_page_baseline();
        begin_page_runtime(runtime, source, 32u, options, program, report);
        const auto seed_header = runtime.ready.hierarchy.header_ssbo;
        require(runtime.ready.publication_verified && runtime.ready.update_serial == 0u &&
            runtime.ready.cow_override_page_capacity == 1u, "admission fixture needs a committed empty COW seed");

        GpuPaintPersistentHierarchyWorkingSegment brush;
        auto& fp = brush.fixed_point;
        fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 2;
        fp.max_lod = 6; fp.coordinate_error_q = 8; fp.inside_proof_enabled = 1;
        fp.inside_radius_q = 392; fp.outside_radius_q = 408; fp.precision_edge_limit_q = 128;
        brush.coverage.coverage_radius_q = 400;
        GpuPaintSparseFixedPointRootGpuRecord root{};
        root.facet_id = 0u; root.ax = -900; root.bx = 900; root.cy = 900;
        brush.roots.push_back(root);
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport wire_report;
        require(gpu_paint_append_persistent_hierarchy_working_wire(brush, 2u, 1u,
            wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success, "admission brush wire");
        uint64_t accepted_hash = 0u;
        require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire, 1u, accepted_hash), "admission wire hash");
        options.total_residency_budget_bytes = 1u;
        // Price the unchanged layout without submitting any shader work.
        for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
            if (gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, 1u,
                    options, report) == Status::AdmissionRejected) break;
        }
        require(report.status == Status::AdmissionRejected && !runtime.candidate.dispatch_pending &&
            report.total_residency_exact_bytes != 0u, "one-byte admission probe must reject finitely");
        const uint32_t priced_pages = report.cow_override_page_capacity;
        const uint32_t affordable_pages = 2'048u;
        require(priced_pages > affordable_pages, "probe must price more pages than the constrained budget");
        options.total_residency_budget_bytes = report.total_residency_exact_bytes -
            uint64_t(priced_pages - affordable_pages) * kGpuPaintPersistentHierarchyCowPeakBytesPerPage;
        runtime.cow_override_page_capacity_hint = options.cow_override_page_initial_capacity;
        bool rejected = false;
        for (unsigned attempt = 0u; attempt < 12u && !rejected; ++attempt) {
            const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                1u, options, report);
            require(status == Status::Paused || status == Status::AdmissionRejected,
                "below-floor budget must not dispatch or publish paint");
            rejected = status == Status::AdmissionRejected;
            uint64_t retained_hash = 0u;
            require(runtime.ready.hierarchy.header_ssbo == seed_header && glIsBuffer(seed_header) &&
                runtime.ready.update_serial == 0u && runtime.ready.applied_segment_count == 0u &&
                !runtime.candidate.dispatch_pending && report.cpu_gl_command_submit_us == 0u &&
                owner->current_page_baseline().semantic_identity == baseline.semantic_identity &&
                owner->current_page_baseline().revision == baseline.revision &&
                gpu_paint_persistent_hierarchy_working_source_residency(runtime) == source &&
                gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire, 1u, retained_hash) &&
                retained_hash == accepted_hash, "admission retry must retain committed paint and accepted input");
        }
        std::cout << "COW admission floor=" << minimum_pages
            << " selected_hint=" << runtime.cow_override_page_capacity_hint
            << " pauses=" << runtime.continuation_pause_count
            << " applied=" << runtime.ready.applied_segment_count
            << " rejected=" << rejected << '\n';
        require(rejected && report.residency_budget_exceeded &&
            report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget,
            "a below-floor COW fit must reject finitely instead of repeatedly requesting the same forbidden capacity");
        // The same input must still execute with a smaller legal window;
        // it does not need enough memory for the preferred initial reserve.
        options.total_residency_budget_bytes = report.total_residency_exact_bytes + (2ull << 20);
        options.cow_override_page_initial_capacity = 262'144u;
        runtime.cow_override_page_capacity_hint = options.cow_override_page_initial_capacity;
        uint32_t selected_pages = 0u;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        do {
            require(std::chrono::steady_clock::now() < deadline, "admission recovery timeout");
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                1u, options, report), "admission recovery dispatch");
            if (report.initial_capacity_rebalanced) {
                selected_pages = report.initial_cow_selected_page_capacity;
                require(selected_pages >= minimum_pages && selected_pages < options.cow_override_page_initial_capacity,
                    "fitting retry must select a legal smaller reserve");
            }
            if (runtime.candidate.dispatch_pending)
                require(selected_pages != 0u && runtime.candidate.cow_override_page_capacity == selected_pages &&
                    report.total_residency_bytes <= options.total_residency_budget_bytes,
                    "dispatch must use the selected capacity within the granted budget");
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "admission recovery poll");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (!runtime.ready.publication_verified || runtime.ready.update_serial != 1u ||
            runtime.ready.continuation_pending || runtime.candidate.dispatch_pending);
        require(runtime.ready.applied_segment_count == 1u &&
            owner->current_page_baseline().semantic_identity == baseline.semantic_identity,
            "successful private retry must not overwrite the committed predecessor");
    }
    std::cout << "COW budget below dispatch floor rejects finitely and retains committed paint\n";
}

void test_working_archive_runtime(GLuint program, GLuint publish_program)
{
    test_cow_admission_floor(program, publish_program);
    test_height_bound_real_work_three_cases(program, publish_program);
    test_sealed_brush_runtime_copyless(program, publish_program);
    test_copy_birth_diagnostic(program, publish_program);
    test_unindexed_page_reject_preserves_input(program, publish_program);
    test_brush_suffix_cursor(program, publish_program);
    test_ordered_brush_packet(program, publish_program);
    test_ordered64_brush_packet(program, publish_program);
    test_ordered64_rawbit6_guard(program, publish_program);
    test_ordered_work_negative_controls(program, publish_program);
    test_cold_page_display_rebound();
    test_implicit_default_page_fill(program, publish_program);
    test_region_fill_schedule(program,publish_program);
    test_clear_all_page_history(program, publish_program);
    test_page_evidence_prewarm();
    const auto resume_reference = test_checkpoint_resume_preference(program, publish_program, false, false);
    require(test_checkpoint_resume_preference(program, publish_program, true, false) == resume_reference &&
        test_checkpoint_resume_preference(program, publish_program, true, true) == resume_reference,
        "checkpoint preference downgrade and wire compaction must preserve the complete exact Page result");
    require(test_checkpoint_resume_preference(program, publish_program, false, false, true) == resume_reference,
        "budgeted smaller-slice frontier recovery must preserve the complete exact Page result");
    const auto repeated_facet_reference = test_checkpoint_resume_preference(
        program, publish_program, false, false, false, true);
    require(test_checkpoint_resume_preference(program, publish_program, false, false, true, true) ==
        repeated_facet_reference,
        "dependency-truncated singleton must recover unknown oversized frontier without losing exact paint");
    require(test_checkpoint_resume_preference(program, publish_program, false, false, false, true, true) ==
        repeated_facet_reference,
        "real singleton frontier overflow must remain a floor across budget failure and exact resumed completion");
    const auto cache_reference = test_checkpoint_resume_preference(program, publish_program,
        false, false, false, false, false, CacheAdmissionProbe::Reference);
    require(test_checkpoint_resume_preference(program, publish_program, false, false, false, false, false,
        CacheAdmissionProbe::RejectOwnedCache) == cache_reference,
        "owned-cache byte rejection and resumed Page/Undo/Redo must preserve the exact complete result");
    const auto checkpoint_reference = test_private_pin_pressure(program, publish_program);
    require(test_private_pin_pressure(program, publish_program, true) == checkpoint_reference,
        "host-pressure recovery must preserve the complete Page semantics");
    (void)test_private_pin_pressure(program, publish_program, true, true);
    (void)height_snapshot(program, publish_program, false, false, true);
    for (bool erase : {false, true}) {
        (void)height_snapshot(program, publish_program, erase, false, false, 64u);
        const auto indexed = height_snapshot(program, publish_program, erase, true, false, 22u, true);
        const auto reference = height_snapshot(program, publish_program, erase, true, false, 22u, false);
        require(indexed == reference, "indexed Page height paint/erase changed exact interval output");
    }
    GpuPaintPersistentHierarchyWorkingRuntime runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    const auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        8461756u, false, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    // A source occupying the whole quota must reject before preferred allocation.
    require(gpu_paint_persistent_hierarchy_working_prewarm(runtime, 8461756u,
        options, report, options.total_residency_budget_bytes) == Status::AdmissionRejected &&
        report.residency_budget_exceeded &&
        gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime) == 0u,
        "rejected Page prewarm must leave no private GPU allocations");
    gpu_paint_persistent_hierarchy_working_release(runtime);
}

#include "test_clipped_brush_runtime.ipp"

// Optional real-mesh integration with an STL path and a single height fraction
// or --height-drag-only <stl> <comma-separated lower heights in mm>. Feed the
// first interval live so a subsequent edit exercises replay over an older READY.
static void test_height_mesh_runtime_impl(GLuint program, GLuint publish_program, const char* stl,
                                          double fraction, const char* drag)
{
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    TriangleMesh mesh;
    require(mesh.ReadSTLFile(stl), "load real STL");
    const auto facets = uint32_t(mesh.its.indices.size());
    Fixture fixture(facets);
    auto& runtime = fixture.runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    gpu_paint_refresh_host_memory_budget("manual_page_fixture", 7u);
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(facets, true,
        drag ? (1920ull << 20u) : kGpuPaintMemoryFallbackBudgetBytes, false, true);
    auto source = default_page_source(program, publish_program, facets, 0u, options);
    auto owner = source->canonical_store_owner();
    const auto before = owner->current_page_baseline();
    begin_page_runtime(runtime, source, 7u, options, program, report);
    uint64_t serial = 0u;
    {
        MeshChunkTree tree;
        tree.build_from_mesh(mesh, PaintChunkBuildParams{});
        const auto bounds = tree.mesh_bbox();
        std::vector<float> heights;
        if (drag) {
            std::istringstream input(drag);
            for (std::string z; std::getline(input, z, ',');) heights.push_back(std::stof(z));
            require(heights.size() >= 2, "height drag needs at least two intervals");
        } else {
            heights.push_back(float(bounds.min.z() + fraction * (bounds.max.z() - bounds.min.z())));
        }
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> contracts;
        GpuPaintStrokeBrushSample sample;
        sample.cursor_type = TriangleSelector::HEIGHT_RANGE;
        sample.radius = 8.f; sample.state_value = drag ? 4u : 3u;
        auto metric = make_surface_paint_transform_metric(Transform3d::Identity());
        for (float z : heights) {
            sample.p0 = Vec3f(0, 0, z);
            ++serial;
            const size_t first = wire.segments.size();
            GpuPaintPersistentHierarchyWorkingSegment segment;
            GpuPaintPersistentHierarchySegmentBuildReport input_report;
            require(gpu_paint_build_height_range_segment(mesh, tree, metric, sample,
                surface_paint_default_precision_contract(), segment, input_report) ==
                GpuPaintPersistentHierarchySegmentBuildStatus::Success, "real height input");
            std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
            GpuPaintHeightRangeBatchReport batch_report;
            const GpuPaintHeightRangePageBudget budget{before.archive.get(), kGpuPaintArchiveWorkingPinGuarantee,
                serial > 1u, serial > 1u ? &wire : nullptr, uint32_t(sample.state_value)};
            require(gpu_paint_partition_height_range_segment(std::move(segment), batches,
                kGpuPaintHeightRangeRootsPerBatch, kGpuPaintHeightRangeWorkPerBatch, &batch_report,
                drag ? &budget : nullptr), "real height partition");
            GpuPaintPersistentHierarchyWorkingReport wire_report;
            for (auto& batch : batches) {
                require(gpu_paint_append_persistent_hierarchy_working_wire(batch, sample.state_value, facets,
                    wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success, "real height wire");
                if (drag) {
                    decltype(batch.roots)().swap(batch.roots);
                    decltype(batch.height_roots)().swap(batch.height_roots);
                    contracts.emplace_back(std::move(batch));
                }
            }
            uint32_t removed = 0u;
            if (drag && batch_report.repeated_uncertain_roots && wire.segments.size() > kGpuPaintHeightSingleRootSliceRoots)
                removed = gpu_paint_prune_overwritten_height_roots(wire, contracts, first, *before.archive);
            std::cout << "Real mesh facets=" << facets << " height=8 lower=" << sample.p0.z()
                << " roots=" << batch_report.root_count << " batches=" << batches.size() << " overwritten=" << removed
                << " wire_roots=" << wire.roots.size() << " segments=" << wire.segments.size() << std::endl;
            if (drag && serial == 1u) {
                check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                    serial, options, report), "real live dispatch");
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                while (runtime.candidate.dispatch_pending) {
                    require(std::chrono::steady_clock::now() < deadline, "real live input timeout");
                    check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "real live poll");
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                require(runtime.ready.publication_verified && runtime.ready.update_serial == serial, "real live READY");
            }
        }
    }
    mesh = TriangleMesh();
    const auto started = std::chrono::steady_clock::now();
    auto last_progress = started;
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
                    compact_report.compacted_root_record_count, serial, report) == Status::Success, "real rebase wire");
                wire = std::move(suffix); append = std::move(suffix_append);
            }
        }
        if (runtime.ready.update_serial == serial && runtime.ready.publication_verified && !runtime.ready.continuation_pending &&
            runtime.ready.applied_segment_count == wire.segments.size() && !runtime.candidate.dispatch_pending) break;
        status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program, serial, options, report);
        if (report.admission_reason != GpuPaintPersistentHierarchyWorkingAdmissionReason::None)
            std::cout << "Real admission=" << gpu_paint_persistent_hierarchy_working_admission_reason_name(report.admission_reason) << '\n';
        check_status(status, "real dispatch");
        const bool frozen = gpu_paint_persistent_hierarchy_working_freeze_height_input(runtime, wire);
        require(drag || frozen, "real height input freeze");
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
    const auto receipt = seal_page_result(runtime, wire, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::HeightRange, serial);
    publish_page_result(owner, receipt);
    const auto after = owner->current_page_baseline();
    GpuPaintCanonicalStoreHistoryPreflight preflight;
    GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport history;
    require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        preflight, target, history) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        target.semantic_identity == before.semantic_identity &&
        owner->commit_history_transition(preflight, history) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "real Page undo");
    require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
        preflight, target, history) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        target.semantic_identity == after.semantic_identity &&
        owner->commit_history_transition(preflight, history) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        owner->current_page_baseline().receipt == receipt, "real Page redo");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    std::cout << "Real height Page commit/undo/redo passed nodes=" << after.semantic_identity.logical_node_count
        << " visible_hash=" << after.semantic_identity.visible_hash
        << " checkpoints=" << checkpoints << " elapsed_ms=" << elapsed
        << " peak_bytes=" << surface_paint_host_memory().stats().peak_bytes << '\n';

}

void test_height_mesh_runtime(GLuint program, GLuint publish_program, const char* stl, double fraction, const char* drag)
{
    const auto before = surface_paint_host_memory().stats().used_bytes;
    test_height_mesh_runtime_impl(program, publish_program, stl, fraction, drag);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (surface_paint_host_memory().stats().used_bytes > before && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const auto after = surface_paint_host_memory().stats().used_bytes;
    require(after <= before, "real runtime/Store/history destruction retained counted host allocations");
    std::cout << "Real host release passed before=" << before << " after=" << after << '\n';
}

void test_brush_tail_work_guards(GLuint program, GLuint publish_program)
{
    test_copy_birth_diagnostic(program, publish_program);
    test_ordered_brush_packet(program, publish_program);
    test_ordered64_brush_packet(program, publish_program);
    test_ordered64_rawbit6_guard(program, publish_program);
    std::cout << "Brush tail diagnostic ABI and ordered32/64 guards passed\n";
}

void test_archive_worker_recovery(GLuint program, GLuint publish_program)
{
    test_sealed_brush_runtime_copyless(program, publish_program);
    const auto reference = test_private_pin_pressure(program, publish_program);
    require(test_private_pin_pressure(program, publish_program, true) == reference,
        "archive worker consumption must preserve exact Page after host-pressure retry");
    (void)test_private_pin_pressure(program, publish_program, true, true);
    std::cout << "Archive worker retained-layout replay and host-pressure recovery passed\n";
}
