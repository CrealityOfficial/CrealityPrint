#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/HierarchyCompatibilityBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PersistentHierarchyRuntime.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchyWorkingRuntime.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/StrokePipeline.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalStoreValue.hpp"

#include "slic3r/GUI/GpuSurfacePaint/Integration/ProgressSchedule.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityVolumeScope.hpp"

#include "slic3r/GUI/GpuSurfacePaint/Integration/ProgressWakeup.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <iostream>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI;

static void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

static void check_restored_page_baseline_ownership()
{
    // A Store restored after close has real mixed paint, not an empty bootstrap.
    SurfacePaintHierarchySnapshot snapshot;
    const auto root = surface_paint_root_cell_key(0u);
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes {
        {root, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid}};
    for (uint32_t child = 0u; child != 4u; ++child) {
        SurfacePaintCellKey key;
        require(surface_paint_child_cell_key(root, SurfacePaintChild(child), key), "restored child");
        nodes.push_back({key, SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(child + 1u)});
    }
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintSparseStructuralSnapshotReceipt store_receipt;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, store_receipt), "restored Store receipt");
    SurfacePaintRevision revision;
    revision.mesh_revision = revision.domain_revision = 1u;
    revision.commit_revision = 2u; revision.stroke_id = 1u;
    std::weak_ptr<const GpuPaintCanonicalPageReceipt> retained_receipt;
    std::weak_ptr<const GpuPaintWorkingPageArchive> retained_archive;
    {
        const auto archive = CanonicalPageSource::create(store_receipt, 8u);
        auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
        require(GpuPaintCanonicalPageReceipt::prepare_store_projection(archive, store_receipt,
            revision, store_receipt.identity(), 8u, snapshot.default_state, *receipt), "restored Page receipt");
        retained_receipt = receipt; retained_archive = archive;
        const auto display = GpuPaintCanonicalPageBaseline::from_receipt(receipt, revision);
        GpuPaintCanonicalStoreOwner owner;
        GpuPaintCanonicalStoreShadowReport report;
        GpuPaintCanonicalStoreOwner seeded_owner;
        require(seeded_owner.seed_store_projection(receipt, revision, store_receipt.identity(),
            store_receipt.hierarchy_shared(), 8u, report) == GpuPaintCanonicalStoreShadowStatus::Seeded &&
            seeded_owner.current_page_baseline().receipt == receipt,
            "explicit Store seed must preserve the same immutable receipt contract");
        require(owner.publish_store_projection_shadow(receipt, revision, store_receipt.identity(),
            store_receipt.hierarchy_shared(), 8u, report) == GpuPaintCanonicalStoreShadowStatus::Seeded,
            "restored projection publication");
        const auto current = owner.current_page_baseline();
        require(current.valid() && display.valid() && !current.page_authority &&
            current.cpu_store_fallback_available && current.compatibility_identity_available &&
            current.revision == display.revision && current.semantic_identity == display.semantic_identity &&
            current.receipt == display.receipt && current.archive == display.archive &&
            current.canonical_source == display.canonical_source,
            "display and authority must freeze the same exact receipt, not a semantic-equal copy");
        require(owner.publish_store_projection_shadow(receipt, revision, store_receipt.identity(),
            store_receipt.hierarchy_shared(), 8u, report) == GpuPaintCanonicalStoreShadowStatus::NoChange &&
            owner.current_page_baseline().receipt == receipt && owner.history_size() == 0u,
            "re-observing a projection must not create history or replace its receipt");
        auto wrong_identity = store_receipt.identity();
        wrong_identity.structure_hash ^= 1u;
        require(owner.publish_store_projection_shadow(receipt, revision, wrong_identity,
            store_receipt.hierarchy_shared(), 8u, report) == GpuPaintCanonicalStoreShadowStatus::Stale &&
            owner.current_page_baseline().receipt == receipt,
            "mismatched restored Store must preserve the previous owner");
        require(owner.publish_store_projection_shadow(nullptr, revision, store_receipt.identity(),
            store_receipt.hierarchy_shared(), 8u, report) == GpuPaintCanonicalStoreShadowStatus::Stale &&
            owner.current_page_baseline().receipt == receipt,
            "missing projection receipt must fail closed");
    }
    require(retained_receipt.expired() && retained_archive.expired(),
        "shared re-entry ownership must not leave a receipt/archive cycle");
}

static void check_working_commit_evidence()
{
    GpuPaintStrokeSession session;
    session.resolved_path = resolve_gpu_paint_path(gpu_paint_authority_path_config(), true, true);
    require(gpu_paint_working_operation_page_authority_enabled(
                GpuPaintWorkingOperation::HeightRange) &&
            gpu_paint_working_operation_page_authority_enabled(
                GpuPaintWorkingOperation::Brush) &&
            gpu_paint_working_operation_page_authority_enabled(
                GpuPaintWorkingOperation::RegionCells),
        "Page authority rollout must include height, drag brush and fill/gap-fill cells");
    require(gpu_paint_canonical_page_authority_operation(
                GpuPaintWorkingOperation::Brush) ==
            GpuPaintCanonicalPageAuthorityOperation::Brush,
        "drag brush must retain its operation in the terminal receipt");
    require(gpu_paint_canonical_page_authority_operation(
                GpuPaintWorkingOperation::RegionCells) ==
            GpuPaintCanonicalPageAuthorityOperation::RegionCells &&
            !gpu_paint_region_cells_page_authority_enabled(
                GpuPaintPageAuthorityRolloutStage::HeightRangeAndBrush) &&
            !gpu_paint_region_cells_page_authority_enabled(
                GpuPaintPageAuthorityRolloutStage::Disabled),
        "region receipt qualification must preserve prior rollout boundaries");
    require(gpu_paint_page_authority_enabled(
                gpu_paint_requested_page_authority_rollout_stage()),
        "combined rollout must enable Page authority consumers");
    const auto brush_page_options =
        gpu_paint_persistent_hierarchy_working_options_for_source(
            8'461'756u, false, kGpuPaintMemoryFallbackBudgetBytes, true, true);
    require(brush_page_options.page_native_fast_path &&
            !brush_page_options.page_native_height_fast_path &&
            !brush_page_options.archive_page_checkpoints &&
            brush_page_options.max_single_root_segments_per_slice != 0u,
        "drag Brush must use compact Page evidence without height-only scheduling");
    const auto height_page_options =
        gpu_paint_persistent_hierarchy_working_options_for_source(
            8'461'756u, true, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    require(height_page_options.page_native_fast_path &&
            height_page_options.page_native_height_fast_path &&
            height_page_options.archive_page_checkpoints,
        "HeightRange must retain Page-native fast-drain scheduling");
    for (size_t facets : {size_t(1440u), size_t(8'461'756u)}) {
        const auto region_page_options =
            gpu_paint_persistent_hierarchy_working_options_for_source(
                facets, true, kGpuPaintMemoryFallbackBudgetBytes, false, true, false);
        require(region_page_options.page_native_fast_path &&
                !region_page_options.page_native_height_fast_path &&
                region_page_options.archive_page_checkpoints,
            "region Page bulk scheduling must keep compact evidence without height-only assumptions");
        const auto small_brush_options =
            gpu_paint_persistent_hierarchy_working_options_for_source(
                facets, false, kGpuPaintMemoryFallbackBudgetBytes, true, true);
        require(small_brush_options.page_native_fast_path &&
                !small_brush_options.page_native_height_fast_path &&
                !small_brush_options.archive_page_checkpoints,
            "mesh-size defaults must preserve Page Brush scheduling");
    }


    require(gpu_paint_uses_working_commit_evidence(session.resolved_path) &&
        !gpu_paint_uses_working_commit_evidence(gpu_paint_legacy_resolved_path()),
        "allocation and commit must select working evidence only for authority");

}

static void check_compatibility_volume_scope()
{
    Model model;
    const TriangleMesh mesh = make_cube(2., 2., 2.);
    ModelObject* first = model.add_object();
    ModelVolume* old_volume = first->add_volume(mesh);
    const uint64_t old_id = old_volume->id().id;
    ModelVolume* survivor = model.add_object()->add_volume(mesh);
    const uint64_t survivor_id = survivor->id().id;
    const auto survivor_timestamp = survivor->mmu_segmentation_facets.timestamp();

    const auto live = gpu_paint_compatibility_volume_scope(&model, old_id);
    require(live.failure == nullptr && live.volume == old_volume,
        "live authority must remain in save/slice scope across selection changes");
    require(gpu_paint_compatibility_volume_scope(nullptr, old_id).failure != nullptr &&
        gpu_paint_compatibility_volume_scope(&model, 0u).failure != nullptr,
        "unknown model or resource identity must not count as deleted");

    // Both objects have mesh_idx=0 and identical topology. Deleting one and
    // importing its geometry with a fresh ID must not rebind its retained Store.
    model.delete_object(first);
    ModelVolume* imported = model.add_object()->add_volume(mesh);
    const auto absent = gpu_paint_compatibility_volume_scope(&model, old_id);
    require(imported->id().id != old_id && absent.failure == nullptr && absent.volume == nullptr,
        "deleted authority must not block or attach to the imported replacement");
    const auto remaining = gpu_paint_compatibility_volume_scope(&model, survivor_id);
    require(remaining.failure == nullptr && remaining.volume == survivor &&
        survivor->mmu_segmentation_facets.timestamp() == survivor_timestamp,
        "excluding a deleted volume must preserve the other live authority and annotation");

    imported->set_type(ModelVolumeType::PARAMETER_MODIFIER);
    require(gpu_paint_compatibility_volume_scope(&model, imported->id().id).failure != nullptr,
        "same-ID type changes must reject rather than masquerade as deletion");
    imported->set_type(ModelVolumeType::MODEL_PART);
    // Temporarily simulate a malformed duplicate ID without changing ownership.
    model.objects.back()->volumes.push_back(imported);
    const auto duplicate = gpu_paint_compatibility_volume_scope(&model, imported->id().id);
    model.objects.back()->volumes.pop_back();
    require(duplicate.failure != nullptr && duplicate.volume == nullptr,
        "ambiguous live identity must reject without a partial resolution");

    // Project replacement must also exclude all old resources, including when
    // the replacement is empty. No renderer/context or full mesh scan is used.
    model.clear_objects();
    const auto empty = gpu_paint_compatibility_volume_scope(&model, survivor_id);
    require(empty.failure == nullptr && empty.volume == nullptr,
        "cleared project must not inherit obsolete painter obligations");
    ModelVolume* replacement = model.add_object()->add_volume(mesh);
    const auto replaced = gpu_paint_compatibility_volume_scope(&model, survivor_id);
    require(replaced.failure == nullptr && replaced.volume == nullptr &&
        gpu_paint_compatibility_volume_scope(&model, replacement->id().id).volume == replacement,
        "replacement project must resolve only its own volume IDs");
}

static void check_finalization_scheduling()
{
    using PredecessorAction = GpuPaintSnapshotPredecessorAction;
    require(gpu_paint_snapshot_predecessor_action(
                false, false, false, false) == PredecessorAction::Proceed,
        "the first Store transaction must not wait for a nonexistent paint predecessor");
    require(gpu_paint_snapshot_predecessor_action(
                true, true, false, false) == PredecessorAction::Proceed,
        "an exact published predecessor must allow the next Store commit");
    require(gpu_paint_snapshot_predecessor_action(
                true, false, true, false) == PredecessorAction::Wait,
        "a slow exact predecessor must defer Store commit before TakeSnapshot");
    require(gpu_paint_snapshot_predecessor_action(
                true, false, true, true) == PredecessorAction::Reject &&
            gpu_paint_snapshot_predecessor_action(
                true, false, false, false) == PredecessorAction::Reject,
        "failed predecessor publication must not merge two strokes into one snapshot");

    // A delayed GPU fence must yield, never turn Pending into a failure or
    // spin faster as time passes. Real work immediately ends that backoff.
    int interval = 1;
    for (int expected : {2, 4, 8, 8, 8}) {
        interval = gpu_paint_next_progress_interval_ms(interval, true, false);
        require(interval == expected, "uncompleted GPU work must back off with a finite cap");
    }
    interval = gpu_paint_next_progress_interval_ms(interval, true, true);
    require(interval == 1, "a new dispatch, READY or checkpoint must resume promptly");
    require(gpu_paint_next_progress_interval_ms(interval, false, false) == 16 &&
        gpu_paint_next_progress_interval_ms(interval, false, true) == 16,
        "a CPU receipt wait must not become a high-rate GPU polling loop");
    require(gpu_paint_next_progress_interval_ms(16, true, true) == 1,
        "a GPU checkpoint launched during finalization must leave CPU wait cadence");
    require(gpu_paint_next_progress_interval_ms(std::numeric_limits<int>::max(), true, false) == 8,
        "delay calculation must remain bounded without integer overflow");

    // Already-ready CPU transitions may run together, but an unsignaled fence
    // or CPU worker wait cannot turn into polling within the same callback.
    require(!gpu_paint_continue_ready_steps(1, 0, false) &&
        !gpu_paint_allow_immediate_progress(0, 0, false),
        "a no-progress wait must yield to the timer without an immediate retry");
    unsigned steps = 1;
    while (gpu_paint_continue_ready_steps(steps, 0, true)) ++steps;
    require(steps == 4, "ready work must remain bounded even if the clock does not advance");
    require(!gpu_paint_continue_ready_steps(1, 2000, true),
        "a slow step must prevent another step in the same callback");
    unsigned posted = 0;
    while (gpu_paint_allow_immediate_progress(posted, 0, true)) ++posted;
    require(posted == 4 && !gpu_paint_allow_immediate_progress(1, 4000, true),
        "productive event chains must yield on either callback count or wall time");
    require(gpu_paint_allow_immediate_progress(0, 0, true) &&
        gpu_paint_next_progress_interval_ms(8, true, false) == 8 &&
        gpu_paint_next_progress_interval_ms(1, false, true) == 16,
        "a fresh productive burst must not change GPU backoff or CPU wait cadence");
}

static void check_working_progress_evidence()
{
    GpuPaintPersistentHierarchyWorkingRuntime runtime;
    auto before = gpu_paint_persistent_hierarchy_working_progress_key(runtime);
    runtime.continuation_pause_count = 2'281'956u;
    require(!gpu_paint_progress_can_continue(GpuPaintProgressWait::Owner,
            before != gpu_paint_persistent_hierarchy_working_progress_key(runtime)),
        "repeating an unchanged admission denial must not request immediate GUI callbacks");
    runtime.cow_override_page_capacity_hint = 65'536u;
    require(gpu_paint_progress_can_continue(GpuPaintProgressWait::Owner,
            before != gpu_paint_persistent_hierarchy_working_progress_key(runtime)),
        "an actual capacity adjustment may immediately retry admission");
    before = gpu_paint_persistent_hierarchy_working_progress_key(runtime);
    ++runtime.continuation_pause_count;
    runtime.cow_override_page_capacity_hint = 65'536u;
    require(before == gpu_paint_persistent_hierarchy_working_progress_key(runtime),
        "reinstalling the same capacity must not count as progress");
    runtime.continuation_segment_batch_limit = 1u;
    require(before != gpu_paint_persistent_hierarchy_working_progress_key(runtime),
        "a smaller dispatch quantum must remain eligible for retry");
    before = gpu_paint_persistent_hierarchy_working_progress_key(runtime);
    ++runtime.completion_receipt_serial;
    require(before != gpu_paint_persistent_hierarchy_working_progress_key(runtime) &&
        !gpu_paint_progress_can_continue(GpuPaintProgressWait::GpuFence, true),
        "real GPU submission advances progress but must still wait for its fence");
}

static void check_progress_wait_classification()
{
    using Wait = GpuPaintProgressWait;
    require(!gpu_paint_progress_can_continue(Wait::GpuFence, true),
        "a newly submitted batch must not trigger an immediate premature fence poll");
    require(!gpu_paint_progress_can_continue(Wait::CpuWorker, true),
        "archive CPU preparation must yield even if its launch changed progress");
    require(gpu_paint_progress_can_continue(Wait::Owner, true) &&
        !gpu_paint_progress_can_continue(Wait::Owner, false),
        "only productive owner work can use the bounded immediate path");
    require(gpu_paint_next_wait_interval_ms(16, Wait::CpuWorker, Wait::GpuFence, false) == 1 &&
        gpu_paint_next_wait_interval_ms(8, Wait::Owner, Wait::GpuFence, false) == 1,
        "archive fences must leave previous backoff without a new receipt serial");
    require(gpu_paint_next_wait_interval_ms(1, Wait::GpuFence, Wait::CpuWorker, true) == 16 &&
        gpu_paint_next_wait_interval_ms(16, Wait::CpuWorker, Wait::CpuWorker, false) == 16,
        "CPU preparation must not inherit the short GPU deadline");
    require(gpu_paint_next_wait_interval_ms(16, Wait::CpuWorker, Wait::CpuWorker, false, true) == 4 &&
        gpu_paint_next_wait_interval_ms(8, Wait::GpuFence, Wait::GpuFence, false, true) == 2,
        "frozen height join must use bounded CPU/GPU deadlines without an immediate spin");
    unsigned misses = 0;
    int quick = 1;
    for (int expected : {1, 2, 4, 8, 8}) {
        quick = gpu_paint_geometry_poll_interval(
            gpu_paint_next_wait_interval_ms(quick, Wait::GpuFence, Wait::GpuFence, false),
            misses, Wait::GpuFence, false, true);
        require(quick == expected, "sealed geometry needs one early retry and bounded slow-fence backoff");
    }
    require(gpu_paint_geometry_poll_interval(1, misses, Wait::GpuFence, true, true) == 1 &&
            gpu_paint_geometry_poll_interval(2, misses, Wait::GpuFence, false, true) == 1 &&
            gpu_paint_geometry_poll_interval(16, misses, Wait::CpuWorker, false, true) == 16 &&
            gpu_paint_geometry_poll_interval(2, misses, Wait::GpuFence, false, false) == 2,
        "progress must rearm the short retry without accelerating Fill or CPU preparation");
    int delay = 1;
    for (int expected : {2, 4, 8, 8}) {
        delay = gpu_paint_next_wait_interval_ms(delay, Wait::GpuFence, Wait::GpuFence, false);
        require(delay == expected, "a stuck GPU fence must back off instead of flooding GUI events");
    }
    delay = 4;
    for (int expected : {16, 32, 64, 100, 100}) {
        delay = gpu_paint_next_wait_interval_ms(delay, Wait::CpuWorker,
            Wait::CpuWorker, false, false, true);
        require(delay == expected,
            "non-height immutable CPU work must preserve its bounded backoff");
    }
    for (const int previous : {-1, 0, 1, 2, 4, 16, 32, 64, 100,
             std::numeric_limits<int>::max()})
        for (const auto before : {Wait::Owner, Wait::CpuWorker, Wait::GpuFence})
            for (const bool progress : {false, true})
                require(gpu_paint_next_wait_interval_ms(previous, before,
                    Wait::CpuWorker, progress, true, true) == 2,
                    "frozen Height CPU joins must keep a positive bounded timer deadline");
    require(gpu_paint_next_wait_interval_ms(100, Wait::CpuWorker,
                Wait::CpuWorker, true, false, true) == 16 &&
            gpu_paint_next_wait_interval_ms(100, Wait::CpuWorker,
                Wait::CpuWorker, true, true, true) == 2 &&
            gpu_paint_next_wait_interval_ms(100, Wait::CpuWorker,
                Wait::GpuFence, false, true, true) == 1 &&
            gpu_paint_next_wait_interval_ms(100, Wait::GpuFence,
                Wait::GpuFence, false, true, true) == 2,
        "CPU progress and a newly submitted height fence must end immutable worker backoff");
    require(gpu_paint_next_immutable_cpu_wait_interval_ms(
                std::numeric_limits<int>::max(), false) == 100,
        "immutable CPU backoff must saturate without overflowing");
    require(gpu_paint_immutable_wait_idle_refresh_delay_ms(50'000u, 0u, false) == 0 &&
            gpu_paint_immutable_wait_idle_refresh_delay_ms(150'000u, 100'000u, true) == 0 &&
            gpu_paint_immutable_wait_idle_refresh_delay_ms(150'000u, 100'000u, false) == 50 &&
            gpu_paint_immutable_wait_idle_refresh_delay_ms(199'999u, 100'000u, false) == 1 &&
            gpu_paint_immutable_wait_idle_refresh_delay_ms(200'000u, 100'000u, false) == 0,
        "private idle refresh must stay bounded while input and first/final frames bypass it");
    require(gpu_paint_immutable_wait_idle_refresh_delay_ms(100'000u, 150'000u, false) == 0,
        "a replaced presentation clock must not underflow the idle delay");
}

// Source-only regression for the notification helper; no GL or wx events.
// Generous bounds test cancellation/liveness, not OS timer precision.
static void check_progress_wakeup_lifecycle()
{
    using namespace std::chrono;
    std::atomic<unsigned> calls {0u};
    std::promise<std::thread::id> fired;
    GpuPaintProgressDelivery deadline_receipt;
    auto receipt = fired.get_future();
    const auto owner = std::this_thread::get_id();
    const int frozen_height_delay = gpu_paint_next_wait_interval_ms(100,
        GpuPaintProgressWait::CpuWorker, GpuPaintProgressWait::CpuWorker,
        false, true, true);
    require(frozen_height_delay == 2, "the timer fixture must use the frozen Height join deadline");
    {
        GpuPaintProgressWakeup wake([&](const GpuPaintProgressDelivery& receipt) {
            if (calls.fetch_add(1u) == 0u) {
                deadline_receipt = receipt;
                fired.set_value(std::this_thread::get_id());
            }
        });
        require(wake.StartOnce(60000) && wake.StartOnce(frozen_height_delay),
            "the frozen Height deadline must replace the old one");
        require(receipt.wait_for(seconds(5)) == std::future_status::ready,
            "the replaced short deadline must notify without waiting for the old deadline");
        require(receipt.get() != owner, "the helper must only notify from its own thread");
    }
    require(calls.load() == 1u, "a one-shot notification must stop until explicitly rearmed");
    require(deadline_receipt.notification_id == 2u && deadline_receipt.due_us != 0u &&
        deadline_receipt.notified_us >= deadline_receipt.due_us && deadline_receipt.notifier_tid != 0u,
        "replacement deadline identity and actual notification time must survive delivery");
    const auto cancel_started = steady_clock::now();
    {
        GpuPaintProgressWakeup wake([&](const GpuPaintProgressDelivery&) { ++calls; });
        require(wake.StartOnce(60000), "long cancellation deadline must be admitted");
    }
    require(steady_clock::now() - cancel_started < seconds(5) && calls.load() == 1u,
        "destruction must cancel the sleep and join without a GUI acknowledgement");
    std::promise<void> recovered;
    auto recovery = recovered.get_future();
    calls = 0u;
    {
        GpuPaintProgressWakeup wake([&](const GpuPaintProgressDelivery&) {
            if (calls.fetch_add(1u) == 0u) throw std::runtime_error("simulated event allocation failure");
            recovered.set_value();
        });
        require(wake.StartOnce(1) && recovery.wait_for(seconds(5)) == std::future_status::ready,
            "notification failure must retry cancellably instead of losing the stroke wakeup");
    }
    require(calls.load() == 2u, "successful retry must remain one-shot");
}

static void check_owner_notification_lifecycle()
{
#ifdef _WIN32
    using Notification = GpuPaintProgressWakeup::Notification;
    unsigned calls = 0u, fallbacks = 0u;
    bool native = false, owner_thread = true, nested = false, inside = false;
    bool evidence_valid = true;
    const auto owner = std::this_thread::get_id();
    const auto pump = [] {
        MSG message;
        while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }
    };
    Notification delivery;
    const auto receipt = [](uint64_t id) {
        GpuPaintProgressDelivery value;
        value.notification_id = id;
        value.wake_backend = "test";
        return value;
    };
    delivery = GpuPaintProgressWakeup::MakeOwnerNotification(
        [&](const GpuPaintProgressDelivery& observed) {
            owner_thread = owner_thread && std::this_thread::get_id() == owner;
            evidence_valid = evidence_valid && observed.post_begin_us != 0u &&
                observed.post_end_us >= observed.post_begin_us &&
                observed.window_entered_us >= observed.post_begin_us &&
                observed.window_tid == ::GetCurrentThreadId() &&
                std::string(observed.delivery_backend) == "windows_owner_message";
            nested = nested || inside;
            inside = true;
            if (++calls == 1u) {
                evidence_valid = evidence_valid && observed.notification_id == 1u && observed.coalesced == 1u;
                delivery(receipt(2u));
                pump(); // A nested loop must not reenter the current callback.
            } else {
                evidence_valid = evidence_valid && observed.notification_id == 2u &&
                    observed.nested_deferrals == 1u && observed.reposts == 1u &&
                    observed.first_window_us <= observed.window_entered_us;
                delivery = {}; // Finish/cancel while the callback is active.
            }
            inside = false;
        }, [&](const GpuPaintProgressDelivery&) { ++fallbacks; }, native);
    require(native, "Windows owner message target creation failed");
    std::thread worker([&] { delivery(receipt(1u)); delivery(receipt(1u)); });
    worker.join();
    require(calls == 0u, "notification worker must never execute owner work");
    pump();
    require(calls == 2u && owner_thread && !nested && fallbacks == 0u && !delivery && evidence_valid,
        "owner delivery must coalesce, defer nested loops, and survive callback cancellation");
    delivery = GpuPaintProgressWakeup::MakeOwnerNotification(
        [&](const GpuPaintProgressDelivery&) { ++calls; }, [&](const GpuPaintProgressDelivery&) { ++fallbacks; }, native);
    delivery(receipt(3u));
    delivery = {};
    pump();
    require(calls == 2u && fallbacks == 0u,
        "destroyed owner target must discard queued work without GUI acknowledgement");
#endif
}

static void check_height_archive_window()
{
    using Reason = GpuPaintPersistentHierarchyWorkingAdmissionReason;
    require(gpu_paint_archive_join_may_defer_compaction(Reason::ArchiveWindow, Reason::None, false),
        "normal first-window sealing must preserve the admitted prefix even while its GPU/CPU work is pending");
    require(gpu_paint_archive_join_may_defer_compaction(Reason::None, Reason::None, false),
        "terminal sealing must preserve its admitted prefix");
    require(!gpu_paint_archive_join_may_defer_compaction(Reason::ArchiveWindow, Reason::None, true),
        "a published checkpoint must still rebase before the next dispatch");
    for (const auto pressure : {Reason::CowCapacity, Reason::CowLayout,
             Reason::ScratchBudget, Reason::ResidencyBudget, Reason::DeviceLimit,
             Reason::HostByteBudget, Reason::HostNodeBudget, Reason::CheckpointAuthority}) {
        require(!gpu_paint_archive_join_may_defer_compaction(pressure, Reason::None, false) &&
            !gpu_paint_archive_join_may_defer_compaction(Reason::ArchiveWindow, pressure, false),
            "real admission/identity pressure must retain compaction fallback");
    }
    const auto narrow = gpu_paint_persistent_hierarchy_working_options_for_source(8461756, true, 256ull << 20, false, true);
    const auto medium = gpu_paint_persistent_hierarchy_working_options_for_source(8461756, true, 1ull << 30, false, true);
    const auto ample = gpu_paint_persistent_hierarchy_working_options_for_source(8461756, true, 2298478592ull, false, true);
    const auto huge = gpu_paint_persistent_hierarchy_working_options_for_source(8461756, true, UINT64_MAX, false, true);
    require(narrow.archive_checkpoint_pages < medium.archive_checkpoint_pages &&
        medium.archive_checkpoint_pages < ample.archive_checkpoint_pages, "archive scheduling should scale with the actual policy");
    require(huge.archive_checkpoint_pages <= huge.cow_override_page_initial_capacity &&
        ample.archive_checkpoint_pages <= ample.cow_override_page_max_capacity, "bounded resume windows must preserve existing growth ceilings");
    require(ample.max_cell_visits == narrow.max_cell_visits &&
        ample.max_segment_cell_tests == narrow.max_segment_cell_tests &&
        ample.total_residency_budget_bytes == 2298478592ull, "window policy cannot enlarge dispatch watchdogs or residency admission");
    const auto brush = gpu_paint_persistent_hierarchy_working_options_for_source(8461756, false, 2298478592ull, false, true);
    require(brush.archive_checkpoint_pages == 65536u && !brush.archive_page_checkpoints,
        "brush keeps its bounded window without automatic height checkpoint scheduling");
    const auto fast = gpu_paint_persistent_hierarchy_working_options_for_source(
        8461756u, true, 2298478592ull, false, true);
    require(fast.cow_override_page_initial_capacity == fast.archive_checkpoint_pages &&
        fast.cow_override_page_initial_capacity <= fast.cow_override_page_max_capacity &&
        fast.cow_override_page_minimum_capacity <= fast.cow_override_page_initial_capacity &&
        fast.max_segments_per_continuation_slice == 64u &&
        fast.max_segments_per_catch_up_slice == 128u &&
        fast.max_cell_visits == ample.max_cell_visits,
        "fast startup must use the selected window without enlarging watchdogs");
    const auto startup = [&](uint64_t work, bool known) {
        return gpu_paint_height_startup_page_capacity(fast.cow_override_page_initial_capacity,
            fast.cow_override_page_minimum_capacity, work, known);
    };
    require(gpu_paint_height_replay_page_capacity(262144u, 4194304u, 848440u) == 851968u &&
            gpu_paint_height_replay_page_capacity(393216u, 4194304u, 16u) == 393216u &&
            gpu_paint_height_replay_page_capacity(65536u, 262144u, UINT64_MAX) == 262144u &&
            gpu_paint_height_replay_page_capacity(1024u, 0u, 65000u) == 1024u,
        "Private height replay accounts for all accepted roots within the window without shrinking the initial preference");
    require(startup(0u, false) == 262144u,
        "unknown input must keep an ordinary startup reserve without preallocating the full height window");
    require(startup(0u, true) == fast.cow_override_page_minimum_capacity,
        "uniform height roots do not require a dense boundary Page reserve");
    require(startup(65537u, true) == 131072u,
        "small refinement demand must round to a bounded Page bucket");
    require(startup(UINT64_MAX, true) == fast.cow_override_page_initial_capacity,
        "dense boundary demand must preserve the large checkpoint preference without overflow");
    require(gpu_paint_height_startup_page_capacity(65536u, 65536u, 0u, false) == 65536u &&
        gpu_paint_height_startup_page_capacity(0u, 65536u, 0u, true) == 0u,
        "startup selection cannot increase the admitted preference or authorize invalid capacity");
}

static void check_cumulative_residency()
{
    constexpr uint64_t budget = 1024ull * 1024ull * 1024ull;
    constexpr uint64_t block_limit = 2147483647u;
    constexpr uint64_t texture_limit = 128ull * 1024ull * 1024ull;
    // Recorded cylinder: 1440 source triangles, 1,677,229 canonical pages.
    // The old 1,333,333-page allocator default rejected a valid committed value.
    const uint32_t pages = gpu_paint_persistent_hierarchy_page_capacity_limit(
        1440u, 0u, budget, block_limit, texture_limit);
    require(pages >= 1677229u, "cumulative height result must be restageable");
    const uint64_t image_bytes = sizeof(GpuPaintPersistentHierarchyGpuHeader) +
        1440u * sizeof(GpuPaintPersistentHierarchyRoot) + uint64_t(pages) *
        (sizeof(GpuPaintSparseChildBlock) + sizeof(GpuPaintSparsePoolSlot));
    require(2u * image_bytes <= budget, "replacement reserve must fit budget");
    require(gpu_paint_persistent_hierarchy_page_capacity_limit(
        1440u, budget, budget, block_limit, texture_limit) == 0u,
        "retained images must count against admission");
    require(gpu_paint_persistent_hierarchy_page_capacity_limit(
        1440u, 0u, 0u, block_limit, texture_limit) == 0u,
        "zero budget must reject");
    require(gpu_paint_persistent_hierarchy_page_capacity_limit(
        1440u, 0u, budget, 64u * 4096u, texture_limit) <= 4096u,
        "SSBO block limit must remain enforced");
    require(gpu_paint_persistent_hierarchy_page_capacity_limit(
        1440u, 0u, budget, block_limit, 16u * 4096u) <= 4096u,
        "texture addressing limit must remain enforced");
    require(gpu_paint_persistent_hierarchy_page_capacity_limit(
        1440u, 0u, budget, block_limit, 100u) == 0u,
        "root buffer must fit as well as child pages");
    require(gpu_paint_persistent_hierarchy_page_capacity_limit(
        std::numeric_limits<uint64_t>::max(), 0u, budget,
        block_limit, texture_limit) == 0u, "root byte arithmetic must not wrap");
}

static void check_store_single_image_residency()
{
    constexpr uint64_t budget = 1ull << 30;
    constexpr uint64_t blocks = 2147483647u, texels = 268435455u;
    constexpr uint64_t roots = 8461756u, pages = 6276414u;
    const auto image_bytes = sizeof(GpuPaintPersistentHierarchyGpuHeader) +
        roots * sizeof(GpuPaintPersistentHierarchyRoot) + pages *
        (sizeof(GpuPaintSparseChildBlock) + sizeof(GpuPaintSparsePoolSlot));
    require(image_bytes < budget && 2u * image_bytes > budget,
        "recorded single image must fit while a full duplicate does not");
    require(gpu_paint_persistent_hierarchy_page_capacity_limit(
        roots, 384u, budget, blocks, texels) < pages, "recorded old rejection");
    // Include a retained verified archive view while its replacement loads.
    constexpr uint64_t retained = 180ull << 20;
    const auto limit = gpu_paint_persistent_hierarchy_page_capacity_limit(
        roots, retained, budget, blocks, texels, false);
    require(limit >= pages, "Store staging must use real overlap, not a duplicate reserve");
    uint64_t peak = 0;
    require(gpu_paint_persistent_hierarchy_admit_peak_residency(
        retained, image_bytes, budget, peak) && peak == retained + image_bytes,
        "retained paged view and staged image must both be charged");
    require(gpu_paint_persistent_hierarchy_page_capacity_limit(
        roots, budget - image_bytes + 1u, budget, blocks, texels, false) < pages,
        "removing the hypothetical reserve must not bypass actual byte pressure");
    require(gpu_paint_persistent_hierarchy_page_capacity_limit(
        roots, 0u, budget, blocks, 16u * 4096u, false) == 0u,
        "single-image roots must still fit the driver's texture limit");
}

static void check_store_view_residency()
{
    // CPU metadata only: no fake GL names are made renderer-resident.
    constexpr uint64_t image_bytes = 806476832u; // pid=28148, revision=2
    GpuPaintPersistentHierarchyRuntime runtime;
    runtime.committed.resident_bytes = image_bytes;
    runtime.committed.reserve_replacement = false;
    const auto view = gpu_paint_persistent_hierarchy_committed_view(runtime);
    require(!view.resident && view.owner_resident_bytes == image_bytes,
        "a single Store slot must not regain the hypothetical full-image reserve");
    runtime.candidate.resident_bytes = 123456u;
    require(gpu_paint_persistent_hierarchy_committed_view(runtime).owner_resident_bytes ==
        image_bytes + 123456u, "private and retired GL slots must still be charged");
    std::swap(runtime.committed, runtime.candidate);
    require(gpu_paint_persistent_hierarchy_candidate_view(runtime).owner_resident_bytes ==
        image_bytes + 123456u, "Store allocation policy must follow the slot");
    runtime.candidate.reserve_replacement = true;
    require(gpu_paint_persistent_hierarchy_candidate_view(runtime).owner_resident_bytes ==
        2u * image_bytes, "shadow slot must retain its original replacement policy");
    runtime.committed.resident_bytes = std::numeric_limits<uint64_t>::max();
    require(gpu_paint_persistent_hierarchy_candidate_view(runtime).owner_resident_bytes ==
        std::numeric_limits<uint64_t>::max(), "owner byte arithmetic must not wrap");
}

static void check_adaptive_host_budget()
{
    const auto lower_ram_host = gpu_paint_host_resource_budget_for_memory(8ull << 30u);
    const auto recorded = gpu_paint_host_resource_budget_for_memory(50544685056ull);
    require(recorded.compatibility_bytes > lower_ram_host.compatibility_bytes,
        "larger machines must not retain a fixed 2 GiB compatibility ceiling");
    require(recorded.hierarchy_nodes == lower_ram_host.hierarchy_nodes,
        "logical index capacity must not depend on a map-node memory estimate");
    require(recorded.compatibility_bytes >= 2184898272ull,
        "recorded four-band plan must fit the process quota before live admission");
    const auto maximum = gpu_paint_host_resource_budget_for_memory(
        std::numeric_limits<uint64_t>::max());
    require(uint64_t(maximum.hierarchy_nodes) * 4u <=
        std::numeric_limits<uint32_t>::max(), "derived counts must preserve index limits");
}

static void check_consecutive_height_capacity()
{
    // pid=29864, stroke 6: all baseline nodes plus four children for every
    // final COW page is a conservative bound before unreachable-page removal.
    // All 720 touched roots already exist in the committed cylinder baseline.
    constexpr uint64_t baseline_nodes = 7756560u;
    constexpr uint64_t final_cow_pages = 1472400u;
    constexpr uint64_t result_bound = baseline_nodes + 4u * final_cow_pages;
    require(result_bound > 8500000u, "fixture must cross the former Store ceiling");
    require(result_bound <= gpu_paint_sparse_hierarchy_node_budget(),
        "consecutive cylinder bands must fit the logical Store contract");
    const auto compatibility = gpu_paint_hierarchy_compatibility_consumer_budget();
    require(gpu_paint_sparse_hierarchy_node_budget() <= compatibility.max_nodes &&
        gpu_paint_sparse_hierarchy_node_budget() <= compatibility.max_leaves,
        "Store count admission must not outgrow exact export count admission");
    // PID30064 exported 4,352,113 roots after height strokes and Clear/Undo.
    // Its v5 output fit the byte quota but hit the former unrelated 4M cap.
    constexpr uint64_t exit_roots = 4352113u;
    require(exit_roots <= compatibility.max_materialized_facets &&
        gpu_paint_sparse_hierarchy_node_budget() <= compatibility.max_materialized_facets &&
        compatibility.max_materialized_facets <= uint64_t(std::numeric_limits<int>::max()),
        "accepted Store roots must fit export counts without exceeding signed facet indexes");
    require(compatibility.max_accounted_bytes == (1ull << 30u),
        "aligned facet admission must not increase the synchronous byte budget");
    // Four explicit children per Mixed page. Count all nodes as potential
    // children for a conservative page estimate; retain the usual headroom.
    const uint64_t pages = (result_bound + 3u) / 4u + 262144u;
    require(pages <= gpu_paint_persistent_hierarchy_page_capacity_limit(
        1440u, 0u, 1024ull * 1024ull * 1024ull,
        2147483647u, 128ull * 1024ull * 1024ull),
        "recorded cumulative result must fit the unchanged mirror budget");
}

static void check_publication_lease(SurfacePaintState default_state)
{
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport report;
    require(registry.reset_project(7u, report) ==
        GpuPaintAuthorityProjectStatus::Applied, "project initialization failed");
    SurfacePaintRevision revision;
    revision.mesh_revision = 1u;
    revision.domain_revision = 1u;
    revision.commit_revision = 3u;
    revision.stroke_id = 3u;
    SurfacePaintSparseStructuralStore store;
    require(SurfacePaintSparseStructuralStore::build(revision,
        gpu_paint_sparse_hierarchy_node_budget(), SurfacePaintSparseHierarchy(default_state), store) ==
        SurfacePaintSparseStructuralStoreStatus::Applied, "Store initialization failed");
    GpuPaintSparseHierarchyStoreOwner owner;
    owner.initialized = true;
    owner.facet_count = 1440u;
    owner.last_stroke_id = 3u;
    owner.store = std::move(store);

    GpuPaintAuthorityProjectClaim claim;
    claim.key.project_identity = 7u;
    claim.key.object_id = 52u;
    claim.key.volume_id = 56u;
    claim.key.mesh_hash = 123u;
    claim.authority.volume_id = claim.key.volume_id;
    claim.authority.mesh_hash = claim.key.mesh_hash;
    claim.authority.store_revision = revision;
    claim.authority.store_identity = owner.store.identity();
    require(registry.claim_canonical_store(claim, owner, report) ==
        GpuPaintAuthorityProjectStatus::Applied, "canonical claim failed");

    GpuPaintSparseHierarchyStoreOwner leased;
    GpuPaintAuthorityModelVolumeKey scene_key;
    const auto scene_status = registry.lease_canonical_store_for_scene_render(
        7u, 52u, 56u, 1440u, scene_key, leased, report);
    require(scene_status == (default_state == SurfacePaintState::Inherited ?
        GpuPaintAuthorityProjectStatus::Ready : GpuPaintAuthorityProjectStatus::NotApplicable),
        "scene overlay must keep its Inherited-only contract");
    require(registry.lease_canonical_store_for_scene_render(
        7u, 52u, 56u, 1440u, scene_key, leased, report, true) ==
            GpuPaintAuthorityProjectStatus::Ready &&
        leased.store.hierarchy().default_state() == default_state,
        "whole-source replacement must retain the complete default state");
    require(registry.lease_canonical_store_for_compatibility_publication(
        claim.key, 1440u, 1u, 1u, leased, report) == GpuPaintAuthorityProjectStatus::Ready,
        "complete publication must accept every default state");
    require(report.core_status == SurfacePaintAuthorityObligationStatus::PublicationRequired &&
        leased.store.identity() == owner.store.identity() && leased.store.revision() == revision &&
        leased.store.hierarchy_shared() == owner.store.hierarchy_shared() &&
        leased.store.history_size() == 0u, "lease must share the exact pending value without history");

    auto stale = claim.key;
    ++stale.mesh_hash;
    require(registry.lease_canonical_store_for_compatibility_publication(
        stale, 1440u, 1u, 1u, leased, report) == GpuPaintAuthorityProjectStatus::ObjectMismatch,
        "replacement geometry must reject stale handoff");
    require(registry.lease_canonical_store_for_compatibility_publication(
        claim.key, 1440u, 2u, 1u, leased, report) == GpuPaintAuthorityProjectStatus::CoreRejected,
        "replacement revision must reject stale handoff");
    require(leased.store.identity() == owner.store.identity(), "failed lease must not mutate output");

    // Publication proof fixture: no huge compatibility geometry is necessary
    // to exercise the scene's route/token/Store identity admission boundary.
    GpuPaintAuthorityProjectPublication publication;
    publication.key = claim.key;
    publication.authority.claim = claim.authority;
    publication.authority.annotation_token = 567u;
    SurfacePaintCompatibilityBarrierRequest request;
    request.volume_id = claim.key.volume_id;
    request.mesh_revision = revision.mesh_revision;
    request.domain_revision = revision.domain_revision;
    request.commit_revision = revision.commit_revision;
    request.store_logical_hash = request.expected_hierarchy_hash = owner.store.identity().visible_hash;
    request.committed_snapshot_published = true;
    request.has_pending_work = false;
    SurfacePaintCompatibilityBarrierToken proof;
    proof.hierarchy_hash = request.expected_hierarchy_hash;
    proof.materialization_plan_hash = 1234u;
    proof.facet_count = 1440u;
    require(surface_paint_rebase_compatibility_barrier_token(request, proof,
        1440u, publication.authority.barrier) == SurfacePaintCompatibilityResult::Success,
        "publication proof setup failed");
    require(registry.publish(publication, report) == GpuPaintAuthorityProjectStatus::Applied,
        "published scene fixture failed");
    require(registry.lease_canonical_store_for_scene_render(
        7u, 52u, 56u, 1440u, scene_key, leased, report, true) ==
            GpuPaintAuthorityProjectStatus::NotApplicable,
        "published replacement without live annotation proof must reject");
    require(registry.lease_canonical_store_for_scene_render(
        7u, 52u, 56u, 1440u, scene_key, leased, report, true, 568u) ==
            GpuPaintAuthorityProjectStatus::CoreRejected && report.core_status ==
            SurfacePaintAuthorityObligationStatus::AnnotationMismatch,
        "stale annotation must not render a published Store");
    require(registry.lease_canonical_store_for_scene_render(
        7u, 52u, 56u, 1440u, scene_key, leased, report, true, 567u) ==
            GpuPaintAuthorityProjectStatus::Ready &&
        leased.store.hierarchy_shared() == owner.store.hierarchy_shared() &&
        leased.store.history_size() == 0u,
        "matching published replacement must reuse Store without geometry expansion");
    require(registry.lease_canonical_store_for_compatibility_publication(
        claim.key, 1440u, 1u, 1u, leased, report) ==
            GpuPaintAuthorityProjectStatus::NotApplicable,
        "scene retention must not restart compatibility publication");
}

static void check_worker_prepared_store(bool erase = false)
{
    SurfacePaintRevision before;
    before.mesh_revision = before.domain_revision = before.commit_revision = 1u;
    SurfacePaintSparseStructuralStore baseline;
    SurfacePaintSparseHierarchy initial;
    if (erase) {
        require(initial.write_uniform(surface_paint_root_cell_key(0u), SurfacePaintState::Material4) &&
                initial.write_uniform(surface_paint_root_cell_key(1u), SurfacePaintState::Material3),
                "erase baseline must contain independent painted regions");
    }
    require(SurfacePaintSparseStructuralStore::build(before,
        gpu_paint_sparse_hierarchy_node_budget(), initial, baseline) ==
        SurfacePaintSparseStructuralStoreStatus::Applied, "worker baseline failed");
    GpuPaintSparseHierarchyStoreOwner owner;
    owner.initialized = true;
    owner.facet_count = 1440u;
    owner.store = std::move(baseline);
    const auto before_identity = owner.store.identity();
    const auto prepare = [frozen = owner, erase]() {
        auto result = std::make_shared<SurfacePaintSparseHierarchy>(frozen.store.hierarchy());
        const auto root = surface_paint_root_cell_key(0u);
        require(result->write_uniform(root, erase ? SurfacePaintState::Unpainted : SurfacePaintState::Material2),
                "worker paint/erase failed");
        const auto snapshot = result->snapshot();
        require(surface_paint_hierarchy_from_canonical_snapshot(snapshot, *result),
                "worker result must match its normalized snapshot");
        SurfacePaintSparseStructuralIdentity identity;
        require(surface_paint_sparse_structural_identity(snapshot, identity), "worker identity failed");
        GpuPaintSparseHierarchyStoreCandidate candidate;
        GpuPaintSparseHierarchyStorePrepareReport report;
        const auto status = gpu_paint_prepare_sparse_hierarchy_store_candidate_private_next(
            frozen, frozen.store.hierarchy(), frozen.store.hierarchy().snapshot(),
            frozen.store.identity(), snapshot, identity, identity.visible_hash, result,
            1u, 1u, 1u, 2u, 1u, 1440u, {root}, gpu_paint_sparse_hierarchy_node_budget(),
            candidate, report);
        require(status == GpuPaintSparseHierarchyStoreBridgeStatus::Prepared,
            (std::string("worker preparation failed: ") + gpu_paint_sparse_hierarchy_store_bridge_status_name(report.status) + " core=" + std::to_string(int(report.structural_status)) + " erase=" + std::to_string(erase)).c_str());
        return candidate;
    };
    auto future = std::async(std::launch::async, prepare);
    auto candidate = future.get();
    require(owner.store.identity() == before_identity && owner.store.revision() == before &&
        owner.store.undo_depth() == 0u && owner.store.redo_depth() == 0u,
        "worker preparation must preserve live authority and both history stacks until publication");
    auto stale_owner = owner;
    ++stale_owner.last_stroke_id;
    require(gpu_paint_publish_sparse_hierarchy_store_candidate(stale_owner, candidate, 2u) ==
        GpuPaintSparseHierarchyStoreBridgeStatus::PublishRejected,
        "a newer live stroke must reject the worker result");
    require(gpu_paint_publish_sparse_hierarchy_store_candidate(owner, candidate, 2u) ==
        GpuPaintSparseHierarchyStoreBridgeStatus::Published,
        "matching worker candidate must publish through the original CAS");
    if (erase) {
        SurfacePaintState erased = SurfacePaintState::Invalid, untouched = SurfacePaintState::Invalid;
        require(owner.store.hierarchy().resolve_visible_state(surface_paint_root_cell_key(0u), erased) &&
                erased == SurfacePaintState::Unpainted &&
                owner.store.hierarchy().resolve_visible_state(surface_paint_root_cell_key(1u), untouched) &&
                untouched == SurfacePaintState::Material3,
                "erase must publish Unpainted while preserving paint outside the stroke");
    }
    require(owner.store.undo_depth() == 1u, "worker preparation must preserve undo history");
    require(owner.store.undo() == SurfacePaintSparseStructuralStoreStatus::Applied &&
        owner.store.identity() == before_identity, "undo must restore the original value");
    require(owner.store.redo() == SurfacePaintSparseStructuralStoreStatus::Applied &&
        owner.store.identity() != before_identity, "redo must restore worker-prepared paint");
}

int main() try
{
    check_restored_page_baseline_ownership();
    check_working_commit_evidence();
    check_compatibility_volume_scope();
    check_finalization_scheduling();
    check_working_progress_evidence();
    check_progress_wait_classification();
    check_progress_wakeup_lifecycle();
    check_owner_notification_lifecycle();
    check_height_archive_window();
    check_adaptive_host_budget();
    check_cumulative_residency();
    check_store_single_image_residency();
    check_store_view_residency();
    check_consecutive_height_capacity();
    check_publication_lease(SurfacePaintState::Unpainted);
    check_publication_lease(SurfacePaintState::Material2);
    check_publication_lease(SurfacePaintState::Inherited);
    check_worker_prepared_store();
    check_worker_prepared_store(true);
    std::cout << "PASS height publication lease and cumulative residency admission\n";
}

catch (const std::exception& error)
{
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
}
