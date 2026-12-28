#include "ArchiveWorkerResult.hpp"
#include "../Compute/ComputeBackend.hpp"
#include "PersistentHierarchyWorkingRuntime.hpp"
#include "../Operations/HeightRange.hpp"
#include "../Operations/RegionEdit.hpp"
#include "../Policy/MemoryBudget.hpp"
#ifdef __APPLE__
#include "../Policy/MetalMemoryBudget.hpp"
#endif
#include "../Diagnostics/MemoryDiagnostics.hpp"
#include "HeightRootCompletion.hpp"
#include "BrushFacetBatchPolicy.hpp"
#include "WorkingCacheGrowthPolicy.hpp"
#include "../Archive/WorkingPageArchive.hpp"
#include "../Archive/WorkingPageCache.hpp"
#include "../Rendering/PagedStoreResidency.hpp"
#include "../Archive/CanonicalPageSource.hpp"
#include "../Authority/CanonicalPageReceipt.hpp"
#include "../Archive/CanonicalPageTraversal.hpp"
#include "AppendRebase.hpp"
#include "../Authority/SparseHierarchyStoreBridge.hpp"

#include "slic3r/GUI/OpenGLManager.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace Slic3r::GUI {
namespace {

constexpr size_t kMinimumBufferBytes = 16u;

uint64_t next_observation_incarnation() noexcept
{
    static std::atomic<uint64_t> serial{0u};
    return serial.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

// Region member records stay in the dense root/history append arenas. Only
// each span head participates in pinning, frontier and per-facet history.
// The wire builder validates member payloads; repeated scheduling walks only
// need a bounded span extent and never push every selected leaf key.
bool working_facet_root_span_count(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    const GpuPaintPersistentHierarchyWorkingSegmentGpuRecord& descriptor,
    uint32_t relative_root, uint32_t& count)
{
    if (descriptor.root_offset > wire.roots.size() ||
        descriptor.root_count > wire.roots.size() - descriptor.root_offset ||
        relative_root >= descriptor.root_count)
        return false;
    count = descriptor.operation == uint32_t(GpuPaintWorkingOperation::RegionCells) ?
        gpu_paint_region_span_count(wire.roots[descriptor.root_offset + relative_root]) : 1u;
    return count != 0u && count <= descriptor.root_count - relative_root;
}

template<class Visitor>
bool visit_working_facet_roots(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    const GpuPaintPersistentHierarchyWorkingSegmentGpuRecord& descriptor,
    Visitor&& visit)
{
    if (descriptor.root_offset > wire.roots.size() ||
        descriptor.root_count > wire.roots.size() - descriptor.root_offset)
        return false;
    for (uint32_t relative = 0u; relative < descriptor.root_count;) {
        uint32_t count = 0u;
        if (!working_facet_root_span_count(wire, descriptor, relative, count) ||
            !visit(descriptor.root_offset + relative, count))
            return false;
        relative += count;
    }
    return true;
}

// This is a CPU readback layout, not a new shader ABI. Each unchanged GPU
// record is copied byte-for-byte into its own standard-layout member.
struct WorkingCompletionReceipt {
    GpuPaintPersistentHierarchyGpuHeader header;
    GpuPaintPersistentHierarchyWorkingControlGpuRecord control;
};
static_assert(std::is_standard_layout_v<WorkingCompletionReceipt>);
static_assert(std::is_trivially_copyable_v<WorkingCompletionReceipt>);
constexpr size_t kWorkingCompletionReceiptBytes = sizeof(WorkingCompletionReceipt);
struct alignas(16) CopyBirthDiagnosticTail {
    uint32_t inherited_copy_events = 0u;
    uint32_t wrapped = 0u;
    uint32_t schema = 0x43420001u;
    uint32_t reserved = 0u;
};
struct CopyBirthControlStorage {
    GpuPaintPersistentHierarchyWorkingControlGpuRecord control;
    CopyBirthDiagnosticTail diagnostic;
};
struct CopyBirthCompletionReceipt {
    WorkingCompletionReceipt prefix;
    CopyBirthDiagnosticTail diagnostic;
};
static_assert(kWorkingCompletionReceiptBytes == 192u);
static_assert(sizeof(CopyBirthDiagnosticTail) == 16u);
static_assert(sizeof(CopyBirthControlStorage) == 112u);
static_assert(offsetof(CopyBirthControlStorage, diagnostic) == 96u);
static_assert(sizeof(CopyBirthCompletionReceipt) == 208u);
static_assert(offsetof(CopyBirthCompletionReceipt, diagnostic) == 192u);
static_assert(std::is_standard_layout_v<CopyBirthCompletionReceipt> &&
              std::is_trivially_copyable_v<CopyBirthCompletionReceipt>);

constexpr bool diagnostic_variant_valid(GpuPaintWorkingDiagnosticVariant variant) noexcept
{
    return variant == GpuPaintWorkingDiagnosticVariant::None ||
        variant == GpuPaintWorkingDiagnosticVariant::CopyBirthV1;
}
constexpr size_t control_storage_bytes(GpuPaintWorkingDiagnosticVariant variant) noexcept
{
    return variant == GpuPaintWorkingDiagnosticVariant::CopyBirthV1 ?
        sizeof(CopyBirthControlStorage) : sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord);
}
constexpr size_t completion_receipt_bytes(GpuPaintWorkingDiagnosticVariant variant) noexcept
{
    return variant == GpuPaintWorkingDiagnosticVariant::CopyBirthV1 ?
        sizeof(CopyBirthCompletionReceipt) : kWorkingCompletionReceiptBytes;
}

bool latch_diagnostic_variant(GpuPaintPersistentHierarchyWorkingRuntime& runtime,
                              GpuPaintWorkingDiagnosticVariant variant) noexcept
{
    if (!diagnostic_variant_valid(variant)) return false;
    if (runtime.diagnostic_variant_latched)
        return runtime.diagnostic_variant == variant;
    if (runtime.control_ssbo || runtime.completion_receipt_ssbo ||
        runtime.ready.dispatch_pending || runtime.candidate.dispatch_pending)
        return false;
    runtime.diagnostic_variant = variant;
    runtime.diagnostic_variant_latched = true;
    return true;
}

bool diagnostic_program_matches(GpuPaintPersistentHierarchyWorkingRuntime& runtime,
                                GpuPaintWorkingDiagnosticVariant variant, GLuint program)
{
    if (!diagnostic_variant_valid(variant) || program == 0u ||
        (runtime.diagnostic_variant_latched && runtime.diagnostic_variant != variant))
        return false;
    // The caller retains the linked program throughout this runtime incarnation.
    if (runtime.diagnostic_program == program)
        return latch_diagnostic_variant(runtime, variant);
    if (runtime.ready.dispatch_pending || runtime.candidate.dispatch_pending)
        return false;
    const GLuint block = ::Slic3r::GUI::paint_compute::GetProgramResourceIndex(program, GL_SHADER_STORAGE_BLOCK, "ControlBuffer");
    if (block == GL_INVALID_INDEX) return false;
    constexpr GLenum property = GL_BUFFER_DATA_SIZE;
    GLint bytes = 0;
    ::Slic3r::GUI::paint_compute::GetProgramResourceiv(program, GL_SHADER_STORAGE_BLOCK, block, 1, &property, 1, nullptr, &bytes);
    if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR || bytes != static_cast<GLint>(control_storage_bytes(variant)) ||
        !latch_diagnostic_variant(runtime, variant))
        return false;
    runtime.diagnostic_program = program;
    return true;
}
// Append arenas grow in coarse byte chunks. This removes the dense
// sequence of reallocations produced by one mouse sample at a time while exact-
// fit admission can still select the byte-exact shape near a budget boundary.
constexpr uint64_t kWireSegmentAppendChunkBytes = 64u * 1024u;
constexpr uint64_t kWireRootAppendChunkBytes = 1024u * 1024u;
constexpr uint64_t kHistoryNodeAppendChunkBytes = 512u * 1024u;
struct alignas(16) CanonicalRebasePage {
    GpuPaintSparseChildBlock child_block;
    GpuPaintSparsePoolSlot pool_slot;
};

static_assert(sizeof(CanonicalRebasePage) ==
              sizeof(GpuPaintSparseChildBlock) +
                  sizeof(GpuPaintSparsePoolSlot));

// CPU-prepared, touched-root-only renderer normalization. Handles are already
// relocated into the next child layer's virtual page range, so activation
// after Store publication is a noexcept vector move and first-dispatch upload
// never scans the model or rewrites an all-root payload.
struct CanonicalRebasePatch {
    bool prepared = false;
    uint64_t expected_update_serial = 0u;
    uint32_t expected_base_page_capacity = 0u;
    SurfacePaintSparseStructuralIdentity source_identity;
    SurfacePaintSparseStructuralIdentity target_identity;
    std::vector<uint32_t> root_facets;
    std::vector<GpuPaintPersistentHierarchyRoot> root_nodes;
    SurfacePaintHostVector<CanonicalRebasePage> pages;
};

// Shared-base ownership is intentionally private to this translation unit.
// The public runtime structure predates layered working images and is also used
// by bridge code that should not mutate page ownership directly. A runtime is
// thread-affine, so this sidecar never needs synchronization; release() erases
// the entry after deleting its GL objects.
struct ArchiveGpuTiming {
    ArchiveGpuTiming() = default;
    ArchiveGpuTiming(const ArchiveGpuTiming&) = delete;
    ArchiveGpuTiming& operator=(const ArchiveGpuTiming&) = delete;
    std::array<GLuint, 2> ids {{0u, 0u}};
    ~ArchiveGpuTiming() { if (ids[0] || ids[1]) ::glDeleteQueries(2, ids.data()); }
    void begin() {
        if (!PaintProfiling::enabled() || !GLAD_GL_VERSION_3_3) return;
        if (!ids[0]) ::glGenQueries(2, ids.data());
        if (ids[0] && ids[1]) ::glQueryCounter(ids[0], GL_TIMESTAMP);
    }
    void end() { if (ids[0] && ids[1]) ::glQueryCounter(ids[1], GL_TIMESTAMP); }
    void log(uint64_t stroke, const char* stage, uint64_t token) {
        if (!ids[0] || !ids[1]) return;
        GLuint available = GL_FALSE;
        ::glGetQueryObjectuiv(ids[1], GL_QUERY_RESULT_AVAILABLE, &available);
        GLuint64 first = 0u, last = 0u;
        if (available == GL_TRUE) {
            ::glGetQueryObjectui64v(ids[0], GL_QUERY_RESULT, &first);
            ::glGetQueryObjectui64v(ids[1], GL_QUERY_RESULT, &last);
        }
        PaintProfiling::log_timing([&](auto& log) {
            log << "phase=gpu_paint_archive_gpu_timing stroke_id=" << stroke
                << " stage=" << stage << " token=" << token
                << " available=" << (available == GL_TRUE ? 1 : 0)
                << " gpu_begin_ns=" << first << " gpu_end_ns=" << last
                << " gpu_interval_us=" << (last >= first ? (last - first) / 1000u : 0u)
                << " query_waited=0 cpu_gpu_clock_subtraction=0";
        });
    }
};
struct ArchivePrepareTiming {
    // Written by the worker, read ONLY after its promise future is ready.
    uint64_t queued_us = 0u, started_us = 0u, finished_us = 0u;
    uint32_t captured_pages = 0u;
    GpuPaintArchivePrepareReport report;
    GpuPaintArchiveSealedBrushProgress sealed_brush_progress;
};

struct ArchivePrefetch {
    struct Range {
        uint32_t base = 0u, root_begin = 0u, page_begin = 0u;
        uint32_t roots = 0u, pages = 0u;
        size_t offset = 0u;
    };
    GLuint owner_buffer = 0u, readback = 0u;
    GLsync fence = nullptr;
    GpuPaintSubmissionTiming submission_timing;
    ArchiveGpuTiming gpu_timing;
    std::shared_ptr<ArchivePrepareTiming> prepare_timing;
    uint32_t base = 0u, captured_roots = 0u, captured_pages = 0u;
    uint64_t wire_base = 0u, bytes = 0u, total_bytes = 0u;
    uint32_t chunks = 0u;
    bool failed = false;
    bool wire_compaction_deferred_logged = false;
    bool wire_compaction_bypass_logged = false;
    std::vector<Range> ranges;
    std::shared_ptr<const GpuPaintWorkingPageArchive> value;
    std::future<std::shared_ptr<const GpuPaintWorkingPageArchive>> prepared;
    std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
    ~ArchivePrefetch() {
        cancel->store(true, std::memory_order_relaxed);
        if (fence) ::Slic3r::GUI::paint_compute::DeleteSync(fence);
        gpu_paint_track_buffer_retirement(readback);
        if (readback) ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &readback);
        // Promise futures do not join. The worker captures only immutable
        // host owners, so cancellation never waits for CPU construction.
    }
};

struct ArchiveCheckpoint {
    enum class Phase { Readback, Prepare, Upload } phase = Phase::Readback;
    struct InputRange {
        uint32_t base, roots, pages; size_t offset;
        uint32_t root_begin = 0u, page_begin = 0u;
    };
    std::vector<InputRange> inputs;
    GLuint readback = 0u, program = 0u;
    GLsync fence = nullptr;
    GpuPaintSubmissionTiming readback_timing, upload_timing;
    ArchiveGpuTiming readback_gpu_timing, upload_gpu_timing;
    std::shared_ptr<ArchivePrepareTiming> prepare_timing;
    uint64_t host_readback_us = 0u, prepare_cpu_us = 0u, prepare_delivery_us = 0u;
    uint64_t metadata_build_submit_us = 0u;
    size_t readback_bytes = 0u;
    uint64_t source_update = 0u, source_wire_base = 0u, update = 0u;
    uint32_t source_applied = 0u, requested = 0u;
    GpuPaintWorkingOperation operation = GpuPaintWorkingOperation::Brush;
    GpuPaintPersistentHierarchyWorkingAdmissionReason trigger_reason =
        GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
    uint64_t source_absolute_prefix = 0u, parent_absolute_prefix = 0u;
    bool brush_prefix_advanced = false;
    GpuPaintArchiveSealedBrushBounds sealed_brush_bounds;
    uint64_t sealed_wire_hash = 0u;
    bool layout_repair_fallback = false;
    bool page_native_fast_path = false;
    bool page_native_height_fast_path = false;
    GpuPaintHostPressureRecovery host_pressure;
    uint64_t host_pressure_reclaimed_bytes = 0u;
    bool incremental_page_cache = false;
    GpuPaintPersistentHierarchyWorkingRuntimeOptions options;
    SurfacePaintHostVector<uint32_t> cache_lookahead_facets;
    uint32_t cache_lookahead_segments = 0u, cache_lookahead_packets = 0u;
    bool cache_growth_qualified = false;
    uint32_t cache_default_blocks = 0u, cache_selected_blocks = 0u;
    bool cache_growth_fallback = false;
    bool stable_page_addresses = false;
    uint32_t prefetched_pages = 0u;
    uint32_t resume_page_capacity = 0u;
    uint64_t budget = 0u;
    uint64_t start_us = 0u, peak_bytes = 0u, prepare_begin_us = 0u, prepare_wall_us = 0u;
    uint64_t readback_wait_us = 0u, upload_begin_us = 0u;
    GpuPaintPersistentHierarchyWorkingGlSet parent, ready;
    GpuPaintPersistentHierarchyGpuHeader source_header;
    std::shared_future<std::unique_ptr<std::shared_ptr<const GpuPaintWorkingPageArchive>>> prepared;
    std::shared_ptr<GpuPaintWorkingPageCache> cache;
    std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
    ~ArchiveCheckpoint() { cancel->store(true, std::memory_order_relaxed); }
};

struct PagedStoreBeginState {
    std::unique_ptr<GpuPaintPersistentHierarchyWorkingRuntime> staged;
    std::shared_ptr<GpuPaintPagedStoreResidency> source;
    GpuPaintPageSemanticIdentityV2 page_identity;
    SurfacePaintSparseStructuralIdentity compatibility_identity;
    bool compatibility_identity_available = false;
    uint64_t mesh_revision = 0u, domain_revision = 0u, base_commit_revision = 0u, stroke_id = 0u;
    bool page_semantic_lineage = false;
    uint64_t retained_and_new_bytes = 0u;
    GLsync fence = nullptr;
    GpuPaintPersistentHierarchyGpuHeader ready_header, parent_header;
    ~PagedStoreBeginState()
    {
        if (fence != nullptr) ::Slic3r::GUI::paint_compute::DeleteSync(fence);
        if (staged != nullptr) (void)gpu_paint_persistent_hierarchy_working_release(*staged);
    }
};

// Detached Page receipt preparation owns immutable archive evidence only.
struct CanonicalPageReceiptShadowTask {
    std::mutex mutex;
    std::atomic<bool> cancel_requested {false};
    GpuPaintCanonicalPageReceiptShadowStatus status =
        GpuPaintCanonicalPageReceiptShadowStatus::Pending;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt;
    uint64_t working_update_serial = 0u;
    uint64_t target_commit_revision = 0u;
    bool prepublication_candidate = false;
    bool compatibility_identity_available = false;
    SurfacePaintSparseStructuralIdentity target_identity;
    GpuPaintPageSemanticIdentityV2 target_page_identity;
};

// Journal payloads retain exact descriptor/root records in their accepted wire epoch.
// The directory is flat: cancelling a long stroke must not recursively destroy chunks.
struct HeightAcceptedJournalChunk {
    uint64_t first_absolute_segment = 0u;
    uint64_t first_absolute_root = 0u;
    uint64_t captured_wire_root_base = 0u;
    SurfacePaintHostVector<GpuPaintPersistentHierarchyWorkingSegmentGpuRecord,
        SurfacePaintHostMemoryKind::Archive> segments;
    SurfacePaintHostVector<GpuPaintSparseFixedPointRootGpuRecord,
        SurfacePaintHostMemoryKind::Archive> roots;
};

struct HeightAcceptedJournal {
    SurfacePaintHostVector<std::shared_ptr<const HeightAcceptedJournalChunk>,
        SurfacePaintHostMemoryKind::Directory> chunks;
    uint64_t stroke_id = 0u, mesh_revision = 0u, domain_revision = 0u;
    uint64_t base_commit_revision = 0u, source_commit_revision = 0u;
    uint64_t source_allocator_epoch = 0u;
    GLuint source_header = 0u, source_roots = 0u, source_children = 0u, source_slots = 0u;
    uint32_t source_root_count = 0u, abi_version = 0u, target_state = 0u;
    uint64_t accepted_segment_end = 0u, accepted_root_end = 0u;
    uint64_t update_serial = 0u, wire_hash = 0u, wire_base = 0u, wire_root_base = 0u;
    uint32_t retained_segment_count = 0u, retained_root_count = 0u;
};

// Fresh std::vector reserves are exact in this C++17 MSVC target. Keep the
// explicit charge beside the backing arrays, including allocator allowance.
struct ChargedHeightReplayWire {
    uint64_t charged_bytes = 0u;
    GpuPaintPersistentHierarchyWorkingWire wire;
    ChargedHeightReplayWire() = default;
    ChargedHeightReplayWire(const ChargedHeightReplayWire&) = delete;
    ChargedHeightReplayWire& operator=(const ChargedHeightReplayWire&) = delete;
    ~ChargedHeightReplayWire()
    {
        wire = GpuPaintPersistentHierarchyWorkingWire{};
        if (charged_bytes) surface_paint_host_memory().release(size_t(charged_bytes), SurfacePaintHostMemoryKind::Scratch);
    }
    template<class T> void reserve(std::vector<T>& storage, size_t count)
    {
        if (count == 0u) return;
#if defined(_MSC_VER) && (!defined(_HAS_CXX23) || !_HAS_CXX23)
        constexpr size_t allowance = 32u + 39u;
        if (!storage.empty() || storage.capacity() != 0u ||
            count > (SIZE_MAX - allowance) / sizeof(T)) throw std::bad_alloc();
        const size_t bytes = count * sizeof(T) + allowance;
        if (bytes > UINT64_MAX - charged_bytes) throw std::bad_alloc();
        surface_paint_host_memory().acquire(bytes, SurfacePaintHostMemoryKind::Scratch);
        charged_bytes += bytes;
        storage.reserve(count);
        if (storage.capacity() != count) throw std::bad_alloc();
#else
        // shortcut: exact preallocation is verified for the shipping C++17 MSVC
        // allocator; other toolchains require a ledger-allocator input adapter.
        throw std::bad_alloc();
#endif
    }
    void allocate(size_t segments, size_t roots, size_t facets)
    {
        reserve(wire.segments, segments); reserve(wire.roots, roots);
        reserve(wire.initial_height_facets, facets); reserve(wire.prefix_payload_hashes, segments);
        wire.segments.resize(segments); wire.roots.resize(roots); wire.prefix_payload_hashes.resize(segments);
    }
};

struct HeightReplayJob {
    enum class Phase : uint8_t { Seed, Isolate, Run, Align, Adopt, Rejected };
    Phase phase = Phase::Seed;
    std::shared_ptr<GpuPaintPersistentHierarchyWorkingRuntime> worker;
    std::shared_ptr<GpuPaintPagedStoreResidency> original;
    std::shared_ptr<GpuPaintWorkingPageCache> original_cache;
    std::shared_ptr<const GpuPaintWorkingPageArchive> original_archive;
    GpuPaintPageSemanticIdentityV2 original_page_identity;
    SurfacePaintSparseStructuralIdentity original_compatibility_identity;
    bool original_compatibility_available = false;
    std::shared_ptr<HeightAcceptedJournal> journal;
    ChargedHeightReplayWire complete, retained;
    GpuPaintPersistentHierarchyWorkingRuntimeOptions options;
    GLuint program = 0u;
    uint64_t serial = 0u, real_hash = 0u, full_hash = 0u, real_base = 0u, real_root_base = 0u;
    uint64_t main_incarnation = 0u, external_bytes = 0u, reserved_main_bytes = 0u, real_budget = 0u;
    uint32_t real_segments = 0u, real_roots = 0u;
    GpuPaintPersistentHierarchyWorkingRuntimeStatus rejected_status =
        GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected;
    GpuPaintPersistentHierarchyWorkingAdmissionReason rejected_admission =
        GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
    ~HeightReplayJob() { if (worker) (void)gpu_paint_persistent_hierarchy_working_release(*worker); }
};

struct LayeredWorkingState {
    std::shared_ptr<GpuPaintPagedStoreResidency> paged_source_owner;
    std::unique_ptr<PagedStoreBeginState> pending_paged_source;
    std::shared_ptr<GpuPaintWorkingPageCache> page_cache;
    // A cache borrowed from paged_source_owner is physically charged by that
    // residency. Working views use it, but owned-residency accounting must not
    // count the same GL buffer a second time.
    bool page_cache_borrowed = false;
    std::unique_ptr<ArchiveCheckpoint> archive_checkpoint;
    // Two bits per source facet retain whole-stroke multiplicity across exact suffixes.
    SurfacePaintHostVector<uint64_t> height_facet_multiplicity;
    std::shared_ptr<HeightAcceptedJournal> height_accepted_journal;
    std::shared_ptr<HeightReplayJob> height_replay_job;
    bool height_private_replay_worker = false;
    bool height_replay_publication_pending = false;
    bool height_roots_independent = false;
    bool height_replay_required = false;
    uint64_t height_roots_independent_update_serial = 0u;
    uint64_t height_roots_independent_wire_hash = 0u;
    uint64_t height_proof_wire_base = 0u;
    uint32_t height_proof_segment_count = 0u;
    uint64_t source_external_resident_bytes = 0u;
    uint64_t archive_prefetch_budget = 0u;
    uint32_t height_pages_per_segment = 0u;
    // A smaller dependency-limited batch may retire a large frontier hint, but
    // never below a shape that already exhausted a real GPU queue this stroke.
    // Keep the smallest observed batch as a conservative demand floor; zero
    // means that no GPU overflow has qualified the current stroke's demand.
    uint64_t frontier_growth_stroke_id = 0u;
    uint32_t frontier_growth_slice_segment_count = 0u;
    std::unique_ptr<ArchivePrefetch> archive_prefetch;
    // Detached terminal validator state. The task itself never touches GL or
    // product structural history; a qualified Page-native result may publish
    // through the separately shared canonical Store owner.
    std::shared_ptr<CanonicalPageReceiptShadowTask> page_receipt_shadow;
    GpuPaintPersistentHierarchyWorkingGlSet shared_base;
    bool shared_base_valid = false;
    // True only while shared_base owns the exact committed renderer image from
    // which the current stroke epoch started. Its wire prefix belongs
    // to the preceding stroke and therefore must not be compared with the
    // current stroke's append-only wire when an empty ping-pong child is
    // initialized. Keeping this role explicit avoids inferring authority from
    // mutable per-stroke counters that are deliberately reset on rearm.
    bool shared_base_is_committed_baseline = false;
    uint64_t generation = 0u;

    // A directly promoted READY image is committed renderer authority even
    // though its physical base remains the older immutable Phase-0 buffers.
    // The marker survives across strokes and lets the first new delta use the
    // READY object as an immutable parent without pretending that its old
    // stroke wire is a prefix of the new stroke.
    bool promoted_commit_valid = false;
    bool promoted_ready_is_baseline = false;
    uint64_t promoted_commit_revision = 0u;
    uint64_t promoted_logical_hash = 0u;
    // Qualification and promotion carry the complete canonical Store identity.
    // A visible hash alone cannot distinguish a canonical collapsed subtree
    // from a visually equivalent non-canonical GPU working tree.
    bool qualified_ready_structural_valid = false;
    uint64_t qualified_ready_update_serial = 0u;
    SurfacePaintSparseStructuralIdentity qualified_ready_identity;
    SurfacePaintSparseStructuralIdentity promoted_structural_identity;
    bool promoted_page_semantic_valid = false;
    GpuPaintPageSemanticIdentityV2 promoted_page_semantic_identity;
    CanonicalRebasePatch prepared_canonical_rebase;
    CanonicalRebasePatch committed_canonical_rebase;

    bool ready_uses_shared_base = false;
    uint64_t ready_generation = 0u;
    uint32_t ready_base_page_capacity = 0u;

    bool candidate_uses_shared_base = false;
    bool candidate_parent_is_ready = false;
    uint64_t candidate_generation = 0u;
    uint32_t candidate_base_page_capacity = 0u;

};

void release_archive_checkpoint(LayeredWorkingState& layers);

std::unordered_map<GpuPaintPersistentHierarchyWorkingRuntime*,
                   LayeredWorkingState> g_layered_working_states;

LayeredWorkingState& layered_state(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    return g_layered_working_states[&runtime];
}

const LayeredWorkingState* find_layered_state(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    const auto found = g_layered_working_states.find(
        const_cast<GpuPaintPersistentHierarchyWorkingRuntime*>(&runtime));
    return found == g_layered_working_states.end() ? nullptr : &found->second;
}

LayeredWorkingState* find_layered_state(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    const auto found = g_layered_working_states.find(&runtime);
    return found == g_layered_working_states.end() ?
        nullptr : &found->second;
}

uint32_t height_facet_multiplicity(const LayeredWorkingState& layers, uint32_t facet)
{
    const size_t word = size_t(facet) / 32u;
    return word < layers.height_facet_multiplicity.size() ?
        uint32_t((layers.height_facet_multiplicity[word] >> ((facet % 32u) * 2u)) & 3u) : 0u;
}

bool height_journal_source_matches(const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const HeightAcceptedJournal& journal)
{
    return journal.stroke_id == runtime.stroke_id && journal.mesh_revision == runtime.mesh_revision &&
        journal.domain_revision == runtime.domain_revision &&
        journal.base_commit_revision == runtime.base_commit_revision &&
        journal.source_commit_revision == runtime.source_commit_revision &&
        journal.source_allocator_epoch == runtime.source_allocator_epoch &&
        journal.source_header == runtime.source_header_ssbo && journal.source_roots == runtime.source_root_ssbo &&
        journal.source_children == runtime.source_child_block_ssbo && journal.source_slots == runtime.source_pool_slot_ssbo &&
        journal.source_root_count == runtime.source.root_count;
}

bool height_journal_matches(const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const LayeredWorkingState& layers, const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint64_t complete_wire_hash)
{
    const auto& journal = layers.height_accepted_journal;
    return journal && height_journal_source_matches(runtime, *journal) &&
        journal->abi_version == wire.abi_version && journal->target_state == wire.target_state &&
        journal->update_serial == runtime.latest_requested_update_serial && journal->wire_hash == complete_wire_hash &&
        journal->wire_base == runtime.wire_base_segment_count &&
        journal->retained_segment_count == wire.segments.size() && journal->retained_root_count == wire.roots.size() &&
        journal->accepted_segment_end >= journal->wire_base &&
        journal->accepted_segment_end - journal->wire_base == wire.segments.size() &&
        journal->accepted_root_end >= journal->wire_root_base &&
        journal->accepted_root_end - journal->wire_root_base == wire.roots.size();
}

// Stage every allocation before publishing either the journal or its proof. A failed
// append leaves the prior immutable payload and accepted key available for retry.
struct HeightAcceptedJournalTransaction {
    std::shared_ptr<HeightAcceptedJournal> journal;
    std::shared_ptr<const HeightAcceptedJournalChunk> chunk;
    uint64_t segment_end = 0u, root_end = 0u;
};

bool prepare_height_journal(const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    LayeredWorkingState& layers, const GpuPaintPersistentHierarchyWorkingWire& wire,
    bool append, HeightAcceptedJournalTransaction& transaction)
{
    auto journal = layers.height_accepted_journal;
    uint64_t journal_prefix_hash = 0u;
    const bool can_append = (append || layers.height_private_replay_worker) && journal && height_journal_source_matches(runtime, *journal) &&
        journal->abi_version == wire.abi_version && journal->target_state == wire.target_state &&
        journal->wire_base == runtime.wire_base_segment_count &&
        journal->retained_segment_count <= wire.segments.size() &&
        gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(wire,
            journal->retained_segment_count, journal_prefix_hash) && journal_prefix_hash == journal->wire_hash &&
        journal->accepted_segment_end >= journal->wire_base &&
        journal->accepted_segment_end - journal->wire_base == journal->retained_segment_count &&
        journal->accepted_root_end >= journal->wire_root_base &&
        journal->accepted_root_end - journal->wire_root_base == journal->retained_root_count &&
        journal->retained_root_count <= wire.roots.size();
    if (!can_append) {
        // A missing pre-retirement journal cannot be reconstructed from its suffix.
        if (runtime.wire_base_segment_count != 0u) return false;
        journal = surface_paint_host_shared<HeightAcceptedJournal>();
        journal->stroke_id = runtime.stroke_id;
        journal->mesh_revision = runtime.mesh_revision;
        journal->domain_revision = runtime.domain_revision;
        journal->base_commit_revision = runtime.base_commit_revision;
        journal->source_commit_revision = runtime.source_commit_revision;
        journal->source_allocator_epoch = runtime.source_allocator_epoch;
        journal->source_header = runtime.source_header_ssbo;
        journal->source_roots = runtime.source_root_ssbo;
        journal->source_children = runtime.source_child_block_ssbo;
        journal->source_slots = runtime.source_pool_slot_ssbo;
        journal->source_root_count = runtime.source.root_count;
        journal->abi_version = wire.abi_version;
        journal->target_state = wire.target_state;
    }
    const uint32_t segment_begin = can_append ? journal->retained_segment_count : 0u;
    const uint32_t root_begin = can_append ? journal->retained_root_count : 0u;
    if (wire.segments.size() > UINT64_MAX - runtime.wire_base_segment_count ||
        wire.roots.size() > UINT64_MAX - journal->wire_root_base)
        throw std::bad_alloc();
    transaction.segment_end = runtime.wire_base_segment_count + wire.segments.size();
    transaction.root_end = journal->wire_root_base + wire.roots.size();
    if (segment_begin != wire.segments.size() || root_begin != wire.roots.size()) {
        auto chunk = surface_paint_host_shared<HeightAcceptedJournalChunk>();
        chunk->first_absolute_segment = runtime.wire_base_segment_count + segment_begin;
        chunk->first_absolute_root = journal->wire_root_base + root_begin;
        chunk->captured_wire_root_base = journal->wire_root_base;
        chunk->segments.assign(wire.segments.begin() + segment_begin, wire.segments.end());
        chunk->roots.assign(wire.roots.begin() + root_begin, wire.roots.end());
        if (journal->chunks.size() == journal->chunks.capacity()) {
            const size_t growth = std::max<size_t>(1u, journal->chunks.size() / 2u);
            if (growth > journal->chunks.max_size() - journal->chunks.size()) throw std::bad_alloc();
            journal->chunks.reserve(journal->chunks.size() + growth);
        }
        transaction.chunk = std::move(chunk);
    }
    transaction.journal = std::move(journal);
    return true;
}

void publish_height_journal(const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    LayeredWorkingState& layers, const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint64_t complete_wire_hash, HeightAcceptedJournalTransaction&& transaction) noexcept
{
    auto& journal = *transaction.journal;
    if (transaction.chunk) journal.chunks.push_back(std::move(transaction.chunk));
    journal.accepted_segment_end = transaction.segment_end;
    journal.accepted_root_end = transaction.root_end;
    journal.update_serial = runtime.latest_requested_update_serial;
    journal.wire_hash = complete_wire_hash;
    journal.wire_base = runtime.wire_base_segment_count;
    journal.retained_segment_count = uint32_t(wire.segments.size());
    journal.retained_root_count = uint32_t(wire.roots.size());
    layers.height_accepted_journal = std::move(transaction.journal);
}

bool height_proof_matches(const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const LayeredWorkingState& layers, const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint64_t complete_wire_hash)
{
    return !layers.height_facet_multiplicity.empty() &&
        height_journal_matches(runtime, layers, wire, complete_wire_hash) &&
        layers.height_roots_independent_update_serial == runtime.latest_requested_update_serial &&
        layers.height_roots_independent_wire_hash == complete_wire_hash &&
        layers.height_proof_wire_base == runtime.wire_base_segment_count &&
        layers.height_proof_segment_count == wire.segments.size();
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus qualify_accepted_height_independence(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    LayeredWorkingState& layers, const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint64_t complete_wire_hash)
{
    using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
    if (height_proof_matches(runtime, layers, wire, complete_wire_hash)) return Status::Success;
    uint64_t old_prefix_hash = 0u;
    const bool append = !layers.height_facet_multiplicity.empty() &&
        layers.height_proof_wire_base == runtime.wire_base_segment_count &&
        layers.height_proof_segment_count <= wire.segments.size() &&
        gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(wire,
            layers.height_proof_segment_count, old_prefix_hash) &&
        old_prefix_hash == layers.height_roots_independent_wire_hash;
    if (runtime.wire_base_segment_count != 0u && !append) return Status::SourceStale;
    try {
        SurfacePaintHostVector<uint64_t> counts = append ? layers.height_facet_multiplicity :
            SurfacePaintHostVector<uint64_t>((size_t(runtime.source.root_count) + 31u) / 32u, 0u);
        bool independent = !append || layers.height_roots_independent;
        bool retired_revisit = false;
        const uint32_t begin = append ? layers.height_proof_segment_count : 0u;
        for (uint32_t index = begin; index < wire.segments.size(); ++index) {
            const auto& descriptor = wire.segments[index];
            independent &= descriptor.operation == uint32_t(GpuPaintWorkingOperation::HeightRange);
            if (!visit_working_facet_roots(wire, descriptor, [&](uint32_t root, uint32_t) {
                const uint32_t facet = wire.roots[root].facet_id;
                if (facet >= runtime.source.root_count) return false;
                retired_revisit |= runtime.wire_base_segment_count != 0u && height_facet_multiplicity(layers, facet) != 0u;
                auto& word = counts[size_t(facet) / 32u];
                const uint32_t shift = (facet % 32u) * 2u;
                const uint32_t count = uint32_t((word >> shift) & 3u);
                independent &= count == 0u;
                if (count < 2u) word += uint64_t(1u) << shift;
                return true;
            })) return Status::InvalidArgument;
        }
        bool revoked = false;
        for (size_t word = 0u; word < layers.height_facet_multiplicity.size(); ++word)
            for (uint32_t shift = 0u; shift < 64u; shift += 2u)
                revoked |= ((layers.height_facet_multiplicity[word] >> shift) & 3u) == 1u &&
                    ((counts[word] >> shift) & 3u) != 1u;
        const bool classified = runtime.uploaded_segment_count != 0u ||
            runtime.ready.applied_segment_count != 0u || runtime.candidate.applied_segment_count != 0u;
        const bool replay = layers.height_replay_required || (classified && (!append || revoked || retired_revisit));
        // Replay must own the original Page and every accepted typed predicate.
        if (replay && !layers.paged_source_owner)
            return Status::SourceStale;
        HeightAcceptedJournalTransaction journal_transaction;
        if (!prepare_height_journal(runtime, layers, wire, append, journal_transaction))
            return Status::SourceStale;
        publish_height_journal(runtime, layers, wire, complete_wire_hash, std::move(journal_transaction));
        layers.height_facet_multiplicity.swap(counts);
        layers.height_roots_independent = independent;
        layers.height_roots_independent_update_serial = runtime.latest_requested_update_serial;
        layers.height_roots_independent_wire_hash = complete_wire_hash;
        layers.height_proof_wire_base = runtime.wire_base_segment_count;
        layers.height_proof_segment_count = uint32_t(wire.segments.size());
        layers.height_replay_required = replay;
        return Status::Success;
    } catch (const std::bad_alloc&) {
        // Classification must not switch from missing proof to analytic after a later upload.
        return Status::AdmissionRejected;
    }
}

bool height_history_covers_retained_wire(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const LayeredWorkingState& layers, uint32_t gpu_segment_count,
    uint32_t retained_segment_count, uint64_t wire_base_segment_count)
{
    // A GPU prefix cannot prove uniqueness in accepted-but-unuploaded input.
    // The complete accepted-wire proof is qualified before its first dispatch;
    // physical Up changes drain scheduling, not this classification evidence.
    // A positive proof may cross an exact-suffix transaction below; a suffix
    // by itself still cannot authorize the full-GPU-history fallback.
    return (wire_base_segment_count == 0u && gpu_segment_count == retained_segment_count) ||
        (runtime.height_fast_drain_adaptive_batching &&
         layers.height_roots_independent &&
         layers.height_roots_independent_update_serial == runtime.latest_requested_update_serial &&
         layers.height_roots_independent_wire_hash == runtime.latest_requested_wire_hash);
}

bool checked_virtual_page_capacity(uint32_t base_page_capacity,
                                   uint32_t local_page_capacity,
                                   uint32_t& out_page_capacity)
{
    const uint64_t page_capacity =
        static_cast<uint64_t>(base_page_capacity) + local_page_capacity;
    if (page_capacity > std::numeric_limits<uint32_t>::max())
        return false;
    out_page_capacity = static_cast<uint32_t>(page_capacity);
    return true;
}

bool flat_work_set_page_layout_is_valid(
    const GpuPaintPersistentHierarchyWorkingGlSet& set,
    const GpuPaintPersistentHierarchyGlView& source)
{
    uint32_t expected_page_capacity = 0u;
    return set.publication_verified &&
           set.hierarchy.publication_verified && !set.dispatch_pending &&
           set.hierarchy.root_count == source.root_count &&
           set.cow_override_ssbo != 0u && set.cow_override_tbo != 0u &&
           set.cow_initialized && set.cow_root_override_capacity != 0u &&
           set.cow_override_page_capacity != 0u &&
           set.cow_root_override_count <= set.cow_root_override_capacity &&
           set.cow_override_page_count <= set.cow_override_page_capacity &&
           checked_virtual_page_capacity(
               source.page_capacity, set.cow_override_page_capacity,
               expected_page_capacity) &&
           set.hierarchy.page_capacity == expected_page_capacity;
}

bool promoted_set_has_canonical_lineage(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const LayeredWorkingState& layers,
    const GpuPaintPersistentHierarchyWorkingGlSet& set)
{
    if (!layers.promoted_commit_valid ||
        runtime.base_commit_revision != layers.promoted_commit_revision ||
        set.hierarchy.logical_hash != layers.promoted_logical_hash)
        return false;

    const auto& page_identity = layers.promoted_page_semantic_identity;
    const GpuPaintCanonicalPageBaseline page_baseline =
        layers.paged_source_owner != nullptr ?
            layers.paged_source_owner->page_baseline() :
            GpuPaintCanonicalPageBaseline {};
    const auto page_owner = layers.paged_source_owner != nullptr ?
        layers.paged_source_owner->canonical_store_owner() : nullptr;
    const GpuPaintCanonicalPageBaseline owner_page_baseline =
        page_owner != nullptr ? page_owner->current_page_baseline() :
                                GpuPaintCanonicalPageBaseline {};
    const bool owner_page_exact = page_owner != nullptr &&
        !page_owner->page_authority_circuit_broken();
    if (layers.promoted_page_semantic_valid) {
        return page_identity.valid() &&
        page_identity.root_count == runtime.source.root_count &&
        page_identity.visible_hash == layers.promoted_logical_hash &&
        page_baseline.valid() && owner_page_exact &&
        owner_page_baseline.revision == page_baseline.revision &&
        owner_page_baseline.semantic_identity == page_baseline.semantic_identity &&
        owner_page_baseline.archive == page_baseline.archive &&
        owner_page_baseline.receipt == page_baseline.receipt &&
        owner_page_baseline.canonical_source == page_baseline.canonical_source &&
        owner_page_baseline.page_authority == page_baseline.page_authority &&
        owner_page_baseline.cpu_store_fallback_available ==
            page_baseline.cpu_store_fallback_available &&
        page_baseline.revision.mesh_revision == runtime.mesh_revision &&
        page_baseline.revision.domain_revision == runtime.domain_revision &&
        page_baseline.revision.commit_revision == runtime.base_commit_revision &&
        page_baseline.semantic_identity == page_identity;
    }

    const auto& identity = layers.promoted_structural_identity;
    const auto& rebase = layers.committed_canonical_rebase;
    const uint64_t expected_base_page_capacity =
        static_cast<uint64_t>(runtime.source.page_capacity) +
        set.cow_override_page_capacity;
    return identity.identity_version ==
               kSurfacePaintSparseStructuralHashVersion &&
           identity.visible_hash != 0u && identity.structure_hash != 0u &&
           identity.visible_hash == layers.promoted_logical_hash &&
           rebase.prepared && rebase.target_identity == identity &&
           rebase.expected_update_serial == set.update_serial &&
           expected_base_page_capacity <=
               std::numeric_limits<uint32_t>::max() &&
           rebase.expected_base_page_capacity ==
               static_cast<uint32_t>(expected_base_page_capacity);
}

bool ready_is_current_committed_baseline(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const LayeredWorkingState& layers)
{
    return layers.promoted_ready_is_baseline &&
           promoted_set_has_canonical_lineage(
               runtime, layers, runtime.ready) &&
           flat_work_set_page_layout_is_valid(runtime.ready, runtime.source);
}

bool shared_base_is_current_committed_baseline(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const LayeredWorkingState& layers)
{
    // Wire counters are reset when a committed READY is rearmed, so authority
    // must be proven from the explicit ownership role and immutable commit
    // identity. All checks are CPU-side scalar/handle checks and stay O(1).
    return layers.shared_base_valid &&
           layers.shared_base_is_committed_baseline &&
           !layers.promoted_ready_is_baseline &&
           layers.generation != 0u &&
           promoted_set_has_canonical_lineage(
               runtime, layers, layers.shared_base) &&
           flat_work_set_page_layout_is_valid(layers.shared_base,
                                              runtime.source);
}

bool candidate_page_layout_is_valid(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const LayeredWorkingState& layers,
    uint32_t& out_base_page_capacity,
    uint32_t& out_page_capacity)
{
    out_base_page_capacity = runtime.source.page_capacity;
    out_page_capacity = 0u;

    if (layers.candidate_uses_shared_base) {
        const GpuPaintPersistentHierarchyWorkingGlSet* parent = nullptr;
        bool lineage_is_current = false;
        if (layers.candidate_parent_is_ready) {
            parent = &runtime.ready;
            lineage_is_current = !layers.shared_base_valid &&
                layers.generation != std::numeric_limits<uint64_t>::max() &&
                layers.candidate_generation == layers.generation + 1u;
        } else {
            parent = &layers.shared_base;
            lineage_is_current = layers.shared_base_valid &&
                layers.candidate_generation == layers.generation;
        }

        // The parent is deliberately restricted to a flat Phase-0 + COW
        // publication. Keeping the chain one level deep makes page routing a
        // pair of integer range tests in both compute and fragment shaders; it
        // also proves that the child's free_base is exactly the parent's
        // virtual end, with no gap or overlap in the global slot namespace.
        if (!lineage_is_current || parent == nullptr ||
            !flat_work_set_page_layout_is_valid(*parent, runtime.source))
            return false;
        out_base_page_capacity = parent->hierarchy.page_capacity;
    } else if ((layers.shared_base_valid &&
                !runtime.candidate.cow_checkpoint_candidate) ||
               layers.candidate_parent_is_ready ||
               layers.candidate_generation != 0u) {
        // Once a shared base exists, every ordinary child must address pages in
        // that parent's virtual range. A flat candidate is legal only for the
        // standalone checkpoint transaction that atomically replaces and then
        // retires the complete layered image.
        return false;
    }

    return layers.candidate_base_page_capacity == out_base_page_capacity &&
           checked_virtual_page_capacity(
               out_base_page_capacity,
               runtime.candidate.cow_override_page_capacity,
               out_page_capacity) &&
           runtime.candidate.hierarchy.page_capacity == out_page_capacity;
}

// Recheck the CPU-owned lineage and capacity tuple before READY crosses any
// renderer/readback/commit qualification gate. Publication already validated
// the GPU header; repeating only these cached integer/handle checks is O(1) and
// avoids a synchronous GL readback on the drag and render hot paths.
bool ready_page_layout_is_valid(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const LayeredWorkingState* layers)
{
    uint32_t base_page_capacity = runtime.source.page_capacity;
    if (layers != nullptr && layers->ready_uses_shared_base) {
        if (!layers->shared_base_valid || layers->ready_generation == 0u ||
            layers->ready_generation != layers->generation ||
            !flat_work_set_page_layout_is_valid(
                layers->shared_base, runtime.source))
            return false;
        base_page_capacity = layers->shared_base.hierarchy.page_capacity;
        if (layers->ready_base_page_capacity != base_page_capacity)
            return false;
    } else if (layers != nullptr &&
               (layers->shared_base_valid ||
                layers->ready_generation != 0u ||
                layers->ready_base_page_capacity != runtime.source.page_capacity)) {
        // A renderer-visible READY may never silently fall back to the physical
        // Phase-0 source while an immutable shared parent is still live. Such a
        // view contains only the current child delta and caused alternate-frame
        // loss of every previously committed stroke.
        return false;
    }

    uint32_t expected_page_capacity = 0u;
    return runtime.ready.publication_verified &&
           runtime.ready.hierarchy.publication_verified &&
           !runtime.ready.dispatch_pending &&
           runtime.ready.hierarchy.root_count == runtime.source.root_count &&
           runtime.ready.cow_override_ssbo != 0u &&
           runtime.ready.cow_override_tbo != 0u &&
           runtime.ready.cow_initialized &&
           runtime.ready.cow_root_override_capacity != 0u &&
           runtime.ready.cow_override_page_capacity != 0u &&
           runtime.ready.cow_root_override_count <=
               runtime.ready.cow_root_override_capacity &&
           runtime.ready.cow_override_page_count <=
               runtime.ready.cow_override_page_capacity &&
           checked_virtual_page_capacity(
               base_page_capacity,
               runtime.ready.cow_override_page_capacity,
               expected_page_capacity) &&
           runtime.ready.hierarchy.page_capacity == expected_page_capacity;
}

bool working_gpu_timer_supported()
{
#ifdef __APPLE__
    // GL timestamps do not measure work submitted to the Metal queue. Keep
    // the existing conservative untimed schedule until Metal timing is qualified.
    return false;
#else
    return GLAD_GL_VERSION_3_3;
#endif
}

void flush_working_submission(GpuPaintSubmissionTiming& timing, uint64_t queued_us)
{
    timing = {};
    timing.queued_us = queued_us;
    timing.flush_begin_us = PaintProfiling::timestamp_us();
    // A sealed private drain may never swap a frame. Submit the producer now;
    // neither timer delivery nor a zero-timeout poll is a submission guarantee.
    ::Slic3r::GUI::paint_compute::Flush();
    timing.flush_end_us = PaintProfiling::timestamp_us();
}

void observe_working_submission(GpuPaintSubmissionTiming& timing, GLenum wait,
    uint64_t stroke, const char* stage, uint64_t token, uint64_t poll_started_us = 0u,
    const char* caller = "poll")
{
    const uint64_t now = PaintProfiling::timestamp_us();
    const uint64_t gap = timing.previous_poll_us ? now - timing.previous_poll_us : 0u;
    const uint64_t call_us = poll_started_us ? now - poll_started_us : 0u;
    timing.previous_poll_us = now;
    timing.max_poll_gap_us = std::max(timing.max_poll_gap_us, gap);
    timing.poll_call_total_us += call_us;
    timing.poll_call_max_us = std::max(timing.poll_call_max_us, call_us);
    if (!timing.first_poll_us) timing.first_poll_us = now;
    ++timing.polls;
    if (wait == GL_TIMEOUT_EXPIRED) timing.last_pending_us = now;
    else timing.observed_us = now;
    // Bound detail even for a stalled fence. Completion retains aggregate
    // evidence; no extra query, flush, wait or GPU work is introduced here.
    if (timing.polls != 1u && wait == GL_TIMEOUT_EXPIRED &&
        (!PaintProfiling::wait_trace_enabled() || timing.polls > 8u)) return;
    PaintProfiling::log_timing([&](auto& log) {
        log << "phase=gpu_paint_submission_timeline stroke_id=" << stroke
            << " stage=" << stage << " token=" << token
            << " receipt_serial=" << timing.receipt_serial
            << " adaptive_batch_token=" << timing.adaptive_batch_token
            << " caller=" << caller
            << " result=" << (wait == GL_TIMEOUT_EXPIRED ? "pending" :
                              wait == GL_WAIT_FAILED ? "failed" : "observed_ready")
            << " queued_us=" << timing.queued_us
            << " flush_begin_us=" << timing.flush_begin_us
            << " flush_end_us=" << timing.flush_end_us
            << " flush_wall_us=" << timing.flush_end_us - timing.flush_begin_us
            << " first_poll_us=" << timing.first_poll_us
            << " last_pending_us=" << timing.last_pending_us
            << " observed_us=" << timing.observed_us << " poll_count=" << timing.polls
            << " poll_started_us=" << poll_started_us << " poll_finished_us=" << now
            << " poll_gap_us=" << gap << " max_poll_gap_us=" << timing.max_poll_gap_us
            << " poll_call_us=" << call_us << " poll_call_total_us=" << timing.poll_call_total_us
            << " poll_call_max_us=" << timing.poll_call_max_us
            << " completion_time_is_upper_bound=1";
    });
}

void release_working_gpu_timer_queries(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    for (GpuPaintPersistentHierarchyWorkingTimerQuery& query :
         runtime.gpu_timer_queries) {
        for (GLuint& id : query.ids) {
            if (id != 0u)
                ::glDeleteQueries(1, &id);
            id = 0u;
        }
        for (GLuint id : query.level_ids)
            if (id != 0u) ::glDeleteQueries(1, &id);
        query = GpuPaintPersistentHierarchyWorkingTimerQuery {};
    }
    runtime.gpu_timer_initialized = false;
    runtime.gpu_timer_supported = false;
    runtime.gpu_timer_next_query = 0u;
    runtime.gpu_timer_sample_count = 0u;
    runtime.gpu_timer_unavailable_count = 0u;
}

bool ensure_working_gpu_timer_queries(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    if (runtime.gpu_timer_initialized)
        return runtime.gpu_timer_supported;

    runtime.gpu_timer_initialized = true;
    runtime.gpu_timer_supported = working_gpu_timer_supported();
    if (!runtime.gpu_timer_supported)
        return false;

    for (GpuPaintPersistentHierarchyWorkingTimerQuery& query :
         runtime.gpu_timer_queries) {
        ::glGenQueries(static_cast<GLsizei>(query.ids.size()),
                       query.ids.data());
        const char* levels = std::getenv("CREALITY_GPU_PAINT_WORK_LEVEL_TIMING");
        if (levels && std::strcmp(levels, "1") == 0)
            ::glGenQueries(static_cast<GLsizei>(query.level_ids.size()), query.level_ids.data());
        for (GLuint id : query.ids) {
            if (id == 0u)
                runtime.gpu_timer_supported = false;
        }
    }
    if (!runtime.gpu_timer_supported) {
        release_working_gpu_timer_queries(runtime);
        runtime.gpu_timer_initialized = true;
    }
    return runtime.gpu_timer_supported;
}

void poll_working_gpu_timer_queries(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    if (!ensure_working_gpu_timer_queries(runtime))
        return;

    for (GpuPaintPersistentHierarchyWorkingTimerQuery& query :
         runtime.gpu_timer_queries) {
        if (!query.pending || query.ids.back() == 0u)
            continue;

        GLuint available = GL_FALSE;
        ::glGetQueryObjectuiv(query.ids.back(), GL_QUERY_RESULT_AVAILABLE,
                              &available);
        if (available != GL_TRUE)
            continue;

        std::array<GLuint64, 5> timestamps {{0u, 0u, 0u, 0u, 0u}};
        for (size_t index = 0; index < query.ids.size(); ++index)
            ::glGetQueryObjectui64v(query.ids[index], GL_QUERY_RESULT,
                                    &timestamps[index]);
        const uint64_t history_ns = timestamps[1] >= timestamps[0] ?
            timestamps[1] - timestamps[0] : 0u;
        const uint64_t compute_ns = timestamps[2] >= timestamps[1] ?
            timestamps[2] - timestamps[1] : 0u;
        const uint64_t validation_ns = timestamps[3] >= timestamps[2] ?
            timestamps[3] - timestamps[2] : 0u;
        const uint64_t total_ns = timestamps[3] >= timestamps[0] ?
            timestamps[3] - timestamps[0] : 0u;
        const uint64_t total_us = total_ns / 1000u;
        if (runtime.height_fast_drain_adaptive_batching &&
            !query.checkpoint && query.slice_segment_count != 0u &&
            query.stroke_id == runtime.stroke_id &&
            query.adaptive_batch_token != 0u) {
            runtime.height_fast_drain_sample_batch_token =
                query.adaptive_batch_token;
            runtime.height_fast_drain_sample_update_serial =
                query.update_serial;
            runtime.height_fast_drain_sample_gpu_us = total_us;
            runtime.height_fast_drain_sample_segment_count =
                query.slice_segment_count;
        }
        ++runtime.gpu_timer_sample_count;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_working_gpu_timing"
                << " runtime_id=" << reinterpret_cast<uintptr_t>(&runtime)
                << " runtime_incarnation=" << runtime.observation_incarnation
                << " source_header=" << runtime.source.header_ssbo
                << " allocator_epoch_lo=" << static_cast<uint32_t>(runtime.source.allocator_epoch)
                << " allocator_epoch_hi=" << static_cast<uint32_t>(runtime.source.allocator_epoch >> 32u)
                << " stroke_id=" << query.stroke_id
                << " adaptive_batch_token="
                << query.adaptive_batch_token
                << " receipt_serial=" << query.completion_receipt_serial
                << " update_serial=" << query.update_serial
                << " root_count=" << runtime.source.root_count
                << " work_kind=" << (query.checkpoint ? "checkpoint" : "refinement")
                << " history_patch_count=" << query.history_patch_count
                << " hierarchy_level_count=" << query.hierarchy_level_count
                << " initial_frontier_count=" << query.initial_frontier_count
                << " segment_count=" << query.segment_count
                << " slice_segment_count=" << query.slice_segment_count
                << " gpu_history_patch_us=" << (history_ns / 1000u)
                << " gpu_hierarchy_compute_us=" << (compute_ns / 1000u)
                << " gpu_validation_us=" << (validation_ns / 1000u)
                << " gpu_receipt_copy_us=" << (timestamps[4] >= timestamps[3] ? (timestamps[4] - timestamps[3]) / 1000u : 0u)
                << " gpu_begin_ns=" << timestamps[0] << " gpu_end_ns=" << timestamps[4]
                << " gpu_full_interval_us=" << (timestamps[4] >= timestamps[0] ? (timestamps[4] - timestamps[0]) / 1000u : 0u)
                << " cpu_submitted_us=" << query.submitted_at_us
                << " cpu_query_observed_us=" << PaintProfiling::timestamp_us()
                << " gpu_end_scope=receipt_copy_before_fence cpu_gpu_clock_subtraction=0"
                << " gpu_total_us=" << (total_ns / 1000u)
                << " query_result_latency_us="
                << (PaintProfiling::timestamp_us() - query.submitted_at_us)
                << " gpu_timer_sample_count="
                << runtime.gpu_timer_sample_count
                << " gpu_timer_unavailable_count="
                << runtime.gpu_timer_unavailable_count
                << " query_waited=0";
        });
        if (query.measured_levels != 0u) {
            std::array<GLuint64, 65> levels{};
            for (size_t i = 0; i <= query.measured_levels * 2u; ++i)
                ::glGetQueryObjectui64v(query.level_ids[i], GL_QUERY_RESULT, &levels[i]);
            for (uint32_t level = 0u; level < query.measured_levels; ++level) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_working_level_timing"
                        << " runtime_id=" << reinterpret_cast<uintptr_t>(&runtime)
                        << " runtime_incarnation=" << runtime.observation_incarnation
                        << " stroke_id=" << query.stroke_id
                        << " receipt_serial=" << query.completion_receipt_serial
                        << " level=" << level + 1u
                        << " classify_us=" << (levels[level*2u+1u] - levels[level*2u]) / 1000u
                        << " advance_us=" << (levels[level*2u+2u] - levels[level*2u+1u]) / 1000u
                        << " query_waited=0";
                });
            }
        }
        query.pending = false;
        query.stroke_id = 0u;
        query.update_serial = 0u;
        query.submitted_at_us = 0u;
    }
}

GpuPaintPersistentHierarchyWorkingTimerQuery*
acquire_working_gpu_timer_query(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    uint64_t update_serial,
    uint32_t history_patch_count,
    uint32_t hierarchy_level_count,
    uint32_t initial_frontier_count,
    uint32_t segment_count,
    uint32_t slice_segment_count)
{
    if (!runtime.gpu_timer_supported)
        return nullptr;

    GpuPaintPersistentHierarchyWorkingTimerQuery& query =
        runtime.gpu_timer_queries[
            runtime.gpu_timer_next_query % runtime.gpu_timer_queries.size()];
    if (query.pending || query.ids.front() == 0u) {
        ++runtime.gpu_timer_unavailable_count;
        return nullptr;
    }
    query.pending = true;
    query.checkpoint = false;
    query.measured_levels = 0u;
    query.stroke_id = runtime.stroke_id;
    query.update_serial = update_serial;
    query.submitted_at_us = PaintProfiling::timestamp_us();
    query.history_patch_count = history_patch_count;
    query.hierarchy_level_count = hierarchy_level_count;
    query.initial_frontier_count = initial_frontier_count;
    query.segment_count = segment_count;
    query.slice_segment_count = slice_segment_count;
    query.adaptive_batch_token = 0u;
    query.completion_receipt_serial = 0u;
    if (runtime.height_fast_drain_adaptive_batching &&
        slice_segment_count != 0u) {
        ++runtime.height_fast_drain_next_batch_token;
        if (runtime.height_fast_drain_next_batch_token == 0u)
            ++runtime.height_fast_drain_next_batch_token;
        query.adaptive_batch_token =
            runtime.height_fast_drain_next_batch_token;
    }
    runtime.gpu_timer_next_query =
        (runtime.gpu_timer_next_query + 1u) %
        static_cast<uint32_t>(runtime.gpu_timer_queries.size());
    return &query;
}

void begin_working_gpu_levels(GpuPaintPersistentHierarchyWorkingTimerQuery* query, uint32_t count)
{
    if (!query || count == 0u || count > (query->level_ids.size() - 1u) / 2u ||
        std::any_of(query->level_ids.begin(), query->level_ids.end(), [](GLuint id) { return id == 0u; }))
        return;
    query->measured_levels = count;
    ::glQueryCounter(query->level_ids[0], GL_TIMESTAMP);
}

void mark_working_gpu_level(GpuPaintPersistentHierarchyWorkingTimerQuery* query, uint32_t index)
{
    if (query && query->measured_levels != 0u && index <= query->measured_levels * 2u)
        ::glQueryCounter(query->level_ids[index], GL_TIMESTAMP);
}

void clear_height_fast_drain_gpu_sample(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    runtime.height_fast_drain_sample_batch_token = 0u;
    runtime.height_fast_drain_sample_update_serial = 0u;
    runtime.height_fast_drain_sample_gpu_us = 0u;
    runtime.height_fast_drain_sample_segment_count = 0u;
}

void apply_height_fast_drain_gpu_sample(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingGlSet& publication)
{
    if (!runtime.height_fast_drain_adaptive_batching ||
        publication.update_serial == 0u ||
        publication.adaptive_batch_token == 0u ||
        runtime.height_fast_drain_sample_batch_token !=
            publication.adaptive_batch_token ||
        runtime.height_fast_drain_sample_update_serial !=
            publication.update_serial)
        return;

    auto& batch_limit = publication.height_single_root_slice ?
        runtime.continuation_height_root_limit : runtime.continuation_segment_batch_limit;
    const uint32_t previous = batch_limit;
    uint32_t selected = previous;
    // A successful full quantum below the normal timing range is evidence
    // that a frozen height replay can probe a larger prefix. Never use a
    // short tail, a work continuation or a stale sample as that evidence.
    if (runtime.height_fast_drain_input_frozen && publication.height_single_root_slice &&
        !publication.work_continuation_pending && previous > 0u && previous < 32u &&
        runtime.height_fast_drain_sample_segment_count == previous &&
        runtime.height_fast_drain_sample_gpu_us <= 20'000u) {
        selected = std::min(32u, previous * 2u);
    } else if (publication.height_single_root_slice && previous >= 32u &&
        runtime.height_fast_drain_sample_segment_count >= 32u) {
        const uint64_t gpu_us = runtime.height_fast_drain_sample_gpu_us;
        const auto* layers = find_layered_state(runtime);
        if (gpu_us <= 20'000u)
            selected = std::min(layers && layers->height_private_replay_worker ?
                kGpuPaintHeightReplayRoots : kGpuPaintHeightSingleRootSliceRoots, previous * 2u);
        else if (gpu_us >= 34'000u)
            selected = std::max(32u, previous / 2u);
    } else if (!publication.height_single_root_slice && previous >= 32u &&
        runtime.height_fast_drain_sample_segment_count >= 32u) {
        constexpr std::array<uint32_t, 4> quanta {32u, 64u, 96u, 128u};
        auto current = std::lower_bound(
            quanta.begin(), quanta.end(), previous);
        if (current == quanta.end())
            current = std::prev(quanta.end());
        const uint64_t gpu_us = runtime.height_fast_drain_sample_gpu_us;
        // Move one rung per completed timestamp toward a 20-30 ms dispatch.
        if (gpu_us <= 20'000u && std::next(current) != quanta.end())
            selected = *std::next(current);
        else if (gpu_us >= 34'000u && current != quanta.begin())
            selected = *std::prev(current);
        else
            selected = *current;
    }
    batch_limit = selected;
    if (selected != previous) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_height_fast_drain_batch_plan"
                << " stroke_id=" << runtime.stroke_id
                << " result=gpu_time_adapted"
                << " update_serial=" << publication.update_serial
                << " adaptive_batch_token="
                << publication.adaptive_batch_token
                << " sample_gpu_us="
                << runtime.height_fast_drain_sample_gpu_us
                << " sample_segment_count="
                << runtime.height_fast_drain_sample_segment_count
                << " previous_segment_batch_limit=" << previous
                << " selected_segment_batch_limit=" << selected
                << " batching_policy=" << (publication.height_single_root_slice ?
                    "height_single_root_work_bounded_v1" : "32_64_96_128_v2")
                << " target_gpu_us=26000";
        });
    }
    clear_height_fast_drain_gpu_sample(runtime);
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus fail(
    GpuPaintPersistentHierarchyWorkingRuntimeStatus status,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report,
    GLenum error = GL_NO_ERROR)
{
    report.status = status;
    report.gl_error = error;
    return status;
}

bool bind_owner(GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    const std::thread::id current = std::this_thread::get_id();
    if (!runtime.owner_thread_bound) {
        runtime.owner_thread = current;
        runtime.owner_thread_bound = true;
        return true;
    }
    return runtime.owner_thread == current;
}

void delete_buffer(GLuint& value)
{
    gpu_paint_track_buffer_retirement(value);
    if (value != 0u)
        ::Slic3r::GUI::paint_compute::DeleteBuffers(1, &value);
    value = 0u;
}

void delete_texture(GLuint& value)
{
    if (value != 0u)
        ::Slic3r::GUI::paint_compute::DeleteTextures(1, &value);
    value = 0u;
}

void release_hierarchy_set(GpuPaintPersistentHierarchyGlBufferSet& set)
{
    if (set.publication_fence != nullptr)
        ::Slic3r::GUI::paint_compute::DeleteSync(set.publication_fence);
    set.publication_fence = nullptr;
    delete_texture(set.root_tbo);
    delete_texture(set.child_block_tbo);
    delete_texture(set.pool_slot_tbo);
    delete_buffer(set.header_ssbo);
    delete_buffer(set.root_ssbo);
    delete_buffer(set.child_block_ssbo);
    delete_buffer(set.pool_slot_ssbo);
    set = GpuPaintPersistentHierarchyGlBufferSet {};
}

void release_work_set(GpuPaintPersistentHierarchyWorkingGlSet& set)
{
    if (set.completion_fence != nullptr)
        ::Slic3r::GUI::paint_compute::DeleteSync(set.completion_fence);
    set.completion_fence = nullptr;
    delete_buffer(set.dispatch_evidence_ssbo);
    delete_texture(set.cow_override_tbo);
    delete_buffer(set.cow_override_ssbo);
    set.dispatch_evidence_word_capacity = 0u;
    set.dispatch_evidence_layout = GpuPaintDispatchEvidenceLayout::None;
    set.dispatch_evidence_empty = false;
    release_hierarchy_set(set.hierarchy);
    set = GpuPaintPersistentHierarchyWorkingGlSet {};
}

// A page cache exposes its GL buffer/texture through a working set. The cache
// owner, not the aliasing work set, owns those GL names. This distinction lets
// a terminal working value, its committed residency and the next stroke share
// one immutable root/cache allocation without a rebuild or double deletion.
void release_page_cache_and_alias_owner(
    std::shared_ptr<GpuPaintWorkingPageCache>& cache,
    GpuPaintPersistentHierarchyWorkingGlSet& owner, bool preserve_pins = false)
{
    if (cache) {
        if (owner.cow_override_ssbo == cache->buffer)
            owner.cow_override_ssbo = 0u;
        if (owner.cow_override_tbo == cache->texture)
            owner.cow_override_tbo = 0u;
        // Pins are stroke-local mutable cache policy. The immutable archive
        // and already uploaded blocks remain valid for other shared owners.
        if (!preserve_pins) cache->clear_pins();
        cache.reset();
    }
    release_work_set(owner);
}

void release_layered_state(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    const auto found = g_layered_working_states.find(&runtime);
    if (found == g_layered_working_states.end())
        return;
    if (found->second.page_receipt_shadow) {
        found->second.page_receipt_shadow->cancel_requested.store(
            true, std::memory_order_relaxed);
        found->second.page_receipt_shadow.reset();
    }
    release_archive_checkpoint(found->second);
    // A pending seed owns another entry in this same registry. Detach it
    // before erase so its destructor cannot recursively modify the container
    // while the outer node's destructor is running.
    auto pending_seed = std::move(found->second.pending_paged_source);
    auto pending_replay = std::move(found->second.height_replay_job);
    release_page_cache_and_alias_owner(
        found->second.page_cache, found->second.shared_base,
        found->second.height_private_replay_worker && found->second.page_cache_borrowed);
    g_layered_working_states.erase(found);
    pending_seed.reset();
    pending_replay.reset();
}

// Scratch buffers are command inputs, not hierarchy state.  Deleting them is
// safe while older commands are in flight (OpenGL retains the referenced
// storage), and prevents a new stroke from overwriting storage still consumed
// by the old command stream after a cancel or context-local restart.
void release_scratch_buffers(GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    delete_buffer(runtime.segment_ssbo);
    delete_buffer(runtime.fixed_root_ssbo);
    delete_buffer(runtime.frontier_a_ssbo);
    delete_buffer(runtime.frontier_b_ssbo);
    delete_buffer(runtime.control_ssbo);
    delete_buffer(runtime.completion_receipt_ssbo);
    runtime.control_capacity_bytes = runtime.completion_receipt_capacity_bytes = 0u;
    runtime.completion_receipt_diagnostic_variant = GpuPaintWorkingDiagnosticVariant::None;
    runtime.completion_receipt_program = 0u;
    runtime.completion_receipt_header_ssbo = 0u;
    runtime.completion_receipt_stroke_id = 0u;
    runtime.completion_receipt_update_serial = 0u;
    // Keep the generation monotonic even when a scratch allocation is rebuilt.
    // A stale candidate cannot consume a receipt from the replacement slot.
    delete_buffer(runtime.history_facet_head_ssbo);
    delete_buffer(runtime.history_node_ssbo);
    delete_buffer(runtime.history_patch_ssbo);
    runtime.segment_capacity_bytes = 0u;
    runtime.fixed_root_capacity_bytes = 0u;
    runtime.frontier_capacity = 0u;
    runtime.history_facet_head_capacity_bytes = 0u;
    runtime.history_node_capacity_bytes = 0u;
    runtime.history_patch_capacity_bytes = 0u;
    runtime.history_facet_head_sparse_restore_required = false;
    runtime.uploaded_segment_count = 0u;
    runtime.uploaded_root_count = 0u;
    runtime.history_uploaded_segment_count = 0u;
    runtime.history_uploaded_facet_count = 0u;
    runtime.prepared_rebase_removed_segment_count = 0u;
    runtime.prepared_rebase_removed_root_count = 0u;
    runtime.pending_rebase_removed_segment_count = 0u;
    runtime.pending_rebase_removed_root_count = 0u;
    runtime.pending_rebase_segment_count = 0u;
    runtime.pending_rebase_history_node_count = 0u;
    runtime.append_rebase_relocation_in_flight = false;
    runtime.pending_rebase_gpu_copy_bytes = 0u;
    runtime.pending_rebase_scratch_before_bytes = 0u;
    runtime.pending_rebase_scratch_after_bytes = 0u;
    runtime.pending_rebase_scratch_reclaimed_bytes = 0u;
    runtime.history_rebase_head_facets.clear();
    runtime.history_cross_stroke_reset_facets.clear();
    runtime.history_active_facets.clear();
    runtime.history_facet_head.clear();
    runtime.history_facet_tail.clear();
    runtime.history_node_segment.clear();
    runtime.history_node_next.clear();
    runtime.history_node_root.clear();
}

// Both sets must be idle and without retained WORK cursors. These traversal
// queues and the replace-in-full patch stream hold no persistent authority.
// Keep the complete append/history epoch and sparse CPU facet chains.
uint64_t release_idle_frontier_and_patch(GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    const uint64_t retired = uint64_t(runtime.frontier_capacity) *
        sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord) * 2u +
        runtime.history_patch_capacity_bytes;
    delete_buffer(runtime.frontier_a_ssbo);
    delete_buffer(runtime.frontier_b_ssbo);
    runtime.frontier_capacity = 0u;
    delete_buffer(runtime.history_patch_ssbo);
    runtime.history_patch_capacity_bytes = 0u;
    return retired;
}

// A flattening checkpoint reads READY/CANDIDATE hierarchy buffers
// plus its two traversal frontiers; it never dereferences the stroke-history
// head table or the transient history-patch stream. Under residency pressure we
// can therefore retire those two allocations before creating the checkpoint
// destination. The CPU head table and its compact active-facet list remain
// untouched, so the next ordinary suffix dispatch can reconstruct the GPU
// table with O(active facets) patches instead of uploading one uint for every
// source facet. Segment/root/history-node append arenas stay resident because
// they carry the already GPU-compacted suffix across the bridge wire rebase.

bool create_buffer(GLuint& buffer, size_t bytes, GLenum usage,
                   GLenum* out_gl_error = nullptr,
                   const char* allocation_role = nullptr)
{
    ::glGenBuffers(1, &buffer);
    if (buffer == 0u) {
        if (out_gl_error != nullptr)
            *out_gl_error = ::Slic3r::GUI::paint_compute::GetError();
        return false;
    }
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::BufferData(GL_SHADER_STORAGE_BUFFER,
                   static_cast<GLsizeiptr>(std::max(bytes, kMinimumBufferBytes)),
                   nullptr, usage);
    gpu_paint_track_buffer_allocation(allocation_role != nullptr ? allocation_role :
        (usage == GL_STREAM_READ ? "working.readback" : "working.buffer"),
        buffer, std::max(bytes, kMinimumBufferBytes));
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    const GLenum gl_error = ::Slic3r::GUI::paint_compute::GetError();
    if (out_gl_error != nullptr)
        *out_gl_error = gl_error;
    return gl_error == GL_NO_ERROR;
}

bool create_tbo(GLuint buffer, GLuint& texture)
{
    ::glGenTextures(1, &texture);
    if (texture == 0u)
        return false;
    ::glBindTexture(GL_TEXTURE_BUFFER, texture);
    ::Slic3r::GUI::paint_compute::TexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, buffer);
    ::glBindTexture(GL_TEXTURE_BUFFER, 0u);
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

void release_working_evidence_set(GpuPaintPersistentHierarchyWorkingGlSet& set)
{
    delete_buffer(set.dispatch_evidence_ssbo);
    set.dispatch_evidence_word_capacity = 0u;
    set.dispatch_evidence_layout = GpuPaintDispatchEvidenceLayout::None;
    set.dispatch_evidence_empty = false;
}

bool ensure_working_evidence_set(GpuPaintPersistentHierarchyWorkingGlSet& set,
                                uint32_t evidence_word_capacity,
                                GpuPaintDispatchEvidenceLayout layout)
{
    if (layout != GpuPaintDispatchEvidenceLayout::PageDirtyBitmap || evidence_word_capacity == 0u)
        return false;
    if (set.dispatch_evidence_word_capacity == evidence_word_capacity &&
        set.dispatch_evidence_layout == layout && set.dispatch_evidence_ssbo != 0u)
        return true;
    release_working_evidence_set(set);
    const uint64_t bytes = uint64_t(evidence_word_capacity) * sizeof(uint32_t);
    if (bytes > std::numeric_limits<size_t>::max() ||
        !create_buffer(set.dispatch_evidence_ssbo, static_cast<size_t>(bytes),
                       GL_DYNAMIC_COPY, nullptr, "working.page_dirty_bitmap")) {
        release_working_evidence_set(set);
        return false;
    }
    set.dispatch_evidence_word_capacity = evidence_word_capacity;
    set.dispatch_evidence_layout = layout;
    return true;
}

// The working layer owns only a dense root directory plus compact root/page
// overrides. Page handles use one virtual namespace: committed source pages are
// followed by an optional immutable parent range and then by the mutable local
// delta. Every boundary is a capacity boundary rather than a live-page count;
// this keeps handles stable while pages are appended and makes routing O(1).
constexpr uint32_t kCowNodeWords = 4u;
constexpr uint32_t kCowPageWords = 20u;
static_assert(kCowNodeWords * sizeof(uint32_t) ==
              sizeof(GpuPaintPersistentHierarchyRoot));
static_assert(kCowPageWords * sizeof(uint32_t) ==
              sizeof(GpuPaintSparseChildBlock) +
                  sizeof(GpuPaintSparsePoolSlot));

// Virtual Page addresses are remapped through the bounded block cache.
// Retain a finite protocol domain (including the frontier slot*4 lane and one
// archive block reserve); this does not admit any larger resident allocation.
bool cow_virtual_page_capacity_fits(uint64_t capacity)
{
    return gpu_paint_archive_address_capacity_plan(0u, 0u, capacity, 0u,
        GpuPaintArchiveAddressing::BlockPaged).pages_fit;
}

bool cow_override_layout_bytes(uint32_t root_count,
                               uint32_t root_override_capacity,
                               uint32_t page_override_capacity,
                               uint64_t& out_bytes)
{
    const uint64_t words = static_cast<uint64_t>(root_count) +
        static_cast<uint64_t>(root_override_capacity) *
            (1u + kCowNodeWords) +
        static_cast<uint64_t>(page_override_capacity) * kCowPageWords;
    if (words == 0u || words > std::numeric_limits<uint32_t>::max() ||
        words > std::numeric_limits<uint64_t>::max() / sizeof(uint32_t)) {
        out_bytes = 0u;
        return false;
    }
    out_bytes = words * sizeof(uint32_t);
    return out_bytes <= static_cast<uint64_t>(
        std::numeric_limits<GLsizeiptr>::max());
}

bool cow_set_matches(
    const GpuPaintPersistentHierarchyWorkingGlSet& set,
    const GpuPaintPersistentHierarchyGlView& source,
    uint32_t base_page_capacity,
    uint32_t root_override_capacity,
    uint32_t page_override_capacity)
{
    const uint64_t virtual_page_capacity =
        static_cast<uint64_t>(base_page_capacity) + page_override_capacity;
    return base_page_capacity >= source.page_capacity &&
           cow_virtual_page_capacity_fits(virtual_page_capacity) &&
           set.hierarchy.header_ssbo != 0u &&
           set.cow_override_ssbo != 0u && set.cow_override_tbo != 0u &&
           set.cow_initialized &&
           set.hierarchy.root_count == source.root_count &&
           set.hierarchy.page_capacity == virtual_page_capacity &&
           set.cow_root_override_capacity == root_override_capacity &&
           set.cow_override_page_capacity == page_override_capacity;
}

bool cow_set_storage_matches(
    const GpuPaintPersistentHierarchyWorkingGlSet& set,
    uint32_t root_count,
    uint32_t root_override_capacity,
    uint32_t page_override_capacity)
{
    return set.hierarchy.header_ssbo != 0u &&
           set.cow_override_ssbo != 0u && set.cow_override_tbo != 0u &&
           set.cow_initialized && set.hierarchy.root_count == root_count &&
           set.cow_root_override_capacity == root_override_capacity &&
           set.cow_override_page_capacity == page_override_capacity;
}

bool clear_cow_root_directory(
    GpuPaintPersistentHierarchyWorkingGlSet& set,
    uint32_t root_count)
{
    const uint64_t bytes = static_cast<uint64_t>(root_count) *
        sizeof(uint32_t);
    if (set.cow_override_ssbo == 0u || bytes == 0u ||
        bytes > static_cast<uint64_t>(
            std::numeric_limits<GLsizeiptr>::max()))
        return false;
    const uint32_t invalid = kGpuPaintSparseInvalidSlot;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, set.cow_override_ssbo);
    ::Slic3r::GUI::paint_compute::ClearBufferSubData(
        GL_SHADER_STORAGE_BUFFER, GL_R32UI, 0,
        static_cast<GLsizeiptr>(bytes), GL_RED_INTEGER,
        GL_UNSIGNED_INT, &invalid);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    set.cow_directory_empty = ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
    return set.cow_directory_empty;
}

bool ensure_cow_set(
    GpuPaintPersistentHierarchyWorkingGlSet& set,
    const GpuPaintPersistentHierarchyGlView& source,
    uint32_t base_page_capacity,
    uint32_t root_override_capacity,
    uint32_t page_override_capacity,
    bool& out_created)
{
    out_created = false;
    const uint64_t virtual_page_capacity =
        static_cast<uint64_t>(base_page_capacity) + page_override_capacity;
    if (base_page_capacity >= source.page_capacity &&
        cow_virtual_page_capacity_fits(virtual_page_capacity) &&
        cow_set_storage_matches(set, source.root_count,
                                root_override_capacity,
                                page_override_capacity)) {
        set.hierarchy.page_capacity =
            static_cast<uint32_t>(virtual_page_capacity);
        set.hierarchy.allocator_epoch = source.allocator_epoch;
        return true;
    }

    release_hierarchy_set(set.hierarchy);
    delete_texture(set.cow_override_tbo);
    delete_buffer(set.cow_override_ssbo);
    set.cow_initialized = false;
    set.cow_root_override_capacity = 0u;
    set.cow_override_page_capacity = 0u;
    set.cow_root_override_count = 0u;
    set.cow_override_page_count = 0u;
    set.cow_override_bytes = 0u;
    set.cow_directory_empty = false;

    uint64_t override_bytes = 0u;
    const uint64_t root_directory_bytes =
        static_cast<uint64_t>(source.root_count) * sizeof(uint32_t);
    if (root_override_capacity == 0u || page_override_capacity == 0u ||
        base_page_capacity < source.page_capacity ||
        !cow_virtual_page_capacity_fits(virtual_page_capacity) ||
        root_directory_bytes > static_cast<uint64_t>(
            std::numeric_limits<GLsizeiptr>::max()) ||
        !cow_override_layout_bytes(source.root_count, root_override_capacity,
                                   page_override_capacity, override_bytes) ||
        !create_buffer(set.hierarchy.header_ssbo,
                       sizeof(GpuPaintPersistentHierarchyGpuHeader),
                       GL_DYNAMIC_COPY) ||
        !create_buffer(set.cow_override_ssbo,
                       static_cast<size_t>(override_bytes), GL_DYNAMIC_COPY) ||
        !create_tbo(set.cow_override_ssbo, set.cow_override_tbo)) {
        release_hierarchy_set(set.hierarchy);
        delete_texture(set.cow_override_tbo);
        delete_buffer(set.cow_override_ssbo);
        return false;
    }

    // Only the directory requires initialization. Compact root/page payload is
    // written completely before its directory/parent handle is published.
    if (!clear_cow_root_directory(set, source.root_count)) {
        release_hierarchy_set(set.hierarchy);
        delete_texture(set.cow_override_tbo);
        delete_buffer(set.cow_override_ssbo);
        return false;
    }

    set.hierarchy.root_count = source.root_count;
    set.hierarchy.page_capacity =
        static_cast<uint32_t>(virtual_page_capacity);
    set.hierarchy.allocator_epoch = source.allocator_epoch;
    set.hierarchy.resident_bytes =
        sizeof(GpuPaintPersistentHierarchyGpuHeader) + override_bytes;
    set.cow_root_override_capacity = root_override_capacity;
    set.cow_override_page_capacity = page_override_capacity;
    set.cow_override_bytes = override_bytes;
    set.cow_initialized = true;
    out_created = true;
    return true;
}
bool upload_buffer(GLuint buffer, const void* data, size_t bytes)
{
    if (buffer == 0u || data == nullptr || bytes == 0u)
        return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                      static_cast<GLsizeiptr>(bytes), data);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

bool clear_u32_buffer(GLuint buffer, uint32_t value)
{
    if (buffer == 0u)
        return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::ClearBufferData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER,
                        GL_UNSIGNED_INT, &value);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

bool upload_buffer_offset(GLuint buffer, const void* data,
                          size_t offset_bytes, size_t bytes)
{
    if (buffer == 0u || data == nullptr || bytes == 0u)
        return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER,
                      static_cast<GLintptr>(offset_bytes),
                      static_cast<GLsizeiptr>(bytes), data);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

bool copy_buffer_range(GLuint source, GLuint destination,
                       size_t source_offset_bytes,
                       size_t destination_offset_bytes, size_t bytes)
{
    if (source == 0u || destination == 0u || source == destination ||
        bytes == 0u ||
        source_offset_bytes > static_cast<size_t>(
            std::numeric_limits<GLintptr>::max()) ||
        destination_offset_bytes > static_cast<size_t>(
            std::numeric_limits<GLintptr>::max()) ||
        bytes > static_cast<size_t>(std::numeric_limits<GLsizeiptr>::max()))
        return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, source);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, destination);
    ::Slic3r::GUI::paint_compute::CopyBufferSubData(
        GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER,
        static_cast<GLintptr>(source_offset_bytes),
        static_cast<GLintptr>(destination_offset_bytes),
        static_cast<GLsizeiptr>(bytes));
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, 0u);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_WRITE_BUFFER, 0u);
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

bool ensure_scratch_buffer(
    GLuint& buffer, size_t& capacity_bytes, size_t required_bytes)
{
    required_bytes = std::max(required_bytes, kMinimumBufferBytes);
    if (buffer != 0u && capacity_bytes >= required_bytes)
        return true;
    delete_buffer(buffer);
    capacity_bytes = 0u;
    if (!create_buffer(buffer, required_bytes, GL_DYNAMIC_DRAW))
        return false;
    capacity_bytes = required_bytes;
    return true;
}

bool growing_scratch_capacity(size_t capacity_bytes, uint64_t required_bytes,
                              uint64_t& out_capacity_bytes)
{
    required_bytes = std::max<uint64_t>(required_bytes, kMinimumBufferBytes);
    if (capacity_bytes >= required_bytes) {
        out_capacity_bytes = capacity_bytes;
        return true;
    }
    uint64_t grown_bytes = required_bytes;
    if (capacity_bytes != 0u) {
        const uint64_t growth = capacity_bytes / 2u;
        if (growth <= std::numeric_limits<uint64_t>::max() - capacity_bytes)
            grown_bytes = std::max<uint64_t>(
                required_bytes, static_cast<uint64_t>(capacity_bytes) + growth);
    }
    out_capacity_bytes = grown_bytes;
    return true;
}

bool round_up_append_capacity(uint64_t value, uint64_t quantum,
                              uint64_t& output)
{
    if (quantum == 0u)
        return false;
    const uint64_t remainder = value % quantum;
    if (remainder == 0u) {
        output = value;
        return true;
    }
    const uint64_t increment = quantum - remainder;
    if (value > std::numeric_limits<uint64_t>::max() - increment)
        return false;
    output = value + increment;
    return true;
}

enum class PlannedScratchBufferEnsureStatus : uint8_t {
    Success = 0u,
    PlanRejected,
    AllocationFailed,
    CopyFailed
};

struct PlannedScratchBufferEnsureResult {
    PlannedScratchBufferEnsureStatus status =
        PlannedScratchBufferEnsureStatus::PlanRejected;
    GLenum gl_error = GL_NO_ERROR;
    uint64_t current_capacity_bytes = 0u;
    uint64_t required_capacity_bytes = 0u;
    uint64_t planned_capacity_bytes = 0u;
    uint64_t final_capacity_bytes = 0u;
    bool buffer_resident_before = false;
    bool reused_existing = false;
    bool allocation_attempted = false;
    bool prefix_copied = false;
    uint64_t prefix_copy_bytes = 0u;

    bool success() const
    {
        return status == PlannedScratchBufferEnsureStatus::Success;
    }
};

PlannedScratchBufferEnsureResult ensure_planned_scratch_buffer(
    GLuint& buffer, size_t& capacity_bytes, size_t required_bytes,
    uint64_t planned_capacity_bytes, size_t maximum_capacity_bytes,
    const char* buffer_name, uint64_t stroke_id, uint64_t update_serial,
    bool preserve_prefix = false, size_t preserved_prefix_bytes = 0u)
{
    PlannedScratchBufferEnsureResult result;
    required_bytes = std::max(required_bytes, kMinimumBufferBytes);
    result.current_capacity_bytes = capacity_bytes;
    result.required_capacity_bytes = required_bytes;
    result.planned_capacity_bytes = planned_capacity_bytes;
    result.buffer_resident_before = buffer != 0u;
    const auto capacity_choice =
        gpu_paint_choose_persistent_hierarchy_scratch_buffer_capacity(
            buffer != 0u, capacity_bytes, required_bytes,
            planned_capacity_bytes, maximum_capacity_bytes);
    if (preserve_prefix && buffer != 0u &&
        (preserved_prefix_bytes > capacity_bytes ||
         preserved_prefix_bytes > planned_capacity_bytes))
        return result;
    if (capacity_choice.action ==
        GpuPaintPersistentHierarchyScratchBufferCapacityAction::Rejected) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_scratch_buffer_ensure"
                << " stroke_id=" << stroke_id
                << " update_serial=" << update_serial
                << " buffer=" << buffer_name
                << " result=plan_rejected"
                << " current_capacity_bytes=" << capacity_bytes
                << " required_capacity_bytes=" << required_bytes
                << " planned_capacity_bytes=" << planned_capacity_bytes
                << " maximum_capacity_bytes=" << maximum_capacity_bytes
                << " buffer_resident_before="
                << (result.buffer_resident_before ? 1 : 0)
                << " allocation_attempted=0"
                << " gl_error=" << GL_NO_ERROR;
        });
        return result;
    }
    if (capacity_choice.action ==
        GpuPaintPersistentHierarchyScratchBufferCapacityAction::Reuse) {
        result.status = PlannedScratchBufferEnsureStatus::Success;
        result.reused_existing = true;
        result.final_capacity_bytes = capacity_bytes;
        if (capacity_bytes != planned_capacity_bytes) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_scratch_buffer_ensure"
                    << " stroke_id=" << stroke_id
                    << " update_serial=" << update_serial
                    << " buffer=" << buffer_name
                    << " result=reused_existing"
                    << " current_capacity_bytes=" << capacity_bytes
                    << " required_capacity_bytes=" << required_bytes
                    << " planned_capacity_bytes=" << planned_capacity_bytes
                    << " maximum_capacity_bytes=" << maximum_capacity_bytes
                    << " planner_upper_bound_growth_skipped=1"
                    << " allocation_attempted=0"
                    << " gl_error=" << GL_NO_ERROR;
            });
        }
        return result;
    }

    result.allocation_attempted = true;
    GLenum gl_error = GL_NO_ERROR;
    GLuint replacement = 0u;
    GLuint& allocation_target = preserve_prefix ? replacement : buffer;
    if (!preserve_prefix) {
        delete_buffer(buffer);
        capacity_bytes = 0u;
    }
    if (!create_buffer(allocation_target,
                       static_cast<size_t>(planned_capacity_bytes),
                       GL_DYNAMIC_DRAW, &gl_error)) {
        delete_buffer(replacement);
        result.status = PlannedScratchBufferEnsureStatus::AllocationFailed;
        result.gl_error = gl_error;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_scratch_buffer_ensure"
                << " stroke_id=" << stroke_id
                << " update_serial=" << update_serial
                << " buffer=" << buffer_name
                << " result=allocation_failed"
                << " current_capacity_bytes="
                << result.current_capacity_bytes
                << " required_capacity_bytes=" << required_bytes
                << " planned_capacity_bytes=" << planned_capacity_bytes
                << " maximum_capacity_bytes=" << maximum_capacity_bytes
                << " buffer_resident_before="
                << (result.buffer_resident_before ? 1 : 0)
                << " allocation_attempted=1"
                << " gl_error=" << gl_error;
        });
        return result;
    }
    if (preserve_prefix && buffer != 0u && preserved_prefix_bytes != 0u) {
        if (!copy_buffer_range(buffer, replacement, 0u, 0u,
                               preserved_prefix_bytes)) {
            result.status = PlannedScratchBufferEnsureStatus::CopyFailed;
            result.gl_error = ::Slic3r::GUI::paint_compute::GetError();
            delete_buffer(replacement);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_append_buffer_migration"
                    << " stroke_id=" << stroke_id
                    << " update_serial=" << update_serial
                    << " buffer=" << buffer_name
                    << " result=gpu_copy_failed"
                    << " copied_prefix_bytes=" << preserved_prefix_bytes
                    << " old_capacity_bytes=" << capacity_bytes
                    << " new_capacity_bytes=" << planned_capacity_bytes
                    << " gl_error=" << result.gl_error;
            });
            return result;
        }
        result.prefix_copied = true;
        result.prefix_copy_bytes = preserved_prefix_bytes;
    }
    if (preserve_prefix) {
        delete_buffer(buffer);
        buffer = replacement;
    }
    capacity_bytes = static_cast<size_t>(planned_capacity_bytes);
    result.status = PlannedScratchBufferEnsureStatus::Success;
    result.final_capacity_bytes = capacity_bytes;
    return result;
}

enum class CompactedAppendBufferStatus : uint8_t {
    Success = 0u,
    InvalidArgument,
    AllocationFailed,
    CopyFailed
};

struct CompactedAppendBuffer {
    CompactedAppendBufferStatus status =
        CompactedAppendBufferStatus::InvalidArgument;
    GLuint buffer = 0u;
    size_t capacity_bytes = 0u;
    uint64_t copied_bytes = 0u;
};

// Build a compact append epoch without sending its live prefix through the CPU.
// Capacity is rounded to a coarse chunk but never exceeds the old allocation,
// so checkpoint compaction always releases or preserves scratch residency.
CompactedAppendBuffer compact_append_buffer(
    GLuint source, size_t source_capacity_bytes, size_t source_offset_bytes,
    size_t live_bytes, uint64_t chunk_bytes)
{
    CompactedAppendBuffer result;
    if (source == 0u || live_bytes == 0u ||
        source_offset_bytes > source_capacity_bytes ||
        live_bytes > source_capacity_bytes - source_offset_bytes)
        return result;

    uint64_t rounded_capacity = 0u;
    if (!round_up_append_capacity(
            std::max<uint64_t>(live_bytes, kMinimumBufferBytes), chunk_bytes,
            rounded_capacity))
        return result;
    rounded_capacity = std::min<uint64_t>(rounded_capacity,
                                          source_capacity_bytes);
    if (rounded_capacity < live_bytes ||
        rounded_capacity > std::numeric_limits<size_t>::max())
        return result;

    GLenum gl_error = GL_NO_ERROR;
    if (!create_buffer(result.buffer, static_cast<size_t>(rounded_capacity),
                       GL_DYNAMIC_DRAW, &gl_error)) {
        result.status = CompactedAppendBufferStatus::AllocationFailed;
        return result;
    }
    if (!copy_buffer_range(source, result.buffer, source_offset_bytes, 0u,
                           live_bytes)) {
        delete_buffer(result.buffer);
        result.status = CompactedAppendBufferStatus::CopyFailed;
        return result;
    }
    result.status = CompactedAppendBufferStatus::Success;
    result.capacity_bytes = static_cast<size_t>(rounded_capacity);
    result.copied_bytes = live_bytes;
    return result;
}

class ScopedWorkingPollTiming
{
public:
    ScopedWorkingPollTiming(const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
                           const GpuPaintPersistentHierarchyWorkingRuntimeReport& report,
                           const GpuPaintPersistentHierarchyWorkingRuntimeReport& output)
        : m_runtime(runtime), m_report(report), m_output(output),
          m_started_us(PaintProfiling::timestamp_us()) {}
    ~ScopedWorkingPollTiming()
    {
        const uint64_t elapsed = PaintProfiling::timestamp_us() - m_started_us;
        // Keep ordinary cheap zero-timeout waits quiet. A completed poll or
        // unexpectedly costly pending call still exposes its independent costs.
        if ((m_output.status == GpuPaintPersistentHierarchyWorkingRuntimeStatus::Pending ||
             m_output.status == GpuPaintPersistentHierarchyWorkingRuntimeStatus::NoCandidate) &&
            elapsed < 2000u)
            return;
        const uint64_t measured = m_report.cpu_poll_budget_reclaim_us +
            m_report.cpu_poll_timer_queries_us + m_report.cpu_poll_fence_us +
            m_report.cpu_poll_receipt_read_us;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_working_poll_timing"
                << " stroke_id=" << m_runtime.stroke_id
                << " result=" << static_cast<unsigned>(m_output.status)
                << " completion_receipt_policy=page_staging_v2"
                << " poll_wall_us=" << elapsed
                << " budget_reclaim_us=" << m_report.cpu_poll_budget_reclaim_us
                << " timer_query_us=" << m_report.cpu_poll_timer_queries_us
                << " fence_poll_us=" << m_report.cpu_poll_fence_us
                << " receipt_read_us=" << m_report.cpu_poll_receipt_read_us
                << " publication_other_us=" << (elapsed >= measured ? elapsed - measured : 0u)
                << " receipt_bytes=" << completion_receipt_bytes(m_runtime.diagnostic_variant);
        });
    }
private:
    const GpuPaintPersistentHierarchyWorkingRuntime& m_runtime;
    const GpuPaintPersistentHierarchyWorkingRuntimeReport& m_report;
    const GpuPaintPersistentHierarchyWorkingRuntimeReport& m_output;
    const uint64_t m_started_us;
};

bool ensure_control_storage(GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    const size_t bytes = control_storage_bytes(runtime.diagnostic_variant);
    if (!runtime.diagnostic_variant_latched) return false;
    if (runtime.control_ssbo != 0u) return runtime.control_capacity_bytes == bytes;
    if (!create_buffer(runtime.control_ssbo, bytes, GL_DYNAMIC_DRAW)) {
        delete_buffer(runtime.control_ssbo);
        return false;
    }
    runtime.control_capacity_bytes = bytes;
    return true;
}

bool ensure_completion_receipt(GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    const size_t bytes = completion_receipt_bytes(runtime.diagnostic_variant);
    if (!runtime.diagnostic_variant_latched) return false;
    if (runtime.completion_receipt_ssbo != 0u)
        return runtime.completion_receipt_capacity_bytes == bytes;
    if (!create_buffer(runtime.completion_receipt_ssbo, bytes, GL_STREAM_READ)) {
        delete_buffer(runtime.completion_receipt_ssbo);
        return false;
    }
    runtime.completion_receipt_capacity_bytes = bytes;
    return true;
}

bool reset_control_storage(GpuPaintPersistentHierarchyWorkingRuntime& runtime,
                           const GpuPaintPersistentHierarchyWorkingControlGpuRecord& control)
{
    if (runtime.control_capacity_bytes != control_storage_bytes(runtime.diagnostic_variant))
        return false;
    if (runtime.diagnostic_variant == GpuPaintWorkingDiagnosticVariant::CopyBirthV1) {
        CopyBirthControlStorage storage;
        storage.control = control;
        return upload_buffer(runtime.control_ssbo, &storage, sizeof(storage));
    }
    return upload_buffer(runtime.control_ssbo, &control, sizeof(control));
}

bool queue_completion_receipt(GpuPaintPersistentHierarchyWorkingRuntime& runtime,
                              GpuPaintPersistentHierarchyWorkingGlSet& candidate,
                              uint64_t update_serial)
{
    // Allocation was included in scratch admission and completed before the
    // dispatch. Never replace a slot while another candidate still owns it.
    if (runtime.completion_receipt_ssbo == 0u ||
        runtime.completion_receipt_capacity_bytes != completion_receipt_bytes(runtime.diagnostic_variant) ||
        runtime.control_capacity_bytes != control_storage_bytes(runtime.diagnostic_variant) ||
        candidate.completion_fence != nullptr ||
        runtime.completion_receipt_serial == std::numeric_limits<uint64_t>::max())
        return false;
    candidate.completion_receipt_serial = 0u;
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    if (!copy_buffer_range(candidate.hierarchy.header_ssbo,
            runtime.completion_receipt_ssbo, 0u,
            offsetof(WorkingCompletionReceipt, header), sizeof(WorkingCompletionReceipt::header)) ||
        !copy_buffer_range(runtime.control_ssbo,
            runtime.completion_receipt_ssbo, 0u,
            offsetof(WorkingCompletionReceipt, control), sizeof(WorkingCompletionReceipt::control)))
        return false;
    if (runtime.diagnostic_variant == GpuPaintWorkingDiagnosticVariant::CopyBirthV1 &&
        !copy_buffer_range(runtime.control_ssbo, runtime.completion_receipt_ssbo,
            offsetof(CopyBirthControlStorage, diagnostic), offsetof(CopyBirthCompletionReceipt, diagnostic),
            sizeof(CopyBirthDiagnosticTail)))
        return false;
    runtime.completion_receipt_diagnostic_variant = runtime.diagnostic_variant;
    runtime.completion_receipt_program = runtime.diagnostic_program;
    runtime.completion_receipt_header_ssbo = candidate.hierarchy.header_ssbo;
    runtime.completion_receipt_stroke_id = runtime.stroke_id;
    runtime.completion_receipt_update_serial = update_serial;
    candidate.completion_receipt_serial = ++runtime.completion_receipt_serial;
    return true;
}

bool read_buffer(GLuint buffer, size_t bytes, void* output)
{
    if (buffer == 0u || output == nullptr || bytes == 0u)
        return false;
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    ::Slic3r::GUI::paint_compute::GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                         static_cast<GLsizeiptr>(bytes), output);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}
void clear_dispatch_bindings()
{
    for (GLuint binding = 0u;
         binding < kGpuPaintPersistentHierarchyWorkingRequiredBindings;
         ++binding)
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, 0u);
    for (GLuint unit = 0u; unit < 5u; ++unit) {
        ::glActiveTexture(GL_TEXTURE0 + unit);
        ::glBindTexture(GL_TEXTURE_BUFFER, 0u);
    }
    ::glActiveTexture(GL_TEXTURE0);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_DISPATCH_INDIRECT_BUFFER, 0u);
    ::Slic3r::GUI::paint_compute::UseProgram(0u);
}

// Working hierarchy updates may be submitted while the outer mesh renderer is
// already using mm_gouraud. clear_dispatch_bindings() intentionally tears down
// the compute bindings, but GL_CURRENT_PROGRAM and GL_ACTIVE_TEXTURE are caller
// state: leaking program 0 makes both the GPU renderer and its TriangleSelector
// fallback skip the current frame. Restore the two global selections at the
// public dispatch boundary so every helper return path has the same contract.
class ScopedWorkingDispatchCallerState
{
public:
    ScopedWorkingDispatchCallerState()
    {
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_CURRENT_PROGRAM, &m_program);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_ACTIVE_TEXTURE, &m_active_texture);
    }

    ~ScopedWorkingDispatchCallerState()
    {
        ::glActiveTexture(static_cast<GLenum>(m_active_texture));
        ::Slic3r::GUI::paint_compute::UseProgram(static_cast<GLuint>(m_program));
    }

    ScopedWorkingDispatchCallerState(
        const ScopedWorkingDispatchCallerState&) = delete;
    ScopedWorkingDispatchCallerState& operator=(
        const ScopedWorkingDispatchCallerState&) = delete;

private:
    GLint m_program = 0;
    GLint m_active_texture = GL_TEXTURE0;
};

bool uniform_location(GLuint program, const char* name, GLint& output)
{
    output = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, name);
    return output >= 0 && ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

uint64_t combine_u64(uint32_t low, uint32_t high)
{
    return static_cast<uint64_t>(low) |
           (static_cast<uint64_t>(high) << 32u);
}

void split_u64(uint64_t value, uint32_t& low, uint32_t& high)
{
    low = static_cast<uint32_t>(value);
    high = static_cast<uint32_t>(value >> 32u);
}

bool source_view_complete(const GpuPaintPersistentHierarchyGlView& source)
{
    return source.resident && source.publication_verified &&
           !source.cow_override &&
           source.header_ssbo != 0u && source.root_ssbo != 0u &&
           source.child_block_ssbo != 0u && source.pool_slot_ssbo != 0u &&
           source.root_tbo != 0u && source.child_block_tbo != 0u &&
           source.pool_slot_tbo != 0u && source.root_count != 0u &&
           source.page_capacity != 0u && source.resident_bytes != 0u &&
           source.owner_resident_bytes >= source.resident_bytes;
}

bool source_tuple_matches(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    return runtime.source_valid && source_view_complete(runtime.source) &&
           runtime.source.working_revision == runtime.source_commit_revision &&
           runtime.source.allocator_epoch == runtime.source_allocator_epoch &&
           runtime.source.header_ssbo == runtime.source_header_ssbo &&
           runtime.source.root_ssbo == runtime.source_root_ssbo &&
           runtime.source.child_block_ssbo == runtime.source_child_block_ssbo &&
           runtime.source.pool_slot_ssbo == runtime.source_pool_slot_ssbo;
}

bool checked_add_u64(uint64_t value, uint64_t& total)
{
    if (value > std::numeric_limits<uint64_t>::max() - total)
        return false;
    total += value;
    return true;
}

uint64_t retained_scratch_resident_bytes(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    const auto* layers = find_layered_state(runtime);
    uint64_t bytes = layers && layers->archive_prefetch ?
        layers->archive_prefetch->bytes : 0u;
    const uint64_t frontier_bytes =
        static_cast<uint64_t>(runtime.frontier_capacity) *
        sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
    if (!checked_add_u64(runtime.segment_capacity_bytes, bytes) ||
        !checked_add_u64(runtime.fixed_root_capacity_bytes, bytes) ||
        !checked_add_u64(frontier_bytes, bytes) ||
        !checked_add_u64(frontier_bytes, bytes) ||
        !checked_add_u64(runtime.control_ssbo != 0u ? runtime.control_capacity_bytes : 0u, bytes) ||
        !checked_add_u64(runtime.completion_receipt_ssbo != 0u ?
            runtime.completion_receipt_capacity_bytes : 0u, bytes) ||
        !checked_add_u64(runtime.history_facet_head_capacity_bytes, bytes) ||
        !checked_add_u64(runtime.history_node_capacity_bytes, bytes) ||
        !checked_add_u64(runtime.history_patch_capacity_bytes, bytes))
        return 0u;
    return bytes;
}

// A successfully published READY image no longer consumes any append/history
// scratch. Reset the host append epoch immediately at commit time, while the
// user is not beginning the next drag, but keep all allocations resident. The
// dense head/tail arrays are repaired only at facets touched by the completed
// stroke. Their matching GPU head entries are invalidated by an ordered sparse
// patch prefix in the next dispatch.

bool working_evidence_bytes(uint32_t evidence_word_capacity, uint64_t& output)
{
    output = evidence_word_capacity == 0u ? 0u : std::max<uint64_t>(
        kMinimumBufferBytes, uint64_t(evidence_word_capacity) * sizeof(uint32_t));
    return true;
}

void populate_working_evidence_report(
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report,
    uint32_t evidence_word_capacity, GpuPaintDispatchEvidenceLayout layout)
{
    report.evidence_allocation_planned = true;
    report.dispatch_evidence_layout = layout;
    report.page_dirty_bitmap_word_capacity = evidence_word_capacity;
    working_evidence_bytes(evidence_word_capacity, report.page_dirty_bitmap_bytes);
}

void populate_working_evidence_report(
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report,
    const GpuPaintPersistentHierarchyWorkingGlSet& set)
{
    populate_working_evidence_report(report,
        set.dispatch_evidence_word_capacity, set.dispatch_evidence_layout);
    report.evidence_allocation_planned = false;
}

// Checkpoint conversion is intentionally asymmetric: the old READY allocation
// remains alive while a smaller compact CANDIDATE is built.  The steady-state
// planner uses two equal images, but charging that shape here would reject the
// very capacity shrink needed to escape residency pressure.

struct ScratchCapacityPlan {
    uint64_t segment_bytes = 0u;
    uint64_t root_bytes = 0u;
    uint64_t frontier_bytes = 0u;
    uint64_t history_head_bytes = 0u;
    uint64_t history_node_bytes = 0u;
    uint64_t history_patch_bytes = 0u;
    uint64_t resident_bytes = 0u;
    uint64_t append_migration_bytes = 0u;
    uint64_t total_bytes = 0u;
    bool exact_fit = false;
};

bool finish_scratch_plan(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    ScratchCapacityPlan& output)
{
    output.resident_bytes = 0u;
    output.append_migration_bytes = 0u;
    if (!checked_add_u64(output.segment_bytes, output.resident_bytes) ||
        !checked_add_u64(output.root_bytes, output.resident_bytes) ||
        !checked_add_u64(output.frontier_bytes, output.resident_bytes) ||
        !checked_add_u64(output.frontier_bytes, output.resident_bytes) ||
        !checked_add_u64(output.history_head_bytes, output.resident_bytes) ||
        !checked_add_u64(output.history_node_bytes, output.resident_bytes) ||
        !checked_add_u64(output.history_patch_bytes, output.resident_bytes) ||
        !checked_add_u64(completion_receipt_bytes(options.diagnostic_variant), output.resident_bytes) ||
        !checked_add_u64(control_storage_bytes(options.diagnostic_variant), output.resident_bytes))
        return false;
    // GL migrates one append buffer at a time. Metal command buffers retain
    // every source until completion, even after its public name was deleted.
    const auto migration = [&](uint64_t bytes) {
#ifdef __APPLE__
        return checked_add_u64(bytes, output.append_migration_bytes);
#else
        output.append_migration_bytes = std::max(output.append_migration_bytes, bytes);
        return true;
#endif
    };
    if (runtime.segment_ssbo != 0u &&
        output.segment_bytes > runtime.segment_capacity_bytes && !migration(runtime.segment_capacity_bytes))
        return false;
    if (runtime.fixed_root_ssbo != 0u &&
        output.root_bytes > runtime.fixed_root_capacity_bytes && !migration(runtime.fixed_root_capacity_bytes))
        return false;
    if (runtime.history_node_ssbo != 0u &&
        output.history_node_bytes > runtime.history_node_capacity_bytes && !migration(runtime.history_node_capacity_bytes))
        return false;
    output.total_bytes = output.resident_bytes;
    return checked_add_u64(output.append_migration_bytes, output.total_bytes);
}

// Reserve only append-only storage for a frozen suffix. Head patches and the
// traversal queues are per dispatch. Counting every future patch at once can
// reject a wire whose fixed inputs and largest ordinary packet both fit.
bool plan_height_append_window(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    uint32_t target_segments, uint32_t target_roots,
    uint32_t minimum_frontier, uint64_t budget, uint64_t max_block_bytes,
    const ScratchCapacityPlan& exact, ScratchCapacityPlan& result)
{
    const uint32_t end = uint32_t(wire.segments.size());
    if (target_segments >= end || target_roots >= wire.roots.size() ||
        (exact.segment_bytes <= runtime.segment_capacity_bytes &&
         exact.root_bytes <= runtime.fixed_root_capacity_bytes &&
         exact.history_node_bytes <= runtime.history_node_capacity_bytes))
        return false;

    constexpr uint64_t queue_entry = sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
    constexpr uint64_t patch_entry = sizeof(GpuPaintPersistentHierarchyHistoryPatchGpuRecord);
    const uint64_t queue_floor = uint64_t(minimum_frontier) * queue_entry;
    if (queue_floor > exact.frontier_bytes) return false;

    // Prefer one allocation for the immutable replay. If that cannot fit,
    // advance in bounded windows rather than reallocating for every predicate.
    uint32_t extra = end - target_segments;
    while (extra != 0u) {
        const uint32_t stop = target_segments + extra;
        const auto& last = wire.segments[stop - 1u];
        const uint64_t roots = uint64_t(last.root_offset) + last.root_count;
        if (roots <= target_roots || roots > wire.roots.size()) return false;
        auto plan = exact;
        plan.segment_bytes = std::max<uint64_t>(plan.segment_bytes, uint64_t(stop) * sizeof(last));
        plan.root_bytes = std::max<uint64_t>(plan.root_bytes, roots * sizeof(wire.roots.front()));
        plan.history_node_bytes = std::max<uint64_t>(plan.history_node_bytes, roots * 4u * sizeof(uint32_t));
        // gpu_paint_bound_height_slice caps the sum of all packet roots by
        // the frontier. Budget a head patch per such root on both sparse and
        // dense slices, keeping any larger restore stream from the exact plan.
        plan.history_patch_bytes = std::max(plan.history_patch_bytes,
            std::min<uint64_t>(roots, minimum_frontier) * patch_entry);
        plan.frontier_bytes = queue_floor;
        if (std::max({plan.segment_bytes, plan.root_bytes, plan.history_node_bytes}) <= max_block_bytes &&
            finish_scratch_plan(runtime, options, plan) && plan.total_bytes <= budget) {
            const uint64_t grow = std::min((budget - plan.total_bytes) / (2u * queue_entry + patch_entry),
                (exact.frontier_bytes - queue_floor) / queue_entry);
            plan.frontier_bytes += grow * queue_entry;
            plan.history_patch_bytes = std::max(plan.history_patch_bytes,
                std::min(roots, minimum_frontier + grow) * patch_entry);
            if (std::max(plan.history_patch_bytes, plan.frontier_bytes) <= max_block_bytes &&
                finish_scratch_plan(runtime, options, plan) && plan.total_bytes <= budget) {
                result = plan;
                return true;
            }
        }
        extra = std::min(kGpuPaintHeightSingleRootSliceRoots, extra / 2u);
    }
    return false;
}

bool planned_scratch_capacity(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    uint32_t target_segment_count,
    uint32_t target_root_count,
    bool exact_fit,
    ScratchCapacityPlan& output)
{
    output = {};
    output.exact_fit = exact_fit;
    if (target_segment_count == 0u ||
        target_segment_count > wire.segments.size() ||
        target_root_count == 0u || target_root_count > wire.roots.size())
        return false;
    const uint64_t required_segments = std::max<uint64_t>(
        kMinimumBufferBytes,
        static_cast<uint64_t>(target_segment_count) *
            sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord));
    const uint64_t required_roots = std::max<uint64_t>(
        kMinimumBufferBytes,
        static_cast<uint64_t>(target_root_count) *
            sizeof(GpuPaintSparseFixedPointRootGpuRecord));
    const auto plan_growing_capacity = [&](size_t current_capacity,
                                           uint64_t required_capacity,
                                           uint64_t append_chunk_bytes,
                                           uint64_t& planned_capacity) {
        // Match create/ensure on exact-fit and amortized plans alike.
        required_capacity = std::max<uint64_t>(required_capacity, kMinimumBufferBytes);
        if (current_capacity >= required_capacity) {
            planned_capacity = current_capacity;
            return true;
        }
        if (exact_fit) {
            planned_capacity = required_capacity;
            return true;
        }
        uint64_t grown_capacity = 0u;
        return growing_scratch_capacity(
                   current_capacity, required_capacity, grown_capacity) &&
               round_up_append_capacity(
                   grown_capacity, append_chunk_bytes, planned_capacity);
    };
    if (!plan_growing_capacity(runtime.segment_capacity_bytes,
                               required_segments,
                               kWireSegmentAppendChunkBytes,
                               output.segment_bytes) ||
        !plan_growing_capacity(runtime.fixed_root_capacity_bytes,
                               required_roots, kWireRootAppendChunkBytes,
                               output.root_bytes))
        return false;
    output.frontier_bytes =
        static_cast<uint64_t>(options.frontier_capacity) *
        sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
    if (options.use_history_index) {
        const uint64_t required_history_heads = std::max<uint64_t>(
            kMinimumBufferBytes,
            static_cast<uint64_t>(runtime.source.root_count) * sizeof(uint32_t));
        const uint64_t required_history_nodes = std::max<uint64_t>(
            kMinimumBufferBytes,
            static_cast<uint64_t>(target_root_count) * 4u * sizeof(uint32_t));
        output.history_head_bytes = runtime.history_facet_head_ssbo == 0u ?
            required_history_heads :
            std::max<uint64_t>(runtime.history_facet_head_capacity_bytes,
                               required_history_heads);
        if (!plan_growing_capacity(runtime.history_node_capacity_bytes,
                                   required_history_nodes,
                                   kHistoryNodeAppendChunkBytes,
                                   output.history_node_bytes))
            return false;

        // Every not-yet-uploaded facet predicate may need one head/tail patch.
        // Region span members are payload only and never generate patches.
        // This upper bound also applies when the CPU history table is empty:
        // a cold runtime creates and GPU-clears the head SSBO in dispatch,
        // then restores the current batch's nonempty heads sparsely. The old
        // dense-head upload did not need that stream, so conditioning this
        // count on history_facet_head being present under-planned zero patch
        // bytes after authority demotion / erase-all.
        uint64_t pending_root_count = 0u;
        for (uint32_t segment_index =
                 runtime.history_uploaded_segment_count;
             segment_index < target_segment_count; ++segment_index) {
            const auto& descriptor = wire.segments[segment_index];
            if (descriptor.operation != uint32_t(GpuPaintWorkingOperation::RegionCells)) {
                if (descriptor.root_offset > wire.roots.size() ||
                    descriptor.root_count > wire.roots.size() - descriptor.root_offset ||
                    !checked_add_u64(descriptor.root_count, pending_root_count))
                    return false;
            } else if (!visit_working_facet_roots(wire, descriptor,
                    [&](uint32_t, uint32_t) {
                        return checked_add_u64(1u, pending_root_count);
                    })) {
                return false;
            }
        }
        uint64_t pending_patch_count = pending_root_count;
        uint64_t pending_head_restore_count = 0u;
        if (runtime.history_facet_head_sparse_restore_required) {
            pending_head_restore_count =
                runtime.history_active_facets.size();
        } else {
            pending_head_restore_count =
                runtime.history_cross_stroke_reset_facets.size();
            if (!checked_add_u64(
                    runtime.history_rebase_head_facets.size(),
                    pending_head_restore_count))
                return false;
        }
        // Sparse restore supersedes the ordinary rebase-head stream because
        // clearing the new table already repairs facets whose chains became
        // empty. Otherwise reserve an ordered prefix for both cross-stroke
        // invalidations and same-stroke checkpoint rebase repairs.
        if (!checked_add_u64(pending_head_restore_count,
                             pending_patch_count) ||
            pending_patch_count >
            std::numeric_limits<uint64_t>::max() /
                sizeof(GpuPaintPersistentHierarchyHistoryPatchGpuRecord))
            return false;
        const uint64_t required_history_patches = pending_patch_count *
            sizeof(GpuPaintPersistentHierarchyHistoryPatchGpuRecord);
        if (runtime.history_patch_ssbo != 0u ||
            required_history_patches != 0u) {
            // The patch stream is transient and replaced in full every update;
            // it does not participate in append-arena prefix preservation.
            if (!plan_growing_capacity(runtime.history_patch_capacity_bytes,
                    required_history_patches, 1u,
                    output.history_patch_bytes))
                return false;
        }
    }
    return finish_scratch_plan(runtime, options, output);
}

// A checkpoint never consumes the newly rejected cumulative wire. It only
// compacts the publication-verified READY image and keeps the already-created
// wire/history scratch resident. Charging the rejected wire's next growth here
// would make the recovery dispatch fail for the same reason that requested it.
// Frontier storage is different: no frontier survives a completed publication,
// so the checkpoint may resize both ping-pong buffers to the exact traversal
// upper bound before allocating its destination image.

// The bridge retains this wire as an append-only stroke object, so steady-state
// dispatch identity checks can use its O(1) prefix cache. Isolated callers that
// construct a wire manually retain the validating fallback.
bool runtime_wire_prefix_hash(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint32_t segment_count,
    uint64_t& out_hash)
{
    return gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(
               wire, segment_count, out_hash) ||
           gpu_paint_persistent_hierarchy_working_wire_prefix_hash(
               wire, segment_count, out_hash);
}

bool brush_input_seal_is_current(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    return runtime.brush_input_frozen && runtime.brush_private_drain_supported &&
        source_tuple_matches(runtime) && runtime.brush_frozen_update_serial != 0u &&
        runtime.brush_frozen_update_serial == runtime.latest_requested_update_serial &&
        runtime.brush_frozen_wire_hash != 0u &&
        runtime.brush_frozen_wire_hash == runtime.latest_requested_wire_hash &&
        runtime.brush_frozen_wire_base_segment_count == runtime.wire_base_segment_count &&
        runtime.brush_frozen_segment_count != 0u;
}

bool brush_wire_matches_seal(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint64_t complete_wire_hash)
{
    return brush_input_seal_is_current(runtime) &&
        runtime.brush_frozen_wire_hash == complete_wire_hash &&
        runtime.brush_frozen_segment_count == wire.segments.size() &&
        runtime.brush_frozen_target_state == wire.target_state;
}

// Only the exact object whose payload ownership was consumed after validation
// can reuse its hash. A const reference to caller-owned vectors is not immutable.
bool sealed_brush_wire_hash(GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire, uint64_t& out_hash)
{
    if (runtime.brush_frozen_wire_owner.lock().get() == &wire) {
        out_hash = runtime.brush_frozen_wire_hash;
        return brush_wire_matches_seal(runtime, wire, out_hash);
    }
    ++runtime.brush_input_full_hash_count;
    return gpu_paint_persistent_hierarchy_working_wire_prefix_hash(
        wire, static_cast<uint32_t>(wire.segments.size()), out_hash);
}

void clear_brush_input_seal(GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    runtime.brush_private_drain_supported = false;
    runtime.brush_input_frozen = false;
    runtime.brush_frozen_wire_owner.reset();
    runtime.brush_frozen_update_serial = 0u;
    runtime.brush_frozen_wire_hash = 0u;
    runtime.brush_frozen_wire_base_segment_count = 0u;
    runtime.brush_frozen_segment_count = 0u;
    runtime.brush_frozen_target_state = 0u;
    runtime.brush_checkpoint_page_threshold = 0u;
    runtime.brush_input_full_hash_count = 0u;
}

bool same_fixed_root(const GpuPaintSparseFixedPointRootGpuRecord& lhs,
                     const GpuPaintSparseFixedPointRootGpuRecord& rhs)
{
    return lhs.ax == rhs.ax && lhs.ay == rhs.ay && lhs.az == rhs.az &&
           lhs.facet_id == rhs.facet_id && lhs.bx == rhs.bx &&
           lhs.by == rhs.by && lhs.bz == rhs.bz &&
           lhs.reserved0 == rhs.reserved0 && lhs.cx == rhs.cx &&
           lhs.cy == rhs.cy && lhs.cz == rhs.cz &&
           lhs.reserved1 == rhs.reserved1 && lhs.clip_a == rhs.clip_a &&
           lhs.clip_b == rhs.clip_b && lhs.clip_c == rhs.clip_c && lhs.clip_enabled == rhs.clip_enabled;
}

bool same_segment_except_root_offset(
    const GpuPaintPersistentHierarchyWorkingSegmentGpuRecord& lhs,
    const GpuPaintPersistentHierarchyWorkingSegmentGpuRecord& rhs)
{
    return lhs.root_count == rhs.root_count &&
           lhs.relation_dimensions == rhs.relation_dimensions &&
           lhs.sample_count == rhs.sample_count &&
           lhs.brush_end_q == rhs.brush_end_q &&
           lhs.inside_radius_q == rhs.inside_radius_q &&
           lhs.outside_radius_q == rhs.outside_radius_q &&
           lhs.precision_edge_limit_q == rhs.precision_edge_limit_q &&
           lhs.coverage_radius_q == rhs.coverage_radius_q &&
           lhs.categorical_threshold_u16 == rhs.categorical_threshold_u16 &&
           lhs.error_bound_u16 == rhs.error_bound_u16 &&
           lhs.target_state == rhs.target_state && lhs.max_lod == rhs.max_lod &&
           lhs.inside_proof_enabled == rhs.inside_proof_enabled &&
           lhs.operation == rhs.operation && lhs.reserved2 == rhs.reserved2;
}

bool compacted_wire_is_exact_suffix(
    const GpuPaintPersistentHierarchyWorkingWire& old_wire,
    const GpuPaintPersistentHierarchyWorkingWire& compacted_wire,
    uint32_t removed_segment_count,
    uint32_t removed_root_count)
{
    if (old_wire.abi_version != compacted_wire.abi_version ||
        old_wire.target_state != compacted_wire.target_state ||
        removed_segment_count == 0u ||
        removed_segment_count >= old_wire.segments.size() ||
        old_wire.segments.size() - removed_segment_count !=
            compacted_wire.segments.size() ||
        removed_root_count > old_wire.roots.size() ||
        old_wire.roots.size() - removed_root_count != compacted_wire.roots.size() ||
        old_wire.segments[removed_segment_count].root_offset !=
            removed_root_count ||
        compacted_wire.prefix_payload_hashes.size() !=
            compacted_wire.segments.size())
        return false;

    for (uint32_t index = 0u; index < compacted_wire.segments.size(); ++index) {
        const auto& old_descriptor =
            old_wire.segments[removed_segment_count + index];
        const auto& new_descriptor = compacted_wire.segments[index];
        if (!same_segment_except_root_offset(old_descriptor, new_descriptor) ||
            old_descriptor.root_offset < removed_root_count ||
            new_descriptor.root_offset !=
                old_descriptor.root_offset - removed_root_count)
            return false;
    }
    for (uint32_t index = 0u; index < compacted_wire.roots.size(); ++index) {
        if (!same_fixed_root(old_wire.roots[removed_root_count + index],
                             compacted_wire.roots[index]))
            return false;
    }
    uint64_t validated_hash = 0u;
    uint64_t cached_hash = 0u;
    return runtime_wire_prefix_hash(
               compacted_wire,
               static_cast<uint32_t>(compacted_wire.segments.size()),
               validated_hash) &&
           gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(
               compacted_wire,
               static_cast<uint32_t>(compacted_wire.segments.size()),
               cached_hash) &&
           validated_hash == cached_hash;
}

void populate_wire_compaction_report(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report)
{
    report.wire_base_segment_count = runtime.wire_base_segment_count;
    report.wire_compaction_count = runtime.wire_compaction_count;
    report.frontier_capacity = static_cast<uint32_t>(runtime.frontier_capacity);
    report.frontier_capacity_grow_count =
        runtime.frontier_capacity_grow_count;
    report.scratch_exact_fit_count = runtime.scratch_exact_fit_count;
    report.scratch_compaction_reclaimed_bytes =
        runtime.scratch_compaction_reclaimed_bytes;
    report.checkpoint_wire_compaction_required =
        runtime.checkpoint_wire_compaction_required;
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus prepare_append_arena_rebase(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& old_wire,
    uint32_t removed_segment_count, uint32_t removed_root_count,
    uint64_t update_serial,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report)
{
    if (runtime.append_rebase_relocation_in_flight)
        return GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument;
    if (removed_segment_count == 0u)
        return GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
    if (runtime.prepared_rebase_removed_segment_count != 0u ||
        runtime.prepared_rebase_removed_root_count != 0u) {
        return runtime.prepared_rebase_removed_segment_count ==
                       removed_segment_count &&
                   runtime.prepared_rebase_removed_root_count ==
                       removed_root_count ?
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success :
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument;
    }

    const uint32_t old_uploaded_segment_count =
        runtime.uploaded_segment_count;
    const uint32_t old_uploaded_root_count = runtime.uploaded_root_count;
    if (runtime.segment_ssbo == 0u || runtime.fixed_root_ssbo == 0u ||
        old_uploaded_segment_count <= removed_segment_count ||
        old_uploaded_segment_count > old_wire.segments.size() ||
        old_uploaded_root_count <= removed_root_count ||
        old_uploaded_root_count > old_wire.roots.size())
        return GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument;
    const auto& uploaded_tail =
        old_wire.segments[old_uploaded_segment_count - 1u];
    const uint64_t uploaded_root_end =
        static_cast<uint64_t>(uploaded_tail.root_offset) +
        uploaded_tail.root_count;
    if (uploaded_root_end != old_uploaded_root_count)
        return GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument;

    // The copied GPU prefix can still use an older index epoch. No records
    // may have been appended to that prefix before its relocation is queued.
    const auto relocation = gpu_paint_plan_append_rebase_relocation(
        runtime.pending_rebase_removed_segment_count,
        runtime.pending_rebase_removed_root_count,
        runtime.pending_rebase_segment_count,
        runtime.pending_rebase_history_node_count,
        old_uploaded_segment_count, old_uploaded_root_count,
        removed_segment_count, removed_root_count);
    if (!relocation.valid)
        return GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument;

    const uint32_t retained_segment_count =
        old_uploaded_segment_count - removed_segment_count;
    const uint32_t retained_root_count =
        old_uploaded_root_count - removed_root_count;
    const size_t segment_record_bytes =
        sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord);
    const size_t root_record_bytes =
        sizeof(GpuPaintSparseFixedPointRootGpuRecord);
    const size_t history_record_bytes = sizeof(uint32_t) * 4u;
    const size_t segment_copy_bytes =
        static_cast<size_t>(retained_segment_count) * segment_record_bytes;
    const size_t root_copy_bytes =
        static_cast<size_t>(retained_root_count) * root_record_bytes;

    const bool history_active =
        !runtime.history_facet_head.empty() ||
        !runtime.history_facet_tail.empty() ||
        !runtime.history_node_segment.empty() ||
        runtime.history_node_ssbo != 0u;
    std::vector<uint32_t> rebased_history_segments;
    std::vector<uint32_t> rebased_history_next;
    std::vector<uint32_t> rebased_history_roots;
    std::vector<uint32_t> rebased_active_facets;
    std::vector<uint32_t> rebased_heads;
    std::vector<uint32_t> rebased_tails;
    if (history_active) {
        if (runtime.history_facet_head.size() != runtime.source.root_count ||
            runtime.history_facet_tail.size() != runtime.source.root_count ||
            runtime.history_active_facets.size() >
                runtime.source.root_count ||
            runtime.history_node_ssbo == 0u ||
            runtime.history_node_segment.size() != old_uploaded_root_count ||
            runtime.history_node_next.size() != old_uploaded_root_count ||
            runtime.history_node_root.size() != old_uploaded_root_count ||
            runtime.history_uploaded_segment_count !=
                old_uploaded_segment_count)
            return GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument;

        rebased_history_segments.reserve(retained_root_count);
        rebased_history_next.reserve(retained_root_count);
        rebased_history_roots.reserve(retained_root_count);
        for (uint32_t old_index = removed_root_count;
             old_index < old_uploaded_root_count; ++old_index) {
            const uint32_t segment = runtime.history_node_segment[old_index];
            const uint32_t next = runtime.history_node_next[old_index];
            const uint32_t root = runtime.history_node_root[old_index];
            const bool dummy = segment == kGpuPaintSparseInvalidSlot;
            if ((!dummy && (segment < removed_segment_count ||
                            segment >= old_uploaded_segment_count)) ||
                root != old_index ||
                (dummy && next != kGpuPaintSparseInvalidSlot) ||
                (next != kGpuPaintSparseInvalidSlot &&
                 (next < removed_root_count ||
                  next >= old_uploaded_root_count)))
                return GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                    InvalidArgument;
            rebased_history_segments.emplace_back(
                dummy ? kGpuPaintSparseInvalidSlot : segment - removed_segment_count);
            rebased_history_next.emplace_back(
                next == kGpuPaintSparseInvalidSlot ? next :
                    next - removed_root_count);
            rebased_history_roots.emplace_back(root - removed_root_count);
        }

        // Iterate only first-touched facets. This list is maintained while
        // appending history, so checkpoint cost follows painted coverage and
        // never scans all 8M+ model facets or sorts all stroke roots.
        rebased_active_facets.reserve(runtime.history_active_facets.size());
        rebased_heads.reserve(runtime.history_active_facets.size());
        rebased_tails.reserve(runtime.history_active_facets.size());
        for (uint32_t facet : runtime.history_active_facets) {
            if (facet >= runtime.source.root_count)
                return GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                    InvalidArgument;
            uint32_t head = runtime.history_facet_head[facet];
            const uint32_t original_tail = runtime.history_facet_tail[facet];
            if (head == kGpuPaintSparseInvalidSlot ||
                original_tail == kGpuPaintSparseInvalidSlot)
                return GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                    InvalidArgument;
            while (head != kGpuPaintSparseInvalidSlot &&
                   head < removed_root_count) {
                if (head >= runtime.history_node_next.size())
                    return GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                        InvalidArgument;
                head = runtime.history_node_next[head];
            }
            if (head != kGpuPaintSparseInvalidSlot) {
                if (head >= old_uploaded_root_count)
                    return GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                        InvalidArgument;
                head -= removed_root_count;
            }
            uint32_t tail = original_tail;
            if (tail >= old_uploaded_root_count)
                return GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                    InvalidArgument;
            tail = tail < removed_root_count ?
                kGpuPaintSparseInvalidSlot : tail - removed_root_count;
            if ((head == kGpuPaintSparseInvalidSlot) !=
                (tail == kGpuPaintSparseInvalidSlot))
                return GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                    InvalidArgument;
            if (head != kGpuPaintSparseInvalidSlot)
                rebased_active_facets.emplace_back(facet);
            rebased_heads.emplace_back(head);
            rebased_tails.emplace_back(tail);
        }
    }

    CompactedAppendBuffer compact_segments = compact_append_buffer(
        runtime.segment_ssbo, runtime.segment_capacity_bytes,
        static_cast<size_t>(removed_segment_count) * segment_record_bytes,
        segment_copy_bytes, kWireSegmentAppendChunkBytes);
    CompactedAppendBuffer compact_roots = compact_append_buffer(
        runtime.fixed_root_ssbo, runtime.fixed_root_capacity_bytes,
        static_cast<size_t>(removed_root_count) * root_record_bytes,
        root_copy_bytes, kWireRootAppendChunkBytes);
    CompactedAppendBuffer compact_history;
    if (history_active) {
        compact_history = compact_append_buffer(
            runtime.history_node_ssbo,
            runtime.history_node_capacity_bytes,
            static_cast<size_t>(removed_root_count) * history_record_bytes,
            static_cast<size_t>(retained_root_count) * history_record_bytes,
            kHistoryNodeAppendChunkBytes);
    } else {
        compact_history.status = CompactedAppendBufferStatus::Success;
    }
    const auto compact_failed_status = [&]() {
        if (compact_segments.status ==
                CompactedAppendBufferStatus::CopyFailed ||
            compact_roots.status == CompactedAppendBufferStatus::CopyFailed ||
            compact_history.status == CompactedAppendBufferStatus::CopyFailed)
            return GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                BufferCopyFailed;
        if (compact_segments.status ==
                CompactedAppendBufferStatus::AllocationFailed ||
            compact_roots.status ==
                CompactedAppendBufferStatus::AllocationFailed ||
            compact_history.status ==
                CompactedAppendBufferStatus::AllocationFailed)
            return GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                BufferCreateFailed;
        return GpuPaintPersistentHierarchyWorkingRuntimeStatus::
            InvalidArgument;
    };
    if (compact_segments.status != CompactedAppendBufferStatus::Success ||
        compact_roots.status != CompactedAppendBufferStatus::Success ||
        compact_history.status != CompactedAppendBufferStatus::Success) {
        delete_buffer(compact_segments.buffer);
        delete_buffer(compact_roots.buffer);
        delete_buffer(compact_history.buffer);
        return compact_failed_status();
    }

    const uint64_t frontier_bytes = static_cast<uint64_t>(
        runtime.frontier_capacity) *
        sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
    const auto scratch_compaction =
        gpu_paint_plan_persistent_hierarchy_scratch_compaction(
            runtime.segment_capacity_bytes,
            runtime.fixed_root_capacity_bytes, frontier_bytes,
            runtime.history_facet_head_capacity_bytes,
            runtime.history_node_capacity_bytes,
            runtime.history_patch_capacity_bytes,
            (runtime.control_ssbo != 0u ? runtime.control_capacity_bytes : 0u) +
            (runtime.completion_receipt_ssbo != 0u ? runtime.completion_receipt_capacity_bytes : 0u),
            compact_segments.capacity_bytes, compact_roots.capacity_bytes,
            compact_history.capacity_bytes);
    if (!scratch_compaction.valid) {
        delete_buffer(compact_segments.buffer);
        delete_buffer(compact_roots.buffer);
        delete_buffer(compact_history.buffer);
        return GpuPaintPersistentHierarchyWorkingRuntimeStatus::
            AdmissionRejected;
    }

    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    delete_buffer(runtime.segment_ssbo);
    runtime.segment_ssbo = compact_segments.buffer;
    compact_segments.buffer = 0u;
    runtime.segment_capacity_bytes = compact_segments.capacity_bytes;
    delete_buffer(runtime.fixed_root_ssbo);
    runtime.fixed_root_ssbo = compact_roots.buffer;
    compact_roots.buffer = 0u;
    runtime.fixed_root_capacity_bytes = compact_roots.capacity_bytes;
    if (history_active) {
        delete_buffer(runtime.history_node_ssbo);
        runtime.history_node_ssbo = compact_history.buffer;
        compact_history.buffer = 0u;
        runtime.history_node_capacity_bytes = compact_history.capacity_bytes;
        runtime.history_node_segment.swap(rebased_history_segments);
        runtime.history_node_next.swap(rebased_history_next);
        runtime.history_node_root.swap(rebased_history_roots);
        for (size_t index = 0u;
             index < runtime.history_active_facets.size(); ++index) {
            const uint32_t facet = runtime.history_active_facets[index];
            runtime.history_facet_head[facet] = rebased_heads[index];
            runtime.history_facet_tail[facet] = rebased_tails[index];
        }
        // Keep invalidations for facets removed by an earlier, still-pending
        // rebase as well as heads changed by this copy. Dropping those entries
        // would leave stale GPU heads pointing into a different index epoch.
        gpu_paint_merge_append_rebase_head_facets(
            runtime.history_rebase_head_facets, runtime.history_active_facets);
        runtime.history_active_facets = std::move(rebased_active_facets);
        runtime.history_uploaded_segment_count = retained_segment_count;
    }
    delete_buffer(runtime.history_patch_ssbo);
    runtime.history_patch_capacity_bytes = 0u;
    runtime.uploaded_segment_count = retained_segment_count;
    runtime.uploaded_root_count = retained_root_count;
    runtime.prepared_rebase_removed_segment_count = removed_segment_count;
    runtime.prepared_rebase_removed_root_count = removed_root_count;
    runtime.pending_rebase_removed_segment_count = relocation.removed_segment_count;
    runtime.pending_rebase_removed_root_count = relocation.removed_root_count;
    runtime.pending_rebase_segment_count = retained_segment_count;
    runtime.pending_rebase_history_node_count =
        history_active ? retained_root_count : 0u;
    runtime.pending_rebase_gpu_copy_bytes =
        compact_segments.copied_bytes + compact_roots.copied_bytes +
        compact_history.copied_bytes;
    runtime.pending_rebase_scratch_before_bytes =
        scratch_compaction.before_bytes;
    runtime.pending_rebase_scratch_after_bytes =
        scratch_compaction.retained_bytes;
    runtime.pending_rebase_scratch_reclaimed_bytes =
        scratch_compaction.reclaimed_bytes;
    report.wire_rebase_gpu_copy_bytes =
        runtime.pending_rebase_gpu_copy_bytes;
    report.history_rebase_head_patch_count = static_cast<uint32_t>(
        runtime.history_rebase_head_facets.size());
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_persistent_hierarchy_append_arena_rebase"
            << " stroke_id=" << runtime.stroke_id
            << " result=gpu_suffix_compacted"
            << " update_serial=" << update_serial
            << " removed_segment_count=" << removed_segment_count
            << " removed_root_count=" << removed_root_count
            << " retained_segment_count=" << retained_segment_count
            << " retained_root_count=" << retained_root_count
            << " relocation_removed_segment_count="
            << runtime.pending_rebase_removed_segment_count
            << " relocation_removed_root_count="
            << runtime.pending_rebase_removed_root_count
            << " gpu_copy_bytes=" << runtime.pending_rebase_gpu_copy_bytes
            << " sparse_head_patch_count="
            << runtime.history_rebase_head_facets.size()
            << " scratch_reclaimed_bytes="
            << runtime.pending_rebase_scratch_reclaimed_bytes;
    });
    return GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
}

bool build_incremental_frontier(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint32_t applied_segment_count,
    uint32_t target_segment_count,
    bool full_replay,
    bool incremental_history_start,
    bool ordered_brush,
    const LayeredWorkingState* height_proof,
    SurfacePaintHostVector<GpuPaintPersistentHierarchyWorkingFrontierGpuRecord>& out_frontier)
{
    if (applied_segment_count > target_segment_count ||
        target_segment_count > wire.segments.size())
        return false;

    // History nodes and fixed roots are appended in exactly the same order.
    // Keep the earliest new root index per facet, not the upload cursor: an
    // earlier rejected dispatch may already have uploaded a larger prefix.
    // Sorting indices uses the same temporary payload as the old facet list.
    SurfacePaintHostVector<uint32_t> union_roots;
    for (uint32_t segment_index = applied_segment_count;
         segment_index < target_segment_count; ++segment_index) {
        const auto& descriptor = wire.segments[segment_index];
        if (uint64_t(descriptor.root_offset) + descriptor.root_count >
                std::numeric_limits<uint32_t>::max() ||
            !visit_working_facet_roots(wire, descriptor,
                [&](uint32_t root, uint32_t) {
                    union_roots.emplace_back(root);
                    return true;
                }))
            return false;
    }

    std::sort(union_roots.begin(), union_roots.end(), [&](uint32_t a, uint32_t b) {
        const uint32_t fa = wire.roots[a].facet_id, fb = wire.roots[b].facet_id;
        return fa < fb || (fa == fb && a < b);
    });
    if (ordered_brush && (full_replay || !incremental_history_start ||
            target_segment_count - applied_segment_count > kGpuPaintOrderedBrushWideBatchMaxSegments))
        return false;
    size_t unique_facets = 0u;
    for (size_t i = 0u; i < union_roots.size(); ++i)
        if (i == 0u || wire.roots[union_roots[i - 1u]].facet_id !=
                wire.roots[union_roots[i]].facet_id)
            ++unique_facets;
    out_frontier.clear();
    out_frontier.reserve(unique_facets);
    for (size_t first = 0u; first < union_roots.size();) {
        const uint32_t root = union_roots[first];
        GpuPaintPersistentHierarchyWorkingFrontierGpuRecord record;
        record.facet_id = wire.roots[root].facet_id;
        record.node_index = record.facet_id;
        if (height_proof && height_facet_multiplicity(*height_proof, record.facet_id) == 1u) {
            record.reserved |= kGpuPaintPersistentHierarchyHeightSingleton;
#ifdef __APPLE__
            // A proven singleton has no earlier coverage in this height stroke.
            // Replay its one descriptor from an empty mask. Otherwise a partial
            // brush mask retained by the predecessor can tip a boundary leaf
            // over the paint threshold and a matching erase will miss it.
            record.reserved |= kGpuPaintPersistentHierarchyWorkingFrontierFullReplay;
#endif
        }
        if (full_replay)
            record.reserved |=
                kGpuPaintPersistentHierarchyWorkingFrontierFullReplay;
        else if (incremental_history_start) {
            record.reserved |=
                kGpuPaintPersistentHierarchyWorkingFrontierIncrementalHistoryStart;
            record.reserved1 = root;
        }
        if (ordered_brush)
            record.reserved |= kGpuPaintPersistentHierarchyWorkingFrontierOrderedBrush;
        size_t end = first;
        do {
            if (ordered_brush) {
                const uint32_t index = union_roots[end];
                // At most64 descriptors: locate the owning span without a
                // second root-sized map or any full-mesh allocation.
                const auto begin = wire.segments.begin() + applied_segment_count;
                const auto finish = wire.segments.begin() + target_segment_count;
                auto descriptor = std::upper_bound(begin, finish, index,
                    [](uint32_t r, const auto& segment) { return r < segment.root_offset; });
                if (descriptor == begin)
                    return false;
                --descriptor;
                if (uint64_t(index) >= uint64_t(descriptor->root_offset) + descriptor->root_count)
                    return false;
                const uint32_t bit = uint32_t(descriptor - begin);
                if (bit >= kGpuPaintOrderedBrushWideBatchMaxSegments)
                    return false;
                const uint32_t mask = uint32_t(1u) << (bit & 31u);
                auto& pending = bit < 32u ? record.pending_new_mask : record.pending_new_mask_hi;
                if ((pending & mask) != 0u)
                    return false;
                pending |= mask;
            }
            ++end;
        } while (end < union_roots.size() &&
            wire.roots[union_roots[end]].facet_id == record.facet_id);
        out_frontier.emplace_back(record);
        first = end;
    }
    return true;
}

} // namespace

GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_prewarm(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    uint32_t root_count,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report,
    uint64_t phase0_owner_resident_bytes)
{
    if (!options.page_native_fast_path)
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::SourceNotReady, out_report);
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    if (!bind_owner(runtime)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::WrongThread,
                    out_report);
    }
    if (runtime.source_valid || root_count == 0u ||
        options.frontier_capacity == 0u ||
        options.cow_root_override_initial_capacity == 0u ||
        options.cow_root_override_initial_capacity > options.cow_root_override_max_capacity ||
        options.cow_override_page_initial_capacity == 0u ||
        options.cow_override_page_minimum_capacity == 0u ||
        options.cow_override_page_minimum_capacity >
            options.cow_override_page_initial_capacity ||
        options.cow_override_page_initial_capacity >
            options.cow_override_page_max_capacity) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }
    if (!paint_compute::available()) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::MissingOpenGl43,
                    out_report);
    }

    if (!latch_diagnostic_variant(runtime, options.diagnostic_variant)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }

    const auto evidence_layout = GpuPaintDispatchEvidenceLayout::PageDirtyBitmap;
    const uint32_t page_override_capacity =
        options.cow_override_page_initial_capacity;
    const uint32_t root_override_capacity =
        std::min(root_count, options.frontier_capacity);
    const uint64_t dispatch_evidence_word_capacity_64 =
        gpu_paint_persistent_hierarchy_page_dirty_bitmap_word_capacity(
            root_override_capacity, page_override_capacity);
    uint64_t cow_bytes = 0u;
    uint64_t one_evidence_bytes = 0u;
    if (root_override_capacity == 0u ||
        dispatch_evidence_word_capacity_64 > std::numeric_limits<uint32_t>::max() ||
        !cow_override_layout_bytes(root_count, root_override_capacity,
                                   page_override_capacity, cow_bytes) ||
        !working_evidence_bytes(
                       static_cast<uint32_t>(dispatch_evidence_word_capacity_64),
                       one_evidence_bytes)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report);
    }
    // Binding 13 owns the packed root/page dirty bitmap for this working set.
    const uint32_t dispatch_evidence_word_capacity =
        static_cast<uint32_t>(dispatch_evidence_word_capacity_64);
    populate_working_evidence_report(report,
        dispatch_evidence_word_capacity, evidence_layout);
    const uint64_t frontier_bytes =
        static_cast<uint64_t>(options.frontier_capacity) *
        sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
    const uint64_t history_head_bytes = options.use_history_index ?
        static_cast<uint64_t>(root_count) * sizeof(uint32_t) : 0u;
    uint64_t prewarm_bytes = 0u;
    const bool bytes_fit =
        checked_add_u64(cow_bytes +
            sizeof(GpuPaintPersistentHierarchyGpuHeader), prewarm_bytes) &&
        checked_add_u64(one_evidence_bytes, prewarm_bytes) &&
        checked_add_u64(cow_bytes +
            sizeof(GpuPaintPersistentHierarchyGpuHeader), prewarm_bytes) &&
        checked_add_u64(one_evidence_bytes, prewarm_bytes) &&
        checked_add_u64(frontier_bytes, prewarm_bytes) &&
        checked_add_u64(frontier_bytes, prewarm_bytes) &&
        checked_add_u64(control_storage_bytes(runtime.diagnostic_variant),
            prewarm_bytes) &&
        checked_add_u64(history_head_bytes, prewarm_bytes) &&
        checked_add_u64(completion_receipt_bytes(runtime.diagnostic_variant), prewarm_bytes);
    report.root_count = root_count;
    report.phase0_owner_resident_bytes = phase0_owner_resident_bytes;
    report.working_reserved_bytes = prewarm_bytes;
    // Warmup is optional, but its real allocations share the dispatch budget.
    // A rejected preferred shape is allocated lazily with startup rebalancing.
    if (!bytes_fit || !gpu_paint_persistent_hierarchy_admit_peak_residency(
            phase0_owner_resident_bytes, prewarm_bytes,
            options.total_residency_budget_bytes, report.total_residency_bytes)) {
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget;
        report.residency_budget_exceeded = true;
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report);
    }

    GLint64 max_block_bytes = 0;
    GLint max_texture_buffer_texels = 0;
    ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_block_bytes);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE,
                    &max_texture_buffer_texels);
    if (max_block_bytes <= 0 || max_texture_buffer_texels <= 0 ||
        cow_bytes > static_cast<uint64_t>(max_block_bytes) ||
        cow_bytes / sizeof(uint32_t) >
            static_cast<uint64_t>(max_texture_buffer_texels) ||
        dispatch_evidence_word_capacity_64 * sizeof(uint32_t) >
            static_cast<uint64_t>(max_block_bytes) ||
        frontier_bytes > static_cast<uint64_t>(max_block_bytes) ||
        history_head_bytes > static_cast<uint64_t>(max_block_bytes)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }

    auto discard_partial_prewarm = [&]() {
        release_work_set(runtime.ready);
        release_work_set(runtime.candidate);
        release_scratch_buffers(runtime);
    };
    GpuPaintPersistentHierarchyGlView allocation_shape;
    allocation_shape.root_count = root_count;
    allocation_shape.page_capacity = 1u;
    bool ready_created = false;
    bool candidate_created = false;
    if (!ensure_cow_set(runtime.ready, allocation_shape,
                        allocation_shape.page_capacity,
                        root_override_capacity, page_override_capacity,
                        ready_created) ||
        !ensure_cow_set(runtime.candidate, allocation_shape,
                        allocation_shape.page_capacity,
                        root_override_capacity, page_override_capacity,
                        candidate_created)) {
        const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
        discard_partial_prewarm();
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCreateFailed,
                    out_report, error);
    }
    (void)ready_created;
    (void)candidate_created;
    for (auto* set : {&runtime.ready, &runtime.candidate}) {
        if (!ensure_working_evidence_set(*set,
                dispatch_evidence_word_capacity, evidence_layout) ||
            !clear_u32_buffer(set->dispatch_evidence_ssbo,
                0u)) {
            const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
            discard_partial_prewarm();
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCreateFailed,
                        out_report, error);
        }
        set->dispatch_evidence_empty = true;
    }

    if (runtime.frontier_capacity != options.frontier_capacity ||
        runtime.frontier_a_ssbo == 0u || runtime.frontier_b_ssbo == 0u) {
        delete_buffer(runtime.frontier_a_ssbo);
        delete_buffer(runtime.frontier_b_ssbo);
        runtime.frontier_capacity = 0u;
        if (!create_buffer(runtime.frontier_a_ssbo,
                           static_cast<size_t>(frontier_bytes),
                           GL_DYNAMIC_DRAW) ||
            !create_buffer(runtime.frontier_b_ssbo,
                           static_cast<size_t>(frontier_bytes),
                           GL_DYNAMIC_DRAW)) {
            const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
            discard_partial_prewarm();
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCreateFailed,
                        out_report, error);
        }
        runtime.frontier_capacity = options.frontier_capacity;
    }
    if (!ensure_control_storage(runtime) || !ensure_completion_receipt(runtime)) {
        const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
        discard_partial_prewarm();
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCreateFailed,
                    out_report, error);
    }
    if (options.use_history_index &&
        (!ensure_scratch_buffer(runtime.history_facet_head_ssbo,
                                runtime.history_facet_head_capacity_bytes,
                                static_cast<size_t>(history_head_bytes)) ||
         !clear_u32_buffer(runtime.history_facet_head_ssbo,
                           kGpuPaintSparseInvalidSlot))) {
        const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
        discard_partial_prewarm();
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCreateFailed,
                    out_report, error);
    }
    if (options.use_history_index) {
        // The clear is queued during interface setup, before pointer-down. The
        // first dispatch can therefore publish only its newly touched heads.
        try {
            gpu_paint_assign_history_facet_indices(runtime.history_facet_head,
                runtime.history_facet_tail, root_count, kGpuPaintSparseInvalidSlot);
        } catch (const std::bad_alloc&) {
            discard_partial_prewarm();
            report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
        }
        runtime.history_active_facets.clear();
        runtime.history_facet_head_sparse_restore_required = false;
        runtime.history_cross_stroke_reset_facets.clear();
    }
    runtime.uploaded_segment_count = 0u;
    runtime.uploaded_root_count = 0u;
    runtime.history_uploaded_segment_count = 0u;
    runtime.history_uploaded_facet_count = options.use_history_index ?
        root_count : 0u;
    runtime.prepared_rebase_removed_segment_count = 0u;
    runtime.prepared_rebase_removed_root_count = 0u;
    runtime.pending_rebase_removed_segment_count = 0u;
    runtime.pending_rebase_removed_root_count = 0u;
    runtime.pending_rebase_segment_count = 0u;
    runtime.pending_rebase_history_node_count = 0u;
    runtime.pending_rebase_gpu_copy_bytes = 0u;
    runtime.append_rebase_relocation_in_flight = false;
    runtime.pending_rebase_scratch_before_bytes = 0u;
    runtime.pending_rebase_scratch_after_bytes = 0u;
    runtime.pending_rebase_scratch_reclaimed_bytes = 0u;
    runtime.history_rebase_head_facets.clear();
    runtime.cow_override_page_capacity_hint = page_override_capacity;
    runtime.cow_checkpoint_page_capacity_hint = 0u;
    runtime.cow_override_page_growth_floor = 0u;
    runtime.cow_override_page_max_capacity =
        options.cow_override_page_max_capacity;

    // Submit lazy driver allocation/clear work while the tool is becoming
    // ready. Command ordering is sufficient; pointer-down never waits here.
    ::Slic3r::GUI::paint_compute::Flush();

    report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
    report.history_head_preinitialized = options.use_history_index;
    report.root_count = root_count;
    report.cow_root_override_capacity = root_override_capacity;
    report.cow_override_page_capacity = page_override_capacity;
    report.cow_override_bytes = cow_bytes;
    populate_working_evidence_report(report, runtime.ready);
    report.working_reserved_bytes = prewarm_bytes;
    report.total_residency_bytes = phase0_owner_resident_bytes + prewarm_bytes;
    out_report = report;
    return report.status;
}

static GpuPaintPersistentHierarchyWorkingRuntimeStatus
begin_page_working_runtime(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyGlView& committed_source,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint64_t stroke_id,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report)
{
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    if (!bind_owner(runtime)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::WrongThread,
                    out_report);
    }
    if (!source_view_complete(committed_source) || mesh_revision == 0u ||
        domain_revision == 0u || stroke_id == 0u ||
        committed_source.working_revision != base_commit_revision) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::SourceNotReady,
                    out_report);
    }

    // Resource initialization may have prepared an empty pair before any
    // stroke/source was borrowed. Retain that exact storage; an already active
    // or stale source still takes the conservative full-release path.
    // A shared base belongs to exactly one borrowed Phase-0 source. Never let
    // its virtual page handles survive a source/allocator epoch transition.
    release_layered_state(runtime);
    if (runtime.source_valid) {
        release_work_set(runtime.ready);
        release_work_set(runtime.candidate);
        release_scratch_buffers(runtime);
        release_working_gpu_timer_queries(runtime);
        runtime.diagnostic_variant = GpuPaintWorkingDiagnosticVariant::None;
        runtime.diagnostic_variant_latched = false;
        runtime.diagnostic_program = 0u;
    }
    runtime.source = committed_source;
    runtime.source_valid = true;
    runtime.observation_incarnation = next_observation_incarnation();
    runtime.stroke_id = stroke_id;
    runtime.base_commit_revision = base_commit_revision;
    runtime.source_commit_revision = committed_source.working_revision;
    runtime.mesh_revision = mesh_revision;
    runtime.domain_revision = domain_revision;
    runtime.source_allocator_epoch = committed_source.allocator_epoch;
    runtime.source_header_ssbo = committed_source.header_ssbo;
    runtime.source_root_ssbo = committed_source.root_ssbo;
    runtime.source_child_block_ssbo = committed_source.child_block_ssbo;
    runtime.source_pool_slot_ssbo = committed_source.pool_slot_ssbo;
    runtime.latest_requested_update_serial = 0u;
    runtime.latest_requested_wire_hash = 0u;
    runtime.continuation_segment_batch_limit = 0u;
    runtime.continuation_height_root_limit = 0u;
    runtime.height_fast_drain_adaptive_batching = false;
    runtime.height_fast_drain_input_frozen = false;
    runtime.height_fast_drain_checkpoint_page_threshold = 0u;
    clear_brush_input_seal(runtime);
    clear_height_fast_drain_gpu_sample(runtime);
    runtime.continuation_pause_count = 0u;
    runtime.frontier_capacity_hint = 0u;
    runtime.frontier_capacity_grow_count = 0u;
    runtime.cow_root_override_capacity_hint = 0u;
    runtime.cow_root_override_max_capacity = 0u;
    runtime.cow_root_override_admitted_capacity = 0u;
    runtime.cow_root_override_growth_ceiling = 0u;
    runtime.cow_override_page_capacity_hint = 0u;
    runtime.cow_checkpoint_page_capacity_hint = 0u;
    runtime.cow_override_page_growth_floor = 0u;
    runtime.cow_override_page_max_capacity = 0u;
    runtime.cow_device_page_ceiling = 0u;
    runtime.cow_checkpoint_required = false;
    runtime.checkpoint_wire_compaction_required = false;
    runtime.checkpoint_admission_reason =
        GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
    runtime.cow_checkpoint_no_progress = false;
    runtime.cow_checkpoint_count = 0u;
    runtime.wire_base_segment_count = 0u;
    runtime.wire_compaction_count = 0u;
    runtime.scratch_exact_fit_count = 0u;
    runtime.scratch_compaction_reclaimed_bytes = 0u;
    report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
    report.root_count = committed_source.root_count;
    report.page_capacity = committed_source.page_capacity;
    populate_working_evidence_report(report, runtime.ready);
    out_report = report;
    return report.status;
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_begin_from_paged_store(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    std::shared_ptr<GpuPaintPagedStoreResidency> source,
    const GpuPaintPageSemanticIdentityV2& page_identity,
    const SurfacePaintSparseStructuralIdentity& compatibility_identity,
    bool compatibility_identity_available,
    uint64_t mesh_revision, uint64_t domain_revision,
    uint64_t base_commit_revision, uint64_t stroke_id,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    GLuint working_program,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report,
    uint64_t external_resident_bytes)
{
    if (!options.page_native_fast_path)
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::SourceNotReady, out_report);
    using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    report.previous_ready_preserved = runtime.ready.publication_verified;
    if (!bind_owner(runtime)) { out_report = report; return fail(Status::WrongThread, out_report); }
    const ScopedWorkingDispatchCallerState caller_gl_state;
    auto reject_seed = [&](Status status, const char* reason = "staging") {
        const auto cache = source ? source->page_cache_owner() : nullptr;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_paged_store_seed result=rejected reason=" << reason
                << " stroke_id=" << stroke_id << " base_revision=" << base_commit_revision
                << " source_status=" << (source ? int(source->status()) : -1)
                << " cache_present=" << bool(cache)
                << " cache_failed=" << (cache && cache->failed);
        });
        if (auto* layers = find_layered_state(runtime)) layers->pending_paged_source.reset();
        out_report = report;
        return fail(status, out_report);
    };
    if (!source || !page_identity.valid() || working_program == 0u ||
        mesh_revision == 0u || domain_revision == 0u || stroke_id == 0u ||
        options.total_residency_budget_bytes == 0u ||
        (!options.page_native_fast_path &&
         !compatibility_identity_available))
        return reject_seed(Status::SourceNotReady, "invalid_request");
    if (source->status() == GpuPaintPagedStoreResidencyStatus::Pending) {
        // A replacement receipt can arrive while an older private seed is
        // pending. Its metadata no longer belongs to this requested epoch.
        if (auto* layers = find_layered_state(runtime)) layers->pending_paged_source.reset();
        out_report = report; return out_report.status = Status::Pending;
    }
    const GpuPaintCanonicalPageBaseline source_page_baseline =
        source->page_baseline();
    if (source->status() != GpuPaintPagedStoreResidencyStatus::Ready ||
        !source_page_baseline.valid() ||
        source_page_baseline.revision != source->revision() ||
        source_page_baseline.revision.mesh_revision != mesh_revision ||
        source_page_baseline.revision.domain_revision != domain_revision ||
        source_page_baseline.revision.commit_revision != base_commit_revision ||
        source_page_baseline.semantic_identity != page_identity ||
        !source->matches(source->revision(), page_identity) ||
        (compatibility_identity_available &&
         (!source_page_baseline.compatibility_identity_available ||
          source_page_baseline.compatibility_identity != compatibility_identity ||
          !source->matches(source->revision(), compatibility_identity))))
        return reject_seed(Status::SourceNotReady, "source_identity");

    const uint64_t lineage_logical_hash =
        options.page_native_fast_path ? page_identity.visible_hash :
                                               compatibility_identity.visible_hash;
    const auto physical_source = source->base_view();
    const auto canonical_view = source->view();
    const auto committed_page_cache = source->page_cache_owner();
    if (!source_view_complete(physical_source) ||
        !canonical_view.resident || !canonical_view.cow_parent_page_cache ||
        committed_page_cache == nullptr ||
        canonical_view.cow_parent_page_cache != committed_page_cache.get() ||
        canonical_view.cow_parent_page_cache->archive != source_page_baseline.archive ||
        (canonical_view.logical_hash != page_identity.visible_hash &&
         (!compatibility_identity_available ||
          canonical_view.logical_hash != compatibility_identity.visible_hash)))
        return reject_seed(Status::SourceNotReady, "source_view");
    try {
        LayeredWorkingState& old_layers = layered_state(runtime);
        if (old_layers.pending_paged_source &&
            (old_layers.pending_paged_source->source != source ||
             old_layers.pending_paged_source->page_identity != page_identity ||
             old_layers.pending_paged_source->compatibility_identity_available !=
                 compatibility_identity_available ||
             old_layers.pending_paged_source->page_semantic_lineage !=
                 options.page_native_fast_path ||
             (compatibility_identity_available &&
              old_layers.pending_paged_source->compatibility_identity != compatibility_identity) ||
             old_layers.pending_paged_source->mesh_revision != mesh_revision ||
             old_layers.pending_paged_source->domain_revision != domain_revision ||
             old_layers.pending_paged_source->base_commit_revision != base_commit_revision ||
             old_layers.pending_paged_source->stroke_id != stroke_id ||
             old_layers.pending_paged_source->staged->diagnostic_variant != options.diagnostic_variant ||
             old_layers.pending_paged_source->staged->diagnostic_program != working_program))
            old_layers.pending_paged_source.reset();
        if (!old_layers.pending_paged_source) {
            const auto& archive = canonical_view.cow_parent_page_cache->archive;
            const uint64_t parent_pages = std::max<uint64_t>(1u,
                uint64_t(archive->blocks.size()) * kGpuPaintArchivePagesPerBlock);
            const uint64_t base = uint64_t(physical_source.page_capacity) + parent_pages;
            const uint64_t root_bytes = uint64_t(physical_source.root_count) * sizeof(uint32_t);
            // The exact committed cache is retained by the residency owner;
            // rearm creates only an empty local COW epoch and never
            // uploads the model-sized root table again.
            const uint64_t seed_evidence_allocation = kMinimumBufferBytes;
            uint64_t destination = 0u;
            if (!checked_add_u64(root_bytes, destination) ||
                !checked_add_u64(100u, destination) ||
                !checked_add_u64(
                    2u * sizeof(GpuPaintPersistentHierarchyGpuHeader), destination) ||
                !checked_add_u64(2u * seed_evidence_allocation, destination))
                return reject_seed(Status::AdmissionRejected);
            uint64_t retained = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
            if ((runtime.source_valid && runtime.source.header_ssbo != physical_source.header_ssbo &&
                 !checked_add_u64(runtime.source.owner_resident_bytes, retained)) ||
                !checked_add_u64(physical_source.owner_resident_bytes, retained) ||
                !checked_add_u64(destination, retained) || base >= UINT32_MAX ||
                !gpu_paint_persistent_hierarchy_admit_peak_residency(external_resident_bytes, retained,
                    options.total_residency_budget_bytes, report.total_residency_bytes))
                return reject_seed(Status::AdmissionRejected);
            auto pending = std::make_unique<PagedStoreBeginState>();
            pending->source = std::move(source);
            pending->page_identity = page_identity;
            pending->compatibility_identity = compatibility_identity;
            pending->page_semantic_lineage = options.page_native_fast_path;
            pending->compatibility_identity_available = compatibility_identity_available;
            pending->mesh_revision = mesh_revision; pending->domain_revision = domain_revision;
            pending->base_commit_revision = base_commit_revision; pending->stroke_id = stroke_id;
            pending->retained_and_new_bytes = retained;
            pending->staged = std::make_unique<GpuPaintPersistentHierarchyWorkingRuntime>();
            auto& staged = *pending->staged;
            GpuPaintPersistentHierarchyWorkingRuntimeReport staged_report;
            if (begin_page_working_runtime(staged, physical_source, mesh_revision,
                    domain_revision, base_commit_revision, stroke_id, staged_report) != Status::Success)
                return reject_seed(Status::SourceNotReady);
            // Pair the borrowed linked program with the private storage layout
            // before issuing seed writes; the old READY owner remains intact.
            if (!diagnostic_program_matches(staged, options.diagnostic_variant, working_program))
                return reject_seed(Status::InvalidArgument);
            LayeredWorkingState& prepared = layered_state(staged);
            prepared.paged_source_owner = pending->source;
            prepared.height_private_replay_worker = old_layers.height_private_replay_worker;
            prepared.source_external_resident_bytes = external_resident_bytes;
            prepared.page_cache = committed_page_cache;
            prepared.page_cache_borrowed = true;
            bool created = false;
            if (!ensure_cow_set(staged.ready, physical_source, uint32_t(base), 1u, 1u, created) ||
                !ensure_working_evidence_set(staged.ready, 1u,
                    GpuPaintDispatchEvidenceLayout::PageDirtyBitmap))
                return reject_seed(Status::BufferCreateFailed);
            auto& header = pending->ready_header;
            header.root_count = physical_source.root_count;
            header.page_capacity = uint32_t(base + 1u);
            split_u64(physical_source.allocator_epoch, header.allocator_epoch_lo, header.allocator_epoch_hi);
            split_u64(lineage_logical_hash, header.logical_hash_lo, header.logical_hash_hi);
            split_u64(canonical_view.wire_hash, header.wire_hash_lo, header.wire_hash_hi);
            header.free_base = uint32_t(base); header.free_count = 1u;
            header.publication_state = uint32_t(GpuPaintPersistentHierarchyPublicationState::Ready);
            if (!upload_buffer(staged.ready.hierarchy.header_ssbo, &header, sizeof(header)) ||
                !clear_u32_buffer(staged.ready.dispatch_evidence_ssbo,
                    0u))
                return reject_seed(Status::ScratchUploadFailed);
            auto& parent = prepared.shared_base;
            parent = staged.ready;
            parent.hierarchy.header_ssbo = 0u;
            parent.dispatch_evidence_ssbo = 0u;
            parent.dispatch_evidence_word_capacity = 0u;
            parent.cow_override_ssbo = prepared.page_cache->buffer;
            parent.cow_override_tbo = prepared.page_cache->texture;
            parent.cow_override_bytes = prepared.page_cache->resident_bytes;
            parent.cow_directory_empty = false;
            parent.cow_root_override_capacity = prepared.page_cache->root_capacity;
            parent.cow_root_override_count = static_cast<uint32_t>(archive->roots.size());
            parent.cow_override_page_capacity = parent.cow_override_page_count = uint32_t(parent_pages);
            parent.hierarchy.page_capacity = uint32_t(base);
            // physical_source.owner_resident_bytes already retains this cache;
            // the working parent owns only its private scalar header.
            parent.hierarchy.resident_bytes = sizeof(header);
            auto& parent_header = pending->parent_header;
            parent_header = header;
            parent_header.page_capacity = uint32_t(base);
            parent_header.free_count = 0u;
            parent_header.allocation_count = uint32_t(parent_pages);
            parent_header.reserved2 = parent.cow_root_override_count;
            if (!create_buffer(parent.hierarchy.header_ssbo, sizeof(parent_header), GL_DYNAMIC_COPY) ||
                !ensure_working_evidence_set(parent, 1u,
                    GpuPaintDispatchEvidenceLayout::PageDirtyBitmap) ||
                !upload_buffer(parent.hierarchy.header_ssbo, &parent_header, sizeof(parent_header)) ||
                !clear_u32_buffer(parent.dispatch_evidence_ssbo,
                    0u))
                return reject_seed(Status::BufferCreateFailed);
            for (auto* set : {&staged.ready, &parent}) {
                set->hierarchy.logical_hash = lineage_logical_hash;
                set->hierarchy.wire_hash = canonical_view.wire_hash;
                set->hierarchy.working_revision = set->update_serial = 0u;
                set->hierarchy.publication_dispatched = true;
                set->hierarchy.publication_verified = false;
                set->publication_verified = false;
                set->applied_segment_count = set->requested_segment_count = 0u;
                set->continuation_pending = set->dispatch_pending = false;
            }
            parent.hierarchy.allocation_count = uint32_t(parent_pages);
            prepared.shared_base_valid = prepared.ready_uses_shared_base = true;
            prepared.shared_base_is_committed_baseline = true;
            prepared.generation = prepared.ready_generation = 1u;
            prepared.ready_base_page_capacity = uint32_t(base);
            prepared.promoted_commit_valid = true;
            prepared.promoted_ready_is_baseline = false;
            prepared.promoted_commit_revision = base_commit_revision;
            prepared.promoted_logical_hash = lineage_logical_hash;
            prepared.promoted_page_semantic_valid = pending->page_semantic_lineage;
            prepared.promoted_page_semantic_identity = page_identity;
            if (compatibility_identity_available) {
                prepared.promoted_structural_identity = compatibility_identity;
                // Optional compatibility metadata remains available to legacy
                // consumers, but Page semantic identity is the rearm proof.
                prepared.committed_canonical_rebase.prepared = true;
                prepared.committed_canonical_rebase.expected_update_serial = 0u;
                prepared.committed_canonical_rebase.expected_base_page_capacity =
                    uint32_t(base);
                prepared.committed_canonical_rebase.source_identity =
                    compatibility_identity;
                prepared.committed_canonical_rebase.target_identity =
                    compatibility_identity;
            }
            staged.cow_override_page_capacity_hint = options.cow_override_page_initial_capacity;
            staged.cow_override_page_max_capacity = options.cow_override_page_max_capacity;
            ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
            pending->fence = ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
            if (!pending->fence || ::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR)
                return reject_seed(Status::FenceFailed);
            ::Slic3r::GUI::paint_compute::Flush();
            clear_dispatch_bindings();
            old_layers.pending_paged_source = std::move(pending);
            report.status = Status::Pending;
            report.root_count = physical_source.root_count;
            report.page_capacity = uint32_t(base + 1u);
            populate_working_evidence_report(report, staged.ready);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_paged_store_seed result=metadata_pending"
                    << " stroke_id=" << stroke_id << " base_commit_revision=" << base_commit_revision
                    << " root_count=" << report.root_count << " archive_blocks=" << archive->blocks.size()
                    << " peak_residency_bytes=" << report.total_residency_bytes
                    << " budget_bytes=" << options.total_residency_budget_bytes
                    << " page_semantic_lineage="
                    << (options.page_native_fast_path ? 1 : 0)
                    << " working_cache_predicted_bytes=0"
                    << " committed_display_cache_bytes="
                    << canonical_view.cow_parent_page_cache->resident_bytes
                    << " committed_cache_shared=1"
                    << " full_image_upload=0 canonical_seed_payload_bytes=0";
            });
            out_report = report; return report.status;
        }
        auto& prepared = *old_layers.pending_paged_source;
        populate_working_evidence_report(report, prepared.staged->ready);
        if (!gpu_paint_persistent_hierarchy_admit_peak_residency(external_resident_bytes,
                prepared.retained_and_new_bytes, options.total_residency_budget_bytes,
                report.total_residency_bytes))
            return reject_seed(Status::AdmissionRejected);
        const GLenum waited = ::Slic3r::GUI::paint_compute::ClientWaitSync(prepared.fence, 0u, 0u);
        if (waited == GL_TIMEOUT_EXPIRED) { out_report = report; return out_report.status = Status::Pending; }
        if (waited != GL_ALREADY_SIGNALED && waited != GL_CONDITION_SATISFIED)
            return reject_seed(Status::FenceFailed);
        auto& staged = *prepared.staged;
        auto& next_layers = layered_state(staged);
        GpuPaintPersistentHierarchyGpuHeader ready_header, parent_header;
        if (!read_buffer(staged.ready.hierarchy.header_ssbo, sizeof(ready_header), &ready_header) ||
            !read_buffer(next_layers.shared_base.hierarchy.header_ssbo, sizeof(parent_header), &parent_header) ||
            std::memcmp(&ready_header, &prepared.ready_header, sizeof(ready_header)) != 0 ||
            std::memcmp(&parent_header, &prepared.parent_header, sizeof(parent_header)) != 0)
            return reject_seed(Status::HeaderReadbackFailed);
        staged.ready.publication_verified = staged.ready.hierarchy.publication_verified = true;
        next_layers.shared_base.publication_verified = next_layers.shared_base.hierarchy.publication_verified = true;
        if (!shared_base_is_current_committed_baseline(staged, next_layers) ||
            !ready_page_layout_is_valid(staged, &next_layers))
            return reject_seed(Status::PublicationRejected);
        // Both map entries and all GL resources exist before this
        // boundary. Swap only noexcept owners; destruction retires the previous
        // runtime after the new canonical baseline is fully installed.
        static_assert(std::is_nothrow_swappable_v<GpuPaintPersistentHierarchyWorkingRuntime>);
        static_assert(std::is_nothrow_swappable_v<LayeredWorkingState>);
        auto accepted = std::move(old_layers.pending_paged_source);
        std::swap(runtime, *accepted->staged);
        std::swap(old_layers, next_layers);
        report.status = Status::Success;
        report.root_count = runtime.source.root_count;
        report.page_capacity = runtime.ready.hierarchy.page_capacity;
        populate_working_evidence_report(report, runtime.ready);
        // The publication boundary has passed; optional diagnostics cannot
        // turn an installed canonical baseline into a rejected transaction.
        try {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_paged_store_seed result=ready"
                    << " stroke_id=" << stroke_id << " base_commit_revision=" << base_commit_revision
                    << " page_visible_hash=" << page_identity.visible_hash
                    << " page_structure_hash=" << page_identity.structure_hash
                    << " page_logical_node_count="
                    << page_identity.logical_node_count
                    << " page_semantic_lineage="
                    << (options.page_native_fast_path ? 1 : 0)
                    << " compatibility_identity_available="
                    << (compatibility_identity_available ? 1 : 0)
                    << " old_ready_retired_after_swap=1 full_image_upload=0 source_owner_retained=1";
            });
        } catch (...) {}
        out_report = report; return report.status;
    } catch (...) {
        return reject_seed(Status::AdmissionRejected);
    }
}

std::shared_ptr<GpuPaintPagedStoreResidency>
gpu_paint_persistent_hierarchy_working_source_residency(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    const auto* layers = find_layered_state(runtime);
    return layers ? layers->paged_source_owner : nullptr;
}

bool gpu_paint_persistent_hierarchy_working_cancel_paged_store_begin(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    if (!bind_owner(runtime)) return false;
    if (auto* layers = find_layered_state(runtime)) layers->pending_paged_source.reset();
    return true;
}

namespace {
// Fixed CPU evidence for the complete current sealed suffix, never wire owners.
GpuPaintArchiveSealedBrushBounds capture_sealed_brush_layout_bounds(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const LayeredWorkingState& layers, const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint64_t update, uint64_t complete_wire_hash,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options) noexcept
{
    GpuPaintArchiveSealedBrushBounds bounds;
    constexpr uint32_t max_segments = 4096u, max_references = 32768u;
    if (!options.page_native_fast_path || options.page_native_height_fast_path ||
        !options.archive_page_checkpoints || options.archive_checkpoint_pages == 0u ||
        !options.use_history_index || !options.use_incremental_history_index ||
        layers.archive_prefetch || layers.height_replay_job ||
        !brush_wire_matches_seal(runtime, wire, complete_wire_hash) ||
        update != runtime.brush_frozen_update_serial ||
        runtime.ready.wire_base_segment_count != runtime.brush_frozen_wire_base_segment_count ||
        runtime.source.root_count == 0u ||
        runtime.source.root_count > GpuPaintArchiveSealedBrushBounds::max_source_facets ||
        wire.segments.size() > max_segments ||
        runtime.ready.applied_segment_count >= wire.segments.size()) return bounds;
    bounds.source_root_count = runtime.source.root_count;
    uint32_t references = 0u;
    for (size_t index = runtime.ready.applied_segment_count; index < wire.segments.size(); ++index) {
        const auto& descriptor = wire.segments[index];
        if (descriptor.operation != uint32_t(GpuPaintWorkingOperation::Brush) ||
            descriptor.root_count == 0u || descriptor.root_count > max_references - references) return {};
        std::array<uint64_t, 16> seen{};
        uint32_t unit_roots = 0u;
        if (!visit_working_facet_roots(wire, descriptor, [&](uint32_t root, uint32_t span) {
                const uint32_t facet = wire.roots[root].facet_id;
                if (span != 1u || facet >= bounds.source_root_count) return false;
                const uint64_t bit = uint64_t{1} << (facet % 64u);
                if (seen[facet / 64u] & bit) return false;
                seen[facet / 64u] |= bit;
                bounds.facet_bits[facet / 64u] |= bit;
                ++unit_roots; ++references;
                return true;
            })) return {};
        bounds.maximum_unit_roots = std::max(bounds.maximum_unit_roots, unit_roots);
        ++bounds.unit_count;
    }
    bounds.complete = true;
    return bounds;
}

#include "WorkingArchiveCheckpoint.ipp"
}

// Opt-in bounded telemetry only. These facet sets are NOT physical admission,
// old-history/private-replay coverage, or permission to release any pin/owner.
static void trace_layout_proof_checkpoint_units(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const LayeredWorkingState& layers,
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint64_t update_serial, uint64_t complete_wire_hash)
    noexcept
{
    try {
        static const bool enabled = [] {
            const char* value = std::getenv("CREALITY_GPU_PAINT_LAYOUT_PROOF_TRACE");
            return value && std::strcmp(value, "1") == 0;
        }();
        if (!enabled || !PaintProfiling::enabled() || wire.segments.empty() ||
            wire.segments.front().operation != uint32_t(GpuPaintWorkingOperation::Brush)) return;
        constexpr uint32_t max_facets = 1024u, max_segments = 4096u, max_facet_refs = 32768u;
        const uint64_t observation = PaintProfiling::sequence_id(); // Diagnostic namespace only.
        const auto* cache = layers.page_cache.get();
        const auto* archive = cache ? cache->archive.get() : nullptr;
        const uint32_t original_current_capacity = archive ?
            static_cast<uint32_t>(std::min<size_t>(kGpuPaintArchiveWorkingCacheBlocks,
                archive->blocks.size())) : 0u;
        const bool exact_max_histogram = archive && !archive->root_block_reference_histogram.empty() &&
            archive->max_root_block_references < archive->root_block_reference_histogram.size() &&
            archive->root_block_reference_histogram[archive->max_root_block_references] != 0u;
        const bool original_current_reserve_known = archive &&
            (archive->blocks.size() <= original_current_capacity || exact_max_histogram);
        const uint32_t original_current_reserve = archive &&
            archive->blocks.size() > original_current_capacity ? archive->max_root_block_references : 0u;
        const auto context = [&](auto& log) {
            log << " phase=gpu_paint_layout_unit_trace schema=1 observation_only=1"
                << " observation_id=" << observation
                << " sampling=sealed_brush_checkpoint_request"
                << " runtime_id=" << reinterpret_cast<uintptr_t>(&runtime)
                << " runtime_incarnation=" << runtime.observation_incarnation
                << " stroke_id=" << runtime.stroke_id
                << " checkpoint=" << uint64_t(runtime.cow_checkpoint_count) + 1u;
        };
        const auto unavailable = [&](const char* reason) {
            PaintProfiling::log_info([&](auto& log) {
                context(log);
                log << " result=unavailable reason=" << reason
                    << " source_facets=" << runtime.source.root_count
                    << " wire_segments=" << wire.segments.size()
                    << " physical_admission_proof=0 history_unit_coverage=unavailable"
                    << " private_replay_unit_coverage=unavailable";
            });
        };
        if (!source_tuple_matches(runtime) || update_serial != runtime.brush_frozen_update_serial ||
            !brush_wire_matches_seal(runtime, wire, complete_wire_hash) ||
            runtime.ready.applied_segment_count > wire.segments.size()) {
            unavailable("seal_or_source_unqualified"); return;
        }
        if (runtime.source.root_count == 0u || runtime.source.root_count > max_facets ||
            wire.segments.size() > max_segments) {
            unavailable("bounded_scope"); return;
        }
        const uint32_t first = runtime.ready.applied_segment_count;
        const uint32_t end = static_cast<uint32_t>(wire.segments.size());
        uint32_t facet_refs = 0u;
        uint64_t payload_hash = 14695981039346656037ull;
        const auto hash_word = [&](uint32_t word) {
            for (uint32_t shift = 0u; shift != 32u; shift += 8u) {
                payload_hash ^= uint8_t(word >> shift); payload_hash *= 1099511628211ull;
            }
        };
        // Validate the COMPLETE current immutable suffix before any unit row.
        // Stack-only scratch cannot consume paint ledger quota or own Page data.
        for (uint32_t index = first; index < end; ++index) {
            const auto& descriptor = wire.segments[index];
            if (descriptor.operation != uint32_t(GpuPaintWorkingOperation::Brush) ||
                descriptor.root_count == 0u || descriptor.root_count > max_facet_refs - facet_refs) {
                unavailable("descriptor_or_reference_bound"); return;
            }
            std::array<uint64_t, max_facets / 64u> seen{};
            hash_word(index); hash_word(descriptor.root_offset); hash_word(descriptor.root_count);
            if (!visit_working_facet_roots(wire, descriptor, [&](uint32_t root, uint32_t span) {
                    const uint32_t facet = wire.roots[root].facet_id;
                    if (span != 1u || facet >= runtime.source.root_count) return false;
                    auto& word = seen[facet / 64u];
                    const uint64_t bit = uint64_t{1} << (facet % 64u);
                    if (word & bit) return false;
                    word |= bit; hash_word(facet); ++facet_refs;
                    return true;
                })) {
                unavailable("descriptor_facet_set_unqualified"); return;
            }
        }
        PaintProfiling::log_info([&](auto& log) {
            context(log);
            log << " result=begin operation=brush"
                << " coverage_scope=current_immutable_suffix_only"
                << " facet_order=wire_descriptor_order dependency_basis=wire_facet_ids_only"
                << " source_model_identity=unavailable source_binding=runtime_source_tuple"
                << " mesh_revision=" << runtime.mesh_revision << " domain_revision=" << runtime.domain_revision
                << " base_commit_revision=" << runtime.base_commit_revision
                << " source_commit_revision=" << runtime.source_commit_revision
                << " source_allocator_epoch=" << runtime.source_allocator_epoch
                << " source_header=" << runtime.source.header_ssbo
                << " source_root_buffer=" << runtime.source.root_ssbo
                << " source_child_buffer=" << runtime.source.child_block_ssbo
                << " source_pool_buffer=" << runtime.source.pool_slot_ssbo
                << " source_facets=" << runtime.source.root_count
                << " wire_hash=" << complete_wire_hash << " wire_base=" << runtime.wire_base_segment_count
                << " update_serial=" << update_serial << " target_state=" << wire.target_state
                << " sealed_segment_count=" << runtime.brush_frozen_segment_count
                << " source_ready_update=" << runtime.ready.update_serial
                << " source_ready_wire_base=" << runtime.ready.wire_base_segment_count
                << " source_ready_prefix_hash=" << runtime.ready.applied_wire_prefix_hash
                << " suffix_begin=" << first << " suffix_end=" << end
                << " expected_units=" << end - first << " expected_facet_refs=" << facet_refs
                << " facet_payload_hash=" << payload_hash
                << " facet_hash_policy=fnv1a_u32_le_v1"
                << " cache_id=" << reinterpret_cast<uintptr_t>(cache)
                << " current_archive_id=" << reinterpret_cast<uintptr_t>(archive)
                << " current_archive_revision=" << (archive ? archive->revision : 0u)
                << " current_archive_present=" << (archive ? 1 : 0)
                << " current_archive_blocks=" << (archive ? archive->blocks.size() : 0u)
                << " cache_generation=" << layers.generation << " ready_generation=" << layers.ready_generation
                << " actual_cache_capacity_blocks=" << (cache ? cache->cached_block_capacity : 0u)
                << " actual_cache_draw_reserve_blocks=" << (cache ? cache->draw_reserve_blocks : 0u)
                << " actual_cache_pin_limit_blocks=" << (cache ? cache->pin_limit_blocks() : 0u)
                << " actual_cache_pinned_count=" << (cache ? cache->pinned_block_count() : 0u)
                << " original_fixed_capacity_blocks=" << kGpuPaintArchiveWorkingCacheBlocks
                << " original_current_archive_capacity_blocks=" << original_current_capacity
                << " original_current_archive_draw_reserve_blocks=";
            if (original_current_reserve_known) log << original_current_reserve; else log << "unknown";
            log << " original_current_reserve_basis="
                << (original_current_reserve_known ? "full_residency_or_qualified_max_histogram" : "unavailable")
                << " original_candidate_capacity_blocks=unknown original_candidate_draw_reserve_blocks=unknown"
                << " candidate_physical_identity=unavailable expected_prepare_previous=unknown"
                << " old_pin_set=not_emitted new_cache_pin_state=not_observed"
                << " ready_dispatch_pending=" << runtime.ready.dispatch_pending
                << " candidate_dispatch_pending=" << runtime.candidate.dispatch_pending
                << " ready_work_pending=" << runtime.ready.work_continuation_pending
                << " candidate_work_pending=" << runtime.candidate.work_continuation_pending
                << " ready_cow_roots=" << runtime.ready.cow_root_override_count
                << " ready_cow_pages=" << runtime.ready.cow_override_page_count
                << " candidate_cow_roots=" << runtime.candidate.cow_root_override_count
                << " candidate_cow_pages=" << runtime.candidate.cow_override_page_count
                << " history_unit_coverage=unavailable private_replay_unit_coverage=unavailable"
                << " physical_admission_proof=0 safe_unpin_blocks=unknown";
        });
        for (uint32_t index = first; index < end; ++index) {
            const auto& descriptor = wire.segments[index];
            std::array<uint32_t, max_facets> facets{};
            uint32_t count = 0u;
            if (!visit_working_facet_roots(wire, descriptor, [&](uint32_t root, uint32_t span) {
                    if (span != 1u || count >= max_facets) return false;
                    facets[count++] = wire.roots[root].facet_id; return true;
                })) {
                unavailable("suffix_changed_or_invalid"); return;
            }
            PaintProfiling::log_info([&](auto& log) {
                context(log);
                log << " result=unit descriptor_index=" << index
                    << " root_offset=" << descriptor.root_offset << " root_count=" << descriptor.root_count
                    << " facet_count=" << count << " facet_ids=";
                for (uint32_t n = 0u; n < count; ++n) { if (n) log << ','; log << facets[n]; }
            });
        }
        PaintProfiling::log_info([&](auto& log) {
            context(log);
            log << " result=end suffix_begin=" << first << " suffix_end=" << end
                << " expected_units=" << end - first << " expected_facet_refs=" << facet_refs
                << " facet_payload_hash=" << payload_hash
                << " facet_hash_policy=fnv1a_u32_le_v1"
                << " traversal_complete=1 physical_admission_proof=0"
                << " history_unit_coverage=unavailable private_replay_unit_coverage=unavailable";
        });
        // Offline consumers still require begin + every indexed unit + end;
        // swallowed log/I/O failures must produce incomplete evidence, never proof.
    } catch (...) {} // Telemetry failure cannot alter checkpoint execution.
}

// Page checkpoints archive verified roots/pages and retire the mutable window.
static GpuPaintPersistentHierarchyWorkingRuntimeStatus dispatch_cow_checkpoint(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    GLuint working_program,
    uint64_t update_serial,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report, uint64_t complete_wire_hash)
{
    if (!options.page_native_fast_path)
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::SourceNotReady,
                    out_report);
    return start_archive_checkpoint(runtime, wire, working_program, update_serial,
                                    options, out_report, complete_wire_hash);
}

bool gpu_paint_persistent_hierarchy_defer_archive_wire_compaction(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    auto* layers = find_layered_state(runtime);
    if (!runtime.height_fast_drain_input_frozen || !layers || !layers->archive_prefetch)
        return false;
    auto& prefix = *layers->archive_prefetch;
    if (!gpu_paint_archive_join_may_defer_compaction(runtime.checkpoint_admission_reason,
            runtime.ready.checkpoint_admission_reason, runtime.checkpoint_wire_compaction_required)) {
        if (!prefix.wire_compaction_bypass_logged) {
            prefix.wire_compaction_bypass_logged = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_archive_wire_compaction result=pressure_or_rebase_allowed"
                    << " stroke_id=" << runtime.stroke_id
                    << " checkpoint_reason=" << gpu_paint_persistent_hierarchy_working_admission_reason_name(runtime.checkpoint_admission_reason)
                    << " ready_reason=" << gpu_paint_persistent_hierarchy_working_admission_reason_name(runtime.ready.checkpoint_admission_reason)
                    << " required_rebase=" << runtime.checkpoint_wire_compaction_required;
            });
        }
        return false;
    }
    if (!runtime.ready.publication_verified || runtime.ready.dispatch_pending) return false;
    if (prefix.failed || prefix.captured_pages == 0u ||
        prefix.owner_buffer != runtime.ready.cow_override_ssbo ||
        prefix.base != (layers->ready_uses_shared_base ?
            layers->ready_base_page_capacity : runtime.source.page_capacity) ||
        prefix.wire_base != runtime.ready.wire_base_segment_count ||
        prefix.captured_roots > runtime.ready.cow_root_override_count ||
        prefix.captured_pages > runtime.ready.cow_override_page_count)
        return false;
    if (!prefix.wire_compaction_deferred_logged) {
        prefix.wire_compaction_deferred_logged = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_archive_wire_compaction result=deferred"
                << " stroke_id=" << runtime.stroke_id
                << " wire_base=" << prefix.wire_base
                << " captured_pages=" << prefix.captured_pages
                << " checkpoint_reason=" << gpu_paint_persistent_hierarchy_working_admission_reason_name(runtime.checkpoint_admission_reason)
                << " prefix_readback_pending=" << (prefix.readback != 0u)
                << " prefix_cpu_pending=" << prefix.prepared.valid()
                << " policy=join_before_threshold_rebase_v1 pressure_fallback=1";
        });
    }
    return true;
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& old_wire,
    const GpuPaintPersistentHierarchyWorkingWire& compacted_wire,
    uint32_t removed_segment_count,
    uint32_t removed_root_count,
    uint64_t latest_update_serial,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report)
{
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    populate_wire_compaction_report(runtime, report);
    report.update_serial = latest_update_serial;
    report.previous_ready_preserved = runtime.ready.publication_verified;
    report.wire_compaction_removed_segment_count = removed_segment_count;
    report.wire_compaction_removed_root_count = removed_root_count;
    if (!bind_owner(runtime)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::WrongThread,
                    out_report);
    }
    LayeredWorkingState* layers = find_layered_state(runtime);
    if ((layers != nullptr && (layers->archive_checkpoint || layers->height_replay_job)) ||
        runtime.candidate.work_continuation_pending) {
        const auto& observed_set = runtime.candidate.work_continuation_pending ? runtime.candidate : runtime.ready;
        populate_working_evidence_report(report, observed_set);
        out_report = report;
        return out_report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Busy;
    }
    if (!source_tuple_matches(runtime) || latest_update_serial == 0u ||
        latest_update_serial != runtime.latest_requested_update_serial ||
        runtime.candidate.dispatch_pending ||
        !runtime.ready.publication_verified ||
        !ready_page_layout_is_valid(runtime, find_layered_state(runtime)) ||
        runtime.ready.dispatch_pending || runtime.ready.update_serial == 0u ||
        runtime.ready.wire_base_segment_count !=
            runtime.wire_base_segment_count ||
        runtime.ready.applied_segment_count <= removed_segment_count ||
        !compacted_wire_is_exact_suffix(
            old_wire, compacted_wire, removed_segment_count,
            removed_root_count)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }

    uint64_t old_complete_hash = 0u;
    uint64_t compacted_complete_hash = 0u;
    uint64_t ready_prefix_hash = 0u;
    if (!(runtime.brush_input_frozen ?
            sealed_brush_wire_hash(runtime, old_wire, old_complete_hash) :
            runtime_wire_prefix_hash(
                old_wire, static_cast<uint32_t>(old_wire.segments.size()), old_complete_hash)) ||
        old_complete_hash != runtime.latest_requested_wire_hash ||
        (runtime.brush_input_frozen && !brush_wire_matches_seal(runtime, old_wire, old_complete_hash)) ||
        !runtime_wire_prefix_hash(
            old_wire, runtime.ready.applied_segment_count,
            ready_prefix_hash) ||
        ready_prefix_hash != runtime.ready.applied_wire_prefix_hash ||
        !runtime_wire_prefix_hash(
            compacted_wire,
            static_cast<uint32_t>(compacted_wire.segments.size()),
            compacted_complete_hash)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }

    const uint64_t new_base_segment_count =
        runtime.wire_base_segment_count + removed_segment_count;
    if (new_base_segment_count < runtime.wire_base_segment_count) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report);
    }
    HeightAcceptedJournalTransaction journal_transaction;
    const bool carry_height_journal = layers != nullptr && layers->height_accepted_journal != nullptr;
    if (carry_height_journal) {
        try {
            // A newer append may have registered its key while the preceding receipt
            // was Busy. Capture it before this transaction retires caller history;
            // this journal publication alone never qualifies its multiplicity proof.
            if (!prepare_height_journal(runtime, *layers, old_wire, true, journal_transaction)) {
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::SourceStale, out_report);
            }
        } catch (const std::bad_alloc&) {
            report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
        }
    }
    const auto set_matches_old_wire = [&](const auto& set) {
        if (!set.publication_verified || set.dispatch_pending ||
            set.update_serial == 0u ||
            set.wire_base_segment_count != runtime.wire_base_segment_count ||
            set.applied_segment_count == 0u ||
            set.applied_segment_count > old_wire.segments.size())
            return false;
        uint64_t prefix_hash = 0u;
        return runtime_wire_prefix_hash(
                   old_wire, set.applied_segment_count, prefix_hash) &&
               prefix_hash == set.applied_wire_prefix_hash;
    };
    const auto rebase_set = [&](auto& set) {
        if (set.applied_segment_count <= removed_segment_count)
            return false;
        const uint32_t rebased_applied =
            set.applied_segment_count - removed_segment_count;
        uint64_t rebased_hash = 0u;
        if (!runtime_wire_prefix_hash(
                compacted_wire, rebased_applied, rebased_hash))
            return false;
        set.applied_segment_count = rebased_applied;
        set.requested_segment_count =
            set.requested_segment_count > removed_segment_count ?
                set.requested_segment_count - removed_segment_count :
                rebased_applied;
        set.slice_base_segment_count =
            set.slice_base_segment_count > removed_segment_count ?
                set.slice_base_segment_count - removed_segment_count : 0u;
        set.applied_wire_prefix_hash = rebased_hash;
        set.wire_base_segment_count = new_base_segment_count;
        set.hierarchy.wire_hash = rebased_hash;
        return true;
    };

    // READY and a same-stroke immutable parent use one wire coordinate
    // system. Prepare all metadata changes before relocating any GPU scratch;
    // rebasing only READY leaves the parent on the removed epoch and makes
    // the next suffix dispatch reject it as SourceStale.
    const bool rebase_shared_base = layers != nullptr && layers->shared_base_valid &&
        !shared_base_is_current_committed_baseline(runtime, *layers);
    if (rebase_shared_base && !set_matches_old_wire(layers->shared_base)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::SourceStale, out_report);
    }
    if (rebase_shared_base && layers->shared_base.applied_segment_count <= removed_segment_count) {
        // A later threshold compaction may overtake the parent's prefix. Seal
        // the newer READY first; never discard history still needed by that
        // immutable seed. The bridge retains the original wire on Paused.
        runtime.cow_checkpoint_required = true;
        runtime.checkpoint_admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget;
        report.continuation_pending = true;
        report.cow_checkpoint_requested = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_wire_compaction"
                << " stroke_id=" << runtime.stroke_id
                << " result=deferred_parent_checkpoint"
                << " parent_applied_segment_count=" << layers->shared_base.applied_segment_count
                << " ready_applied_segment_count=" << runtime.ready.applied_segment_count
                << " removed_segment_count=" << removed_segment_count;
        });
        out_report = report;
        return out_report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
    }
    auto rebased_ready = runtime.ready;
    auto rebased_candidate = runtime.candidate;
    auto rebased_parent = rebase_shared_base ? layers->shared_base :
        GpuPaintPersistentHierarchyWorkingGlSet{};
    const bool candidate_can_rebase = set_matches_old_wire(runtime.candidate) &&
        runtime.candidate.applied_segment_count > removed_segment_count;
    if (!rebase_set(rebased_ready) ||
        (rebase_shared_base && !rebase_set(rebased_parent)) ||
        (candidate_can_rebase && !rebase_set(rebased_candidate))) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
    }

    if (runtime.prepared_rebase_removed_segment_count == 0u &&
        runtime.prepared_rebase_removed_root_count == 0u) {
        const auto append_rebase_status = prepare_append_arena_rebase(
            runtime, old_wire, removed_segment_count, removed_root_count,
            latest_update_serial, report);
        if (append_rebase_status !=
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success) {
            out_report = report;
            return fail(append_rebase_status, out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
    } else if (runtime.prepared_rebase_removed_segment_count !=
                   removed_segment_count ||
               runtime.prepared_rebase_removed_root_count !=
                   removed_root_count) {
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
            out_report);
    }
    report.wire_rebase_gpu_copy_bytes =
        runtime.pending_rebase_gpu_copy_bytes;
    report.history_rebase_head_patch_count = static_cast<uint32_t>(
        runtime.history_rebase_head_facets.size());
    runtime.ready = rebased_ready;
    if (rebase_shared_base)
        layers->shared_base = rebased_parent;
    if (candidate_can_rebase) {
        runtime.candidate = rebased_candidate;
    } else {
        // The inactive set predates the new materialized base. It may retain no
        // semantic identity because replaying the compacted suffix from it would
        // omit the removed prefix. The next dispatch clones exact READY instead.
        release_work_set(runtime.candidate);
    }

    runtime.prepared_rebase_removed_segment_count = 0u;
    runtime.prepared_rebase_removed_root_count = 0u;
    // Exact suffixes retain original multiplicity, including occurrences no longer in the wire.
    if (layers != nullptr && !layers->height_facet_multiplicity.empty() &&
        layers->height_roots_independent_update_serial == latest_update_serial &&
        layers->height_roots_independent_wire_hash == old_complete_hash &&
        layers->height_proof_wire_base == runtime.wire_base_segment_count &&
        layers->height_proof_segment_count == old_wire.segments.size()) {
        layers->height_roots_independent_wire_hash = compacted_complete_hash;
        layers->height_proof_wire_base = new_base_segment_count;
        layers->height_proof_segment_count = uint32_t(compacted_wire.segments.size());
    }
    if (carry_height_journal) {
        publish_height_journal(runtime, *layers, old_wire, old_complete_hash, std::move(journal_transaction));
        auto& journal = *layers->height_accepted_journal;
        journal.wire_hash = compacted_complete_hash;
        journal.wire_base = new_base_segment_count;
        journal.wire_root_base += removed_root_count;
        journal.retained_segment_count = uint32_t(compacted_wire.segments.size());
        journal.retained_root_count = uint32_t(compacted_wire.roots.size());
    }
    runtime.latest_requested_wire_hash = compacted_complete_hash;
    runtime.wire_base_segment_count = new_base_segment_count;
    if (runtime.brush_input_frozen) {
        // The exact-suffix transaction above preserves every accepted Brush
        // descriptor, either in the immutable prefix or this retained suffix.
        runtime.brush_frozen_wire_hash = compacted_complete_hash;
        runtime.brush_frozen_wire_base_segment_count = new_base_segment_count;
        runtime.brush_frozen_segment_count = static_cast<uint32_t>(compacted_wire.segments.size());
    }
    const bool streaming_checkpoint_materialized =
        gpu_paint_persistent_hierarchy_streaming_pressure_reason(
            runtime.ready.checkpoint_admission_reason);
    runtime.ready.checkpoint_admission_reason =
        GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
    if (streaming_checkpoint_materialized)
        runtime.cow_checkpoint_no_progress = false;
    // A newer wire may have requested another scratch checkpoint while the
    // preceding checkpoint was being polled. This exact prefix compaction has
    // already removed that pressure; cancel only the redundant scratch request.
    if (runtime.cow_checkpoint_required &&
        gpu_paint_persistent_hierarchy_streaming_pressure_reason(
            runtime.checkpoint_admission_reason)) {
        runtime.cow_checkpoint_required = false;
        runtime.cow_checkpoint_page_capacity_hint = 0u;
        runtime.checkpoint_admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
    }
    runtime.checkpoint_wire_compaction_required = false;
    // Slice reduction is backpressure for the pre-checkpoint allocation shape,
    // not a stroke-lifetime throttle. The compacted READY base has reclaimed
    // scratch/pages, so let the next dispatch probe the
    // configured quantum again; ordinary overflow handling will reduce it if
    // this new shape still cannot sustain the larger batch.
    runtime.continuation_segment_batch_limit = 0u;
    clear_height_fast_drain_gpu_sample(runtime);
    runtime.continuation_height_root_limit = 0u;
    ++runtime.wire_compaction_count;
    // prepare_append_arena_rebase() has already copied the live suffix into a
    // bounded epoch. Keep its upload cursors and CPU history index intact: the
    // next dispatch relocates only copied indices, applies sparse head patches,
    // and then appends new records without a full host upload.
    const uint64_t scratch_before =
        runtime.pending_rebase_scratch_before_bytes;
    const uint64_t scratch_after =
        runtime.pending_rebase_scratch_after_bytes;
    const uint64_t reclaimed_scratch =
        runtime.pending_rebase_scratch_reclaimed_bytes;
    runtime.scratch_compaction_reclaimed_bytes += reclaimed_scratch;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_persistent_hierarchy_scratch_compaction"
            << " stroke_id=" << runtime.stroke_id
            << " result=applied"
            << " update_serial=" << latest_update_serial
            << " removed_segment_count=" << removed_segment_count
            << " removed_root_count=" << removed_root_count
            << " retained_segment_count=" << compacted_wire.segments.size()
            << " retained_root_count=" << compacted_wire.roots.size()
            << " scratch_before_bytes=" << scratch_before
            << " scratch_after_bytes=" << scratch_after
            << " scratch_reclaimed_bytes=" << reclaimed_scratch
            << " cumulative_scratch_reclaimed_bytes="
            << runtime.scratch_compaction_reclaimed_bytes
            << " shared_base_rebased=" << (rebase_shared_base ? 1 : 0)
            << " shared_base_applied_segment_count="
            << (rebase_shared_base ? layers->shared_base.applied_segment_count : 0u)
            << " shared_base_wire_base_segment_count="
            << (rebase_shared_base ? layers->shared_base.wire_base_segment_count : 0u)
            << " wire_base_segment_count=" << new_base_segment_count
            << " wire_compaction_count=" << runtime.wire_compaction_count
            << " gpu_rebase_copy_bytes="
            << runtime.pending_rebase_gpu_copy_bytes
            << " pending_segment_relocation_count="
            << runtime.pending_rebase_segment_count
            << " pending_history_node_relocation_count="
            << runtime.pending_rebase_history_node_count
            << " pending_history_head_patch_count="
            << runtime.history_rebase_head_facets.size();
    });
    runtime.pending_rebase_gpu_copy_bytes = 0u;
    runtime.pending_rebase_scratch_before_bytes = 0u;
    runtime.pending_rebase_scratch_after_bytes = 0u;
    runtime.pending_rebase_scratch_reclaimed_bytes = 0u;

    report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
    report.root_count = runtime.source.root_count;
    report.page_capacity = runtime.ready.hierarchy.page_capacity;
    report.allocation_count = runtime.ready.hierarchy.allocation_count;
    report.requested_segment_count =
        static_cast<uint32_t>(compacted_wire.segments.size());
    report.applied_segment_count = runtime.ready.applied_segment_count;
    report.wire_base_segment_count = runtime.wire_base_segment_count;
    report.wire_compaction_count = runtime.wire_compaction_count;
    report.wire_compaction_applied = true;
    report.scratch_compaction_before_bytes = scratch_before;
    report.scratch_compaction_after_bytes = scratch_after;
    report.scratch_compaction_reclaimed_bytes = reclaimed_scratch;
    report.scratch_exact_fit_count = runtime.scratch_exact_fit_count;
    out_report = report;
    return report.status;
}

// Resume an exact WORK-only frontier without rebuilding the candidate from its
// READY seed. The shader frontier stores the first unconsumed history cursor
// and categorical accumulator for every interrupted cell; the hierarchy and
// Page buffers therefore remain the same private transaction across slices.
static GpuPaintPersistentHierarchyWorkingRuntimeStatus
dispatch_work_cursor_continuation(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    GLuint working_program,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report)
{
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    populate_wire_compaction_report(runtime, report);
    auto& candidate = runtime.candidate;
    LayeredWorkingState& layers = layered_state(runtime);
    const GpuPaintPersistentHierarchyWorkingGlSet* dispatch_parent = nullptr;
    if (layers.candidate_uses_shared_base) {
        dispatch_parent = layers.candidate_parent_is_ready ?
            &runtime.ready : &layers.shared_base;
    }
    report.update_serial = candidate.update_serial;
    report.previous_ready_preserved = runtime.ready.publication_verified;
    report.seeded_from_ready = candidate.seeded_from_ready;
    report.resumed_inactive_ready = candidate.resumed_inactive_ready;
    report.cloned_ready_seed = candidate.cloned_ready_seed;
    report.seed_update_serial = candidate.seed_update_serial;
    report.requested_segment_count = candidate.requested_segment_count;
    report.applied_segment_count = candidate.applied_segment_count;
    report.slice_base_segment_count = candidate.slice_base_segment_count;
    report.slice_segment_count = candidate.applied_segment_count >=
            candidate.slice_base_segment_count ?
        candidate.applied_segment_count - candidate.slice_base_segment_count :
        0u;
    report.continuation_pending = true;
    report.work_cursor_continuation = true;
    report.continuation_pause_count = runtime.continuation_pause_count;
    populate_working_evidence_report(report, candidate);
    report.cow_root_override_capacity =
        candidate.cow_root_override_capacity;
    report.cow_override_page_capacity =
        candidate.cow_override_page_capacity;
    report.cow_override_bytes = candidate.cow_override_bytes;
    report.root_count = candidate.hierarchy.root_count;
    report.page_capacity = candidate.hierarchy.page_capacity;

    uint64_t prefix_hash = 0u;
    const auto* descriptor = candidate.applied_segment_count != 0u &&
            candidate.applied_segment_count <= wire.segments.size() ?
        &wire.segments[candidate.applied_segment_count - 1u] : nullptr;
    const uint64_t fixed_root_count_64 = descriptor != nullptr ?
        static_cast<uint64_t>(descriptor->root_offset) +
            descriptor->root_count : 0u;
    if (!candidate.work_continuation_pending ||
        candidate.dispatch_pending || candidate.completion_fence != nullptr ||
        candidate.continuation_frontier_count == 0u ||
        candidate.continuation_frontier_count > options.frontier_capacity ||
        candidate.continuation_fixed_root_count == 0u ||
        fixed_root_count_64 != candidate.continuation_fixed_root_count ||
        candidate.continuation_max_lod > 31u ||
        candidate.wire_base_segment_count != runtime.wire_base_segment_count ||
        descriptor == nullptr || candidate.update_serial == 0u ||
        candidate.hierarchy.header_ssbo == 0u ||
        candidate.cow_override_ssbo == 0u ||
        candidate.dispatch_evidence_ssbo == 0u ||
        candidate.dispatch_evidence_layout != GpuPaintDispatchEvidenceLayout::PageDirtyBitmap ||
        (layers.candidate_uses_shared_base &&
         (dispatch_parent == nullptr ||
          dispatch_parent->cow_override_tbo == 0u ||
          (!layers.candidate_parent_is_ready &&
           (!layers.shared_base_valid ||
            layers.candidate_generation != layers.generation)))) ||
        runtime.control_ssbo == 0u || runtime.frontier_a_ssbo == 0u ||
        runtime.frontier_b_ssbo == 0u || runtime.segment_ssbo == 0u ||
        runtime.fixed_root_ssbo == 0u ||
        candidate.continuation_history_mode > 2u ||
        (candidate.continuation_history_mode != 0u &&
         (runtime.history_facet_head_ssbo == 0u ||
          runtime.history_node_ssbo == 0u)) ||
        !runtime_wire_prefix_hash(
            wire, candidate.applied_segment_count, prefix_hash) ||
        prefix_hash != candidate.applied_wire_prefix_hash) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }

    const uint32_t staging = static_cast<uint32_t>(
        GpuPaintPersistentHierarchyPublicationState::Staging);
    const uint32_t zero = 0u;
    const uint32_t zero_two[2] = {0u, 0u};
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER,
                   candidate.hierarchy.header_ssbo);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 56,
                      sizeof(zero_two), zero_two);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 68,
                      sizeof(zero), &zero);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 72,
                      sizeof(staging), &staging);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 76,
                      sizeof(zero_two), zero_two);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);

    GpuPaintPersistentHierarchyWorkingControlGpuRecord control;
    control.current_count = candidate.continuation_frontier_count;
    control.frontier_capacity = options.frontier_capacity;
    control.segment_count = candidate.applied_segment_count;
    control.indirect_args[0] = std::max<uint32_t>(
        1u, (control.current_count +
             kGpuPaintPersistentHierarchyWorkingWorkgroupSize - 1u) /
                kGpuPaintPersistentHierarchyWorkingWorkgroupSize);
    control.publication_state = staging;
    if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR ||
        !reset_control_storage(runtime, control)) {
        release_work_set(candidate);
        release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }

    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT |
                      GL_SHADER_STORAGE_BARRIER_BIT |
                      GL_COMMAND_BARRIER_BIT);
    ::Slic3r::GUI::paint_compute::UseProgram(working_program);
    // A WORK cursor spans multiple GPU quanta. Until dirty evidence is carried
    // across that boundary, conservatively validate the complete private image.
    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(
        working_program, "u_incremental_validation"), 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(
        working_program, "u_seed_root_override_count"), 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(
        working_program, "u_seed_page_allocation_count"), 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(
        working_program, "u_dirty_root_word_count"), 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(
        working_program, "u_dirty_page_word_count"), 0u);
    GLint mode_location = -1, segment_count_location = -1;
    GLint root_count_location = -1, frontier_capacity_location = -1;
    GLint target_state_location = -1, max_cells_location = -1;
    GLint max_tests_location = -1;
    GLint history_indexed_location = -1;
    GLint height_history_complete_location = -1;
    GLint applied_segment_count_location = -1;
    GLint history_patch_count_location = -1;
    GLint source_page_capacity_location = -1;
    GLint base_page_capacity_location = -1;
    GLint base_implicit_default_roots_location = -1;
    GLint parent_enabled_location = -1;
    GLint parent_root_capacity_location = -1;
    GLint parent_root_count_location = -1;
    GLint parent_page_count_location = -1;
    GLint root_override_capacity_location = -1;
    GLint override_page_capacity_location = -1;
    GLint base_root_buffer_location = -1;
    GLint base_child_buffer_location = -1;
    GLint base_slot_buffer_location = -1;
    GLint parent_cow_buffer_location = -1;
    if (!uniform_location(working_program, "u_mode", mode_location) ||
        !uniform_location(working_program, "u_segment_count",
                          segment_count_location) ||
        !uniform_location(working_program, "u_fixed_root_count",
                          root_count_location) ||
        !uniform_location(working_program, "u_frontier_capacity",
                          frontier_capacity_location) ||
        !uniform_location(working_program, "u_target_state",
                          target_state_location) ||
        !uniform_location(working_program, "u_max_cell_visits",
                          max_cells_location) ||
        !uniform_location(working_program, "u_max_segment_cell_tests",
                          max_tests_location) ||
        !uniform_location(working_program, "u_history_indexed",
                          history_indexed_location) ||
        !uniform_location(working_program, "u_height_history_complete",
                          height_history_complete_location) ||
        !uniform_location(working_program, "u_applied_segment_count",
                          applied_segment_count_location) ||
        !uniform_location(working_program, "u_history_patch_count",
                          history_patch_count_location) ||
        !uniform_location(working_program, "u_source_page_capacity",
                          source_page_capacity_location) ||
        !uniform_location(working_program, "u_base_page_capacity",
                          base_page_capacity_location) ||
        !uniform_location(working_program, "u_base_implicit_default_roots",
                          base_implicit_default_roots_location) ||
        !uniform_location(working_program, "u_parent_enabled",
                          parent_enabled_location) ||
        !uniform_location(working_program, "u_parent_root_override_capacity",
                          parent_root_capacity_location) ||
        !uniform_location(working_program, "u_parent_root_override_count",
                          parent_root_count_location) ||
        !uniform_location(working_program, "u_parent_override_page_count",
                          parent_page_count_location) ||
        !uniform_location(working_program, "u_root_override_capacity",
                          root_override_capacity_location) ||
        !uniform_location(working_program, "u_override_page_capacity",
                          override_page_capacity_location) ||
        !uniform_location(working_program, "u_base_root_buffer",
                          base_root_buffer_location) ||
        !uniform_location(working_program, "u_base_child_buffer",
                          base_child_buffer_location) ||
        !uniform_location(working_program, "u_base_slot_buffer",
                          base_slot_buffer_location) ||
        !uniform_location(working_program, "u_parent_cow_buffer",
                          parent_cow_buffer_location)) {
        clear_dispatch_bindings();
        release_work_set(candidate);
        release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::DispatchFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }

    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(
        working_program, "u_suspend_work_cursor"), options.suspend_work_cursor ? 1u : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(segment_count_location, candidate.applied_segment_count);
    ::Slic3r::GUI::paint_compute::Uniform1ui(root_count_location,
                   candidate.continuation_fixed_root_count);
    ::Slic3r::GUI::paint_compute::Uniform1ui(frontier_capacity_location, options.frontier_capacity);
    ::Slic3r::GUI::paint_compute::Uniform1ui(target_state_location, candidate.target_state);
    ::Slic3r::GUI::paint_compute::Uniform1ui(max_cells_location,
                   options.continuation_max_cell_visits);
    ::Slic3r::GUI::paint_compute::Uniform1ui(max_tests_location,
                   options.continuation_max_segment_cell_tests);
    ::Slic3r::GUI::paint_compute::Uniform1ui(history_indexed_location,
                   candidate.continuation_history_mode);
    ::Slic3r::GUI::paint_compute::Uniform1ui(height_history_complete_location,
        height_history_covers_retained_wire(runtime, layers,
            candidate.applied_segment_count, static_cast<uint32_t>(wire.segments.size()),
            candidate.wire_base_segment_count) ? 1u : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(applied_segment_count_location,
                   candidate.slice_base_segment_count);
    ::Slic3r::GUI::paint_compute::Uniform1ui(history_patch_count_location, 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(source_page_capacity_location,
                   runtime.source.page_capacity);
    ::Slic3r::GUI::paint_compute::Uniform1ui(base_page_capacity_location,
                   layers.candidate_uses_shared_base ?
                       layers.candidate_base_page_capacity :
                       runtime.source.page_capacity);
    ::Slic3r::GUI::paint_compute::Uniform1ui(base_implicit_default_roots_location,
                   runtime.source.implicit_default_roots ? 1u : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(parent_enabled_location,
                   dispatch_parent != nullptr ? 1u : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(parent_root_capacity_location,
                   dispatch_parent != nullptr ?
                       dispatch_parent->cow_root_override_capacity : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(parent_root_count_location,
                   dispatch_parent != nullptr ?
                       dispatch_parent->cow_root_override_count : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(parent_page_count_location,
                   dispatch_parent != nullptr ?
                       dispatch_parent->cow_override_page_count : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(root_override_capacity_location,
                   candidate.cow_root_override_capacity);
    ::Slic3r::GUI::paint_compute::Uniform1ui(override_page_capacity_location,
                   candidate.cow_override_page_capacity);
    ::Slic3r::GUI::paint_compute::Uniform1i(base_root_buffer_location, 0);
    ::Slic3r::GUI::paint_compute::Uniform1i(base_child_buffer_location, 1);
    ::Slic3r::GUI::paint_compute::Uniform1i(base_slot_buffer_location, 2);
    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(working_program, "u_parent_archive_block_count"),
        layers.page_cache ? static_cast<uint32_t>(layers.page_cache->archive->blocks.size()) : 0u);
    const auto active_cache_rejections = surface_paint_host_memory_thread_rejections();
    if (layers.page_cache && !layers.page_cache->prepare_active()) {
        const bool host_refused = !layers.page_cache->failed &&
            surface_paint_host_memory_thread_rejections() != active_cache_rejections;
        if (host_refused)
            report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
        out_report = report;
        return fail(host_refused ? GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected :
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed, out_report);
    }
    ::Slic3r::GUI::paint_compute::Uniform1i(parent_cow_buffer_location, 4);
    ::glActiveTexture(GL_TEXTURE0);
    ::glBindTexture(GL_TEXTURE_BUFFER, runtime.source.root_tbo);
    ::glActiveTexture(GL_TEXTURE1);
    ::glBindTexture(GL_TEXTURE_BUFFER, runtime.source.child_block_tbo);
    ::glActiveTexture(GL_TEXTURE2);
    ::glBindTexture(GL_TEXTURE_BUFFER, runtime.source.pool_slot_tbo);
    ::glActiveTexture(GL_TEXTURE4);
    ::glBindTexture(GL_TEXTURE_BUFFER,
                    dispatch_parent != nullptr ?
                        dispatch_parent->cow_override_tbo : 0u);
    ::glActiveTexture(GL_TEXTURE0);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0u,
                       candidate.hierarchy.header_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1u,
                       candidate.cow_override_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 4u, runtime.segment_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 5u, runtime.fixed_root_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 8u, runtime.control_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 13u,
                       candidate.dispatch_evidence_ssbo);
    if (candidate.continuation_history_mode != 0u) {
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 11u,
                           runtime.history_facet_head_ssbo);
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 12u,
                           runtime.history_node_ssbo);
    }
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_DISPATCH_INDIRECT_BUFFER, runtime.control_ssbo);

    GLuint current = candidate.continuation_frontier_is_a ?
        runtime.frontier_a_ssbo : runtime.frontier_b_ssbo;
    GLuint next = candidate.continuation_frontier_is_a ?
        runtime.frontier_b_ssbo : runtime.frontier_a_ssbo;
    GpuPaintPersistentHierarchyWorkingTimerQuery* gpu_timer =
        acquire_working_gpu_timer_query(
            runtime, candidate.update_serial, 0u,
            candidate.continuation_max_lod + 1u,
            candidate.continuation_frontier_count,
            candidate.applied_segment_count, 0u);
    if (gpu_timer != nullptr) {
        ::glQueryCounter(gpu_timer->ids[0], GL_TIMESTAMP);
        ::glQueryCounter(gpu_timer->ids[1], GL_TIMESTAMP);
    }
    const uint64_t submit_started_us = PaintProfiling::timestamp_us();
    begin_working_gpu_levels(gpu_timer, candidate.continuation_max_lod + 1u);
    for (uint32_t pass = 0u;
         pass <= candidate.continuation_max_lod; ++pass) {
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 6u, current);
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 7u, next);
        ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 0u);
        ::Slic3r::GUI::paint_compute::DispatchComputeIndirect(static_cast<GLintptr>(offsetof(
            GpuPaintPersistentHierarchyWorkingControlGpuRecord,
            indirect_args)));
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        mark_working_gpu_level(gpu_timer, pass * 2u + 1u);
        ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 1u);
        ::Slic3r::GUI::paint_compute::DispatchCompute(1u, 1u, 1u);
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                          GL_COMMAND_BARRIER_BIT);
        mark_working_gpu_level(gpu_timer, pass * 2u + 2u);
        std::swap(current, next);
    }
    candidate.continuation_frontier_is_a =
        current == runtime.frontier_a_ssbo;
    if (gpu_timer != nullptr)
        ::glQueryCounter(gpu_timer->ids[2], GL_TIMESTAMP);
    ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 2u);
    ::Slic3r::GUI::paint_compute::DispatchCompute(1u, 1u, 1u);
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                      GL_COMMAND_BARRIER_BIT);
    ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 3u);
    ::Slic3r::GUI::paint_compute::DispatchComputeIndirect(static_cast<GLintptr>(offsetof(
        GpuPaintPersistentHierarchyWorkingControlGpuRecord,
        indirect_args)));
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 4u);
    ::Slic3r::GUI::paint_compute::DispatchCompute(1u, 1u, 1u);
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                      GL_TEXTURE_FETCH_BARRIER_BIT |
                      GL_BUFFER_UPDATE_BARRIER_BIT);
    if (gpu_timer != nullptr)
        ::glQueryCounter(gpu_timer->ids[3], GL_TIMESTAMP);
    const GLenum dispatch_error = ::Slic3r::GUI::paint_compute::GetError();
    clear_dispatch_bindings();
    if (dispatch_error != GL_NO_ERROR) {
        release_work_set(candidate);
        release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::DispatchFailed,
                    out_report, dispatch_error);
    }

    if (!queue_completion_receipt(runtime, candidate, candidate.update_serial)) {
        release_work_set(candidate);
        release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }
    if (gpu_timer) {
        gpu_timer->completion_receipt_serial = runtime.candidate.completion_receipt_serial;
        ::glQueryCounter(gpu_timer->ids[4], GL_TIMESTAMP);
    }
    candidate.completion_fence =
        ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
    if (candidate.completion_fence) {
        flush_working_submission(candidate.submission_timing,
            gpu_timer ? gpu_timer->submitted_at_us : PaintProfiling::timestamp_us());
        candidate.submission_timing.receipt_serial = candidate.completion_receipt_serial;
        candidate.submission_timing.adaptive_batch_token = gpu_timer ? gpu_timer->adaptive_batch_token : 0u;
    }
    const GLenum fence_error = ::Slic3r::GUI::paint_compute::GetError();
    if (candidate.completion_fence == nullptr ||
        fence_error != GL_NO_ERROR) {
        release_work_set(candidate);
        release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::FenceFailed,
                    out_report, fence_error);
    }
    candidate.incremental_validation_dispatched = false;
    candidate.dispatch_pending = true;
    candidate.work_continuation_pending = false;
    candidate.requested_segment_count =
        static_cast<uint32_t>(wire.segments.size());
    candidate.continuation_pending =
        candidate.applied_segment_count < wire.segments.size();
    candidate.hierarchy.publication_dispatched = true;
    candidate.hierarchy.publication_verified = false;
    report.cpu_gl_command_submit_us =
        PaintProfiling::timestamp_us() - submit_started_us;
    report.requested_segment_count = candidate.requested_segment_count;
    report.continuation_pending = candidate.continuation_pending;
    report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
    out_report = report;
    return report.status;
}

namespace {

void replay_hash_u32(uint64_t& hash, uint32_t value)
{
    constexpr uint64_t kFnvPrime = 1099511628211ull;
    for (uint32_t shift = 0u; shift < 32u; shift += 8u) {
        hash ^= static_cast<uint8_t>(value >> shift);
        hash *= kFnvPrime;
    }
}
uint64_t replay_wire_payload_hash_seed(uint32_t abi_version, uint32_t target_state)
{
    uint64_t hash = 1469598103934665603ull;
    replay_hash_u32(hash, abi_version);
    replay_hash_u32(hash, target_state);
    return hash;
}

void replay_hash_wire_segment_payload(
    uint64_t& hash,
    const GpuPaintPersistentHierarchyWorkingSegmentGpuRecord& descriptor,
    const GpuPaintSparseFixedPointRootGpuRecord* roots,
    uint32_t root_count)
{
    const uint32_t descriptor_words[] = {
        descriptor.root_offset,
        descriptor.root_count,
        descriptor.relation_dimensions,
        descriptor.sample_count,
        static_cast<uint32_t>(descriptor.brush_end_q),
        descriptor.inside_radius_q,
        descriptor.outside_radius_q,
        descriptor.precision_edge_limit_q,
        descriptor.coverage_radius_q,
        descriptor.categorical_threshold_u16,
        descriptor.error_bound_u16,
        descriptor.target_state,
        descriptor.max_lod,
        descriptor.inside_proof_enabled,
        descriptor.operation,
        descriptor.reserved2
    };
    for (uint32_t word : descriptor_words)
        replay_hash_u32(hash, word);
    for (uint32_t root_index = 0u; root_index < root_count; ++root_index) {
        const auto& root = roots[root_index];
        const uint32_t root_words[] = {
            static_cast<uint32_t>(root.ax),
            static_cast<uint32_t>(root.ay),
            static_cast<uint32_t>(root.az),
            root.facet_id,
            static_cast<uint32_t>(root.bx),
            static_cast<uint32_t>(root.by),
            static_cast<uint32_t>(root.bz),
            root.reserved0,
            static_cast<uint32_t>(root.cx),
            static_cast<uint32_t>(root.cy),
            static_cast<uint32_t>(root.cz),
            root.reserved1,
            static_cast<uint32_t>(root.clip_a),
            static_cast<uint32_t>(root.clip_b),
            static_cast<uint32_t>(root.clip_c),
            root.clip_enabled
        };
        for (uint32_t word : root_words)
            replay_hash_u32(hash, word);
    }
}


bool replay_status_progress(GpuPaintPersistentHierarchyWorkingRuntimeStatus status)
{
    using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
    return status == Status::Success || status == Status::Pending || status == Status::Paused ||
        status == Status::Busy || status == Status::NoCandidate;
}

void replay_private_report(const GpuPaintPersistentHierarchyWorkingRuntime& main,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report,
    GpuPaintPersistentHierarchyWorkingRuntimeStatus status)
{
    report = {};
    populate_wire_compaction_report(main, report);
    report.status = status;
    report.update_serial = main.latest_requested_update_serial;
    report.previous_ready_preserved = main.ready.publication_verified;
    report.applied_segment_count = main.ready.applied_segment_count;
    report.continuation_pending = true;
    report.ready_prefix_published = false;
    report.cow_checkpoint_published = false;
    report.checkpoint_wire_compaction_required = false;
    report.cow_checkpoint_requested = false;
}

bool replay_job_matches(const GpuPaintPersistentHierarchyWorkingRuntime& main,
    const LayeredWorkingState& layers, const HeightReplayJob& job)
{
    return source_tuple_matches(main) && main.diagnostic_program == job.program &&
        main.observation_incarnation == job.main_incarnation &&
        layers.paged_source_owner == job.original && job.original &&
        job.original->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
        job.original->page_cache_owner() == job.original_cache &&
        job.original_cache && job.original_cache->archive == job.original_archive &&
        job.original->page_baseline().semantic_identity == job.original_page_identity &&
        main.latest_requested_update_serial == job.serial && main.latest_requested_wire_hash == job.real_hash &&
        main.wire_base_segment_count == job.real_base &&
        layers.height_accepted_journal && height_journal_source_matches(main, *job.journal) &&
        layers.height_accepted_journal->wire_hash == job.real_hash &&
        layers.height_accepted_journal->update_serial == job.serial &&
        layers.height_accepted_journal->accepted_segment_end == job.journal->accepted_segment_end &&
        layers.height_accepted_journal->accepted_root_end == job.journal->accepted_root_end &&
        layers.height_accepted_journal->wire_root_base == job.real_root_base &&
        layers.height_accepted_journal->retained_segment_count == job.real_segments &&
        layers.height_accepted_journal->retained_root_count == job.real_roots;
}

bool replay_worker_pending(const HeightReplayJob& job)
{
    if (!job.worker) return false;
    const auto* layers = find_layered_state(*job.worker);
    return job.worker->candidate.dispatch_pending ||
        (layers && (layers->archive_checkpoint || layers->pending_paged_source));
}

void replay_reject(HeightReplayJob& job, GpuPaintPersistentHierarchyWorkingRuntimeStatus status,
    const char* reason, GpuPaintPersistentHierarchyWorkingRuntimeReport& report,
    GpuPaintPersistentHierarchyWorkingAdmissionReason admission)
{
    job.phase = HeightReplayJob::Phase::Rejected;
    job.rejected_status = status;
    job.rejected_admission = report.admission_reason = admission;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_height_journal_replay result=incomplete reason=" << reason
            << " stroke_id=" << job.journal->stroke_id
            << " admission_reason=" << gpu_paint_persistent_hierarchy_working_admission_reason_name(admission)
            << " ready_segments=" << (job.worker ? job.worker->ready.applied_segment_count : 0u)
            << " local_page_capacity=" << (job.worker ? job.worker->ready.cow_override_page_capacity : 0u)
            << " accepted_serial=" << job.serial << " retained_wire_hash=" << job.real_hash
            << " complete_wire_hash=" << job.full_hash << " complete_segments=" << job.journal->accepted_segment_end
            << " complete_roots=" << job.journal->accepted_root_end
            << " real_budget_bytes=" << job.real_budget << " retained_main_external_bytes=" << job.reserved_main_bytes
            << " private_budget_bytes=" << job.options.total_residency_budget_bytes
            << " private_owned_bytes=" << (job.worker ? gpu_paint_persistent_hierarchy_working_owned_resident_bytes(*job.worker) : 0u)
            << " original_source_owner_bytes=" << (job.worker && job.worker->source_valid ? job.worker->source.owner_resident_bytes : 0u)
            << " exact_wire_host_charge_bytes=" << (job.complete.charged_bytes + job.retained.charged_bytes);
    });
}

bool replay_build_complete(HeightReplayJob& job)
{
    const auto& journal = *job.journal;
    if (journal.accepted_segment_end == 0u || journal.accepted_root_end == 0u)
        return false;
    auto& wire = job.complete.wire;
    job.complete.allocate(size_t(journal.accepted_segment_end), size_t(journal.accepted_root_end),
        size_t(journal.accepted_root_end));
    wire.abi_version = journal.abi_version; wire.target_state = journal.target_state;
    uint64_t segment_end = 0u, root_end = 0u;
    for (const auto& chunk : journal.chunks) {
        if (chunk->first_absolute_segment != segment_end || chunk->first_absolute_root != root_end ||
            chunk->segments.size() > wire.segments.size() - size_t(segment_end) ||
            chunk->roots.size() > wire.roots.size() - size_t(root_end)) return false;
        std::copy(chunk->roots.begin(), chunk->roots.end(), wire.roots.begin() + size_t(root_end));
        for (const auto& descriptor : chunk->segments) {
            if (descriptor.operation != uint32_t(GpuPaintWorkingOperation::HeightRange) ||
                descriptor.root_offset > UINT64_MAX - chunk->captured_wire_root_base) return false;
            const uint64_t offset = chunk->captured_wire_root_base + descriptor.root_offset;
            if (offset > wire.roots.size() || descriptor.root_count > wire.roots.size() - size_t(offset)) return false;
            auto restored = descriptor;
            restored.root_offset = uint32_t(offset);
            wire.segments[size_t(segment_end++)] = restored;
        }
        root_end += chunk->roots.size();
    }
    if (segment_end != wire.segments.size() || root_end != wire.roots.size()) return false;
    for (const auto& root : wire.roots) {
        if (root.facet_id >= journal.source_root_count) return false;
        wire.initial_height_facets.push_back(root.facet_id);
    }
    std::sort(wire.initial_height_facets.begin(), wire.initial_height_facets.end());
    wire.initial_height_facets.erase(std::unique(wire.initial_height_facets.begin(), wire.initial_height_facets.end()),
        wire.initial_height_facets.end());
    uint64_t payload = replay_wire_payload_hash_seed(wire.abi_version, wire.target_state);
    for (size_t index = 0u; index < wire.segments.size(); ++index) {
        const auto& descriptor = wire.segments[index];
        replay_hash_wire_segment_payload(payload, descriptor, wire.roots.data() + descriptor.root_offset, descriptor.root_count);
        wire.prefix_payload_hashes[index] = payload;
    }
    uint64_t checked_hash = 0u, cached_hash = 0u;
    if (!gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire, uint32_t(wire.segments.size()), checked_hash) ||
        !gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(wire, uint32_t(wire.segments.size()), cached_hash) ||
        checked_hash != cached_hash) return false;
    job.full_hash = checked_hash;
    return true;
}

bool replay_copy_retained(HeightReplayJob& job, const GpuPaintPersistentHierarchyWorkingWire& input)
{
    if (!input.initial_frontier.empty()) return false;
    auto& wire = job.retained.wire;
    job.retained.allocate(input.segments.size(), input.roots.size(), input.initial_height_facets.size());
    wire.abi_version = input.abi_version; wire.target_state = input.target_state;
    std::copy(input.segments.begin(), input.segments.end(), wire.segments.begin());
    std::copy(input.roots.begin(), input.roots.end(), wire.roots.begin());
    wire.initial_height_facets.assign(input.initial_height_facets.begin(), input.initial_height_facets.end());
    if (input.prefix_payload_hashes.size() != input.segments.size()) return false;
    std::copy(input.prefix_payload_hashes.begin(), input.prefix_payload_hashes.end(), wire.prefix_payload_hashes.begin());
    uint64_t checked_hash = 0u;
    return gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire, uint32_t(wire.segments.size()), checked_hash) &&
        checked_hash == job.real_hash;
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus replay_start(
    GpuPaintPersistentHierarchyWorkingRuntime& main, LayeredWorkingState& layers,
    const GpuPaintPersistentHierarchyWorkingWire& retained, GLuint program,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report)
{
    using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
    try {
        const uint64_t main_bytes = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(main);
        uint64_t reserved = main_bytes;
        if (main_bytes == UINT64_MAX || !checked_add_u64(layers.source_external_resident_bytes, reserved) ||
            reserved >= options.total_residency_budget_bytes || !layers.paged_source_owner ||
            !height_journal_matches(main, layers, retained, main.latest_requested_wire_hash)) {
            replay_private_report(main, report, Status::AdmissionRejected);
            report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_height_journal_replay result=incomplete reason=joint_main_reservation"
                    << " retained_main_owned_bytes=" << main_bytes << " external_bytes=" << layers.source_external_resident_bytes
                    << " real_budget_bytes=" << options.total_residency_budget_bytes;
            });
            return report.status;
        }
        auto job = surface_paint_host_shared<HeightReplayJob>();
        job->original = layers.paged_source_owner;
        job->original_cache = job->original->page_cache_owner();
        if (!job->original_cache || !job->original_cache->archive ||
            job->original->status() != GpuPaintPagedStoreResidencyStatus::Ready) {
            replay_private_report(main, report, Status::SourceStale); return report.status;
        }
        job->original_archive = job->original_cache->archive;
        const auto baseline = job->original->page_baseline();
        job->original_page_identity = baseline.semantic_identity;
        job->original_compatibility_identity = baseline.compatibility_identity;
        job->original_compatibility_available = baseline.compatibility_identity_available;
        job->journal = surface_paint_host_shared<HeightAcceptedJournal>(*layers.height_accepted_journal);
        job->program = program; job->serial = main.latest_requested_update_serial;
        job->real_hash = main.latest_requested_wire_hash; job->real_base = main.wire_base_segment_count;
        job->real_root_base = job->journal->wire_root_base;
        job->real_segments = uint32_t(retained.segments.size()); job->real_roots = uint32_t(retained.roots.size());
        job->main_incarnation = main.observation_incarnation; job->external_bytes = layers.source_external_resident_bytes;
        job->reserved_main_bytes = reserved; job->real_budget = options.total_residency_budget_bytes;
        job->options = options;
        // Normal dispatch/checkpoint does not charge seed's external argument.
        // Reserve main+other owners from the cap for EVERY private allocation.
        job->options.total_residency_budget_bytes -= reserved;
        // Only an input that cannot fit the replay representation is a
        // capacity refusal. A broken journal or hash mismatch is not.
        if (job->journal->accepted_segment_end > UINT32_MAX ||
            job->journal->accepted_root_end > gpu_paint_working_root_limit(GpuPaintWorkingOperation::HeightRange)) {
            replay_private_report(main, report, Status::AdmissionRejected);
            replay_reject(*job, Status::AdmissionRejected, "facet_history_tiles_required", report,
                GpuPaintPersistentHierarchyWorkingAdmissionReason::HeightHistoryLimit);
            return report.status;
        }
        if (!replay_build_complete(*job) ||
            (job->real_base != 0u && !replay_copy_retained(*job, retained)) ||
            (job->real_base == 0u && job->full_hash != job->real_hash)) {
            replay_private_report(main, report, Status::AdmissionRejected);
            replay_reject(*job, Status::AdmissionRejected, "exact_replay_input_mismatch", report,
                GpuPaintPersistentHierarchyWorkingAdmissionReason::None);
            return report.status;
        }
        const auto& wire = job->complete.wire;
        if (wire.roots.size() > options.cow_override_page_initial_capacity)
            job->options.cow_override_page_initial_capacity = gpu_paint_height_replay_page_capacity(
                options.cow_override_page_initial_capacity,
                std::min(options.archive_checkpoint_pages, options.cow_override_page_max_capacity),
                wire.roots.size());
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_height_replay_plan stroke_id=" << main.stroke_id
                << " accepted_serial=" << job->serial << " roots=" << wire.roots.size()
                << " segments=" << wire.segments.size()
                << " initial_pages=" << options.cow_override_page_initial_capacity
                << " preferred_pages=" << job->options.cow_override_page_initial_capacity;
        });
        job->worker = surface_paint_host_shared<GpuPaintPersistentHierarchyWorkingRuntime>();
        layered_state(*job->worker).height_private_replay_worker = true;
        layers.height_replay_job = std::move(job);
        replay_private_report(main, report, Status::Paused);
        return report.status;
    } catch (const std::bad_alloc&) {
        replay_private_report(main, report, Status::AdmissionRejected);
        report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
        return report.status;
    }
}

bool replay_isolate_cache(HeightReplayJob& job)
{
    auto& worker = *job.worker;
    auto& layers = layered_state(worker);
    const auto original_cache = job.original_cache;
    if (!original_cache || !original_cache->archive || layers.page_cache != original_cache ||
        !layers.page_cache_borrowed || !layers.shared_base_valid) return false;
    const uint64_t cache_bytes = GpuPaintWorkingPageCache::estimate_resident_bytes(*original_cache->archive);
    uint64_t peak = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(worker);
    if (peak == UINT64_MAX || cache_bytes == 0u || !checked_add_u64(worker.source.owner_resident_bytes, peak) ||
        !checked_add_u64(cache_bytes, peak) || peak > job.options.total_residency_budget_bytes) return false;
    auto cache = surface_paint_host_shared<GpuPaintWorkingPageCache>();
    if (!cache->create(original_cache->archive, job.program, worker.ready.hierarchy.header_ssbo)) return false;
    // Do not clear the original cache's pins: old main READY still owns them.
    layers.page_cache = std::move(cache);
    layers.page_cache_borrowed = false;
    layers.shared_base.cow_override_ssbo = layers.page_cache->buffer;
    layers.shared_base.cow_override_tbo = layers.page_cache->texture;
    layers.shared_base.cow_override_bytes = layers.page_cache->resident_bytes;
    layers.shared_base.cow_root_override_capacity = layers.page_cache->root_capacity;
    return true;
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus replay_adopt(
    GpuPaintPersistentHierarchyWorkingRuntime& main, LayeredWorkingState& layers,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report)
{
    using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
    auto job = layers.height_replay_job;
    if (!job || !replay_job_matches(main, layers, *job)) return report.status = Status::SourceStale;
    auto& worker = *job->worker;
    auto& next = layered_state(worker);
    const auto& real = job->real_base == 0u ? job->complete.wire : job->retained.wire;
    if (next.archive_checkpoint || next.pending_paged_source || worker.candidate.dispatch_pending ||
        worker.candidate.work_continuation_pending || worker.append_rebase_relocation_in_flight ||
        !source_tuple_matches(worker) || !worker.ready.publication_verified || worker.ready.continuation_pending ||
        !ready_page_layout_is_valid(worker, &next) || worker.latest_requested_update_serial != job->serial ||
        worker.latest_requested_wire_hash != job->real_hash || worker.wire_base_segment_count != job->real_base ||
        worker.ready.update_serial != job->serial || worker.ready.applied_segment_count != job->real_segments ||
        worker.ready.applied_wire_prefix_hash != job->real_hash ||
        !height_proof_matches(worker, next, real, job->real_hash) || next.page_cache == layers.page_cache ||
        next.page_cache == job->original->page_cache_owner()) return report.status = Status::SourceStale;
    worker.height_fast_drain_input_frozen = main.height_fast_drain_input_frozen;
    next.height_replay_required = false;
    next.height_private_replay_worker = false;
    next.height_replay_publication_pending = true;
    next.source_external_resident_bytes = job->external_bytes;
    // Detach BEFORE swapping registry entries: otherwise worker would own its
    // own job and recursive release could erase an active registry node.
    auto retired = std::move(layers.height_replay_job);
    static_assert(std::is_nothrow_swappable_v<GpuPaintPersistentHierarchyWorkingRuntime>);
    static_assert(std::is_nothrow_swappable_v<LayeredWorkingState>);
    std::swap(main, worker);
    std::swap(layers, next);
    report = {};
    populate_wire_compaction_report(main, report);
    report.status = Status::Paused; report.update_serial = main.latest_requested_update_serial;
    report.applied_segment_count = main.ready.applied_segment_count;
    report.requested_segment_count = main.ready.requested_segment_count;
    report.previous_ready_preserved = true;
    report.continuation_pending = false;
    return report.status; // Never touch pre-swap dispatch-local contents again.
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus replay_dispatch(
    GpuPaintPersistentHierarchyWorkingRuntime& main, LayeredWorkingState& layers,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report)
{
    using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
    auto job = layers.height_replay_job;
    if (!job || !replay_job_matches(main, layers, *job)) {
        replay_private_report(main, report, Status::SourceStale); return report.status;
    }
    replay_private_report(main, report, Status::Paused);
    auto& worker = *job->worker;
    GpuPaintPersistentHierarchyWorkingRuntimeReport inner;
    if (job->phase == HeightReplayJob::Phase::Rejected) {
        report.admission_reason = job->rejected_admission;
        return report.status = job->rejected_status;
    }
    if (job->phase == HeightReplayJob::Phase::Adopt) return replay_adopt(main, layers, report);
    if (job->phase == HeightReplayJob::Phase::Seed || job->phase == HeightReplayJob::Phase::Isolate) {
        const auto status = job->phase == HeightReplayJob::Phase::Isolate ? Status::Success :
            gpu_paint_persistent_hierarchy_working_begin_from_paged_store(worker, job->original,
                job->original_page_identity, job->original_compatibility_identity, job->original_compatibility_available,
                job->journal->mesh_revision, job->journal->domain_revision, job->journal->base_commit_revision, job->journal->stroke_id,
                job->options, job->program, inner, 0u);
        if (!replay_status_progress(status)) {
            replay_reject(*job, status, "original_page_seed", report, inner.admission_reason);
            return report.status = status;
        }
        if (status != Status::Success) return report.status = Status::Pending;
        try {
            if (!replay_isolate_cache(*job)) {
                replay_reject(*job, Status::AdmissionRejected, "isolated_original_cache_peak_or_creation", report,
                    GpuPaintPersistentHierarchyWorkingAdmissionReason::None);
                return report.status = job->rejected_status;
            }
            // Share immutable records, not mutable journal scalars. The first
            // real private dispatch recomputes counts over the COMPLETE wire.
            auto private_journal = surface_paint_host_shared<HeightAcceptedJournal>(*job->journal);
            private_journal->wire_base = private_journal->wire_root_base = 0u;
            private_journal->wire_hash = job->full_hash; private_journal->update_serial = job->serial;
            private_journal->retained_segment_count = uint32_t(job->complete.wire.segments.size());
            private_journal->retained_root_count = uint32_t(job->complete.wire.roots.size());
            layered_state(worker).height_accepted_journal = std::move(private_journal);
            job->phase = HeightReplayJob::Phase::Run;
        } catch (const std::bad_alloc&) {
            replay_reject(*job, Status::AdmissionRejected, "private_journal_directory_quota", report,
                GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget);
            return report.status = Status::AdmissionRejected;
        }
        return report.status;
    }
    auto& private_layers = layered_state(worker);
    if (replay_worker_pending(*job)) return report.status = Status::Busy;
    const bool complete = worker.ready.publication_verified && !worker.ready.continuation_pending &&
        worker.ready.update_serial == job->serial &&
        worker.ready.applied_segment_count == job->complete.wire.segments.size() &&
        !worker.candidate.work_continuation_pending;
    if (complete) job->phase = HeightReplayJob::Phase::Align;
    if (job->phase == HeightReplayJob::Phase::Align && !worker.cow_checkpoint_required) {
        if (job->real_base == 0u) job->phase = HeightReplayJob::Phase::Adopt;
        else {
            if (job->real_base > UINT32_MAX || job->real_root_base > UINT32_MAX) {
                replay_reject(*job, Status::AdmissionRejected, "history_tile_alignment_required", report,
                    GpuPaintPersistentHierarchyWorkingAdmissionReason::HeightHistoryLimit);
                return report.status = job->rejected_status;
            }
            const auto status = gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(worker,
                job->complete.wire, job->retained.wire, uint32_t(job->real_base), uint32_t(job->real_root_base), job->serial, inner);
            if (status == Status::Success) job->phase = HeightReplayJob::Phase::Adopt;
            else if (!replay_status_progress(status)) {
                replay_reject(*job, status, "real_input_arena_exact_rebase", report, inner.admission_reason);
                return report.status = status;
            }
        }
        return report.status;
    }
    if (worker.checkpoint_wire_compaction_required && !complete) {
        // Retiring repeated history here would reproduce P,P,R. A history tile
        // seam is required even when its removed prefix precedes the real base.
        replay_reject(*job, Status::AdmissionRejected, "intermediate_checkpoint_requires_exact_history_tiles", report,
            GpuPaintPersistentHierarchyWorkingAdmissionReason::HeightHistoryLimit);
        return report.status = job->rejected_status;
    }
    const auto status = gpu_paint_persistent_hierarchy_working_dispatch(worker, job->complete.wire,
        job->program, job->serial, job->options, inner);
    if (!replay_status_progress(status)) {
        replay_reject(*job, status, "private_dispatch", report, inner.admission_reason);
        return report.status = status;
    }
    // The private input is immutable even during a drag. New samples
    // supersede the job. Seal only after dispatch has checked the complete
    // wire and its proof, so the existing in-place drain can run safely.
    if (!worker.height_fast_drain_input_frozen && worker.height_fast_drain_adaptive_batching)
        (void)gpu_paint_persistent_hierarchy_working_freeze_height_input(worker, job->complete.wire);
    return report.status = worker.candidate.dispatch_pending ? Status::Pending : Status::Paused;
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus replay_poll(
    GpuPaintPersistentHierarchyWorkingRuntime& main, LayeredWorkingState& layers,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report, uint64_t wait_ns = 0u)
{
    using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
    auto job = layers.height_replay_job;
    replay_private_report(main, report, Status::Paused);
    if (!job) return report.status = Status::NoCandidate;
    if (job->phase == HeightReplayJob::Phase::Rejected) {
        report.admission_reason = job->rejected_admission;
        return report.status = job->rejected_status;
    }
    if (job->phase == HeightReplayJob::Phase::Seed) {
        // Poll the captured seed even after a newer main key registers Busy.
        // Once its fence joins, dispatch can safely discard/supersede this job.
        GpuPaintPersistentHierarchyWorkingRuntimeReport inner;
        const auto status = gpu_paint_persistent_hierarchy_working_begin_from_paged_store(*job->worker, job->original,
            job->original_page_identity, job->original_compatibility_identity, job->original_compatibility_available,
            job->journal->mesh_revision, job->journal->domain_revision, job->journal->base_commit_revision, job->journal->stroke_id,
            job->options, job->program, inner, 0u);
        if (!replay_status_progress(status)) {
            replay_reject(*job, status, "captured_original_seed_poll", report, inner.admission_reason);
            return report.status = status;
        }
        if (status == Status::Success) job->phase = HeightReplayJob::Phase::Isolate;
        return report.status = status == Status::Success ? Status::Paused : Status::Pending;
    }
    if (!replay_worker_pending(*job)) return report.status;
    GpuPaintPersistentHierarchyWorkingRuntimeReport inner;
    const auto status = wait_ns != 0u && job->worker->candidate.dispatch_pending ?
        gpu_paint_persistent_hierarchy_working_wait_latest(*job->worker, wait_ns, inner) :
        gpu_paint_persistent_hierarchy_working_poll(*job->worker, inner);
    if (!replay_status_progress(status)) {
        replay_reject(*job, status, "private_poll", report, inner.admission_reason);
        return report.status = status;
    }
    return report.status = status == Status::Pending ? Status::Pending : Status::Paused;
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus replay_publication_observed(
    GpuPaintPersistentHierarchyWorkingRuntime& main, LayeredWorkingState& layers,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report)
{
    layers.height_replay_publication_pending = false;
    report = {};
    populate_wire_compaction_report(main, report);
    populate_working_evidence_report(report, main.ready);
    report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
    report.update_serial = main.ready.update_serial;
    report.ready_prefix_published = true;
    report.applied_segment_count = main.ready.applied_segment_count;
    report.requested_segment_count = main.ready.requested_segment_count;
    report.root_count = main.ready.hierarchy.root_count;
    report.page_capacity = main.ready.hierarchy.page_capacity;
    report.continuation_pending = main.ready.continuation_pending;
    return report.status;
}

} // namespace

GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_dispatch(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    GLuint working_program,
    uint64_t update_serial,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& requested_options,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report)
{
    if (!requested_options.page_native_fast_path)
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::SourceNotReady, out_report);
    // One record per call; timestamps remain asynchronous and never introduce
    // a glFinish/query wait. CPU gaps and GPU query durations are different
    // clocks/categories, so consumers must not sum them as disjoint wall time.
    struct DispatchTiming {
        GpuPaintPersistentHierarchyWorkingRuntime& runtime;
        GpuPaintPersistentHierarchyWorkingRuntimeReport& report;
        uint64_t start = PaintProfiling::timestamp_us();
        ~DispatchTiming() {
            const uint64_t end = PaintProfiling::timestamp_us();
            if (report.status == GpuPaintPersistentHierarchyWorkingRuntimeStatus::Busy)
                return;
            if (runtime.timing_stroke_id != runtime.stroke_id) {
                runtime.timing_stroke_id = runtime.stroke_id;
                runtime.timing_last_dispatch_end_us = 0u;
            }
            const uint64_t gap = runtime.timing_last_dispatch_end_us != 0u ?
                start - runtime.timing_last_dispatch_end_us : 0u;
            runtime.timing_last_dispatch_end_us = end;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_working_cpu_timing"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=" << static_cast<unsigned>(report.status)
                    << " dispatch_wall_us=" << (end - start)
                    << " between_dispatch_calls_us=" << gap
                    << " gl_submit_wall_us=" << report.cpu_gl_command_submit_us
                    << " history_build_us=" << report.history_index_build_us
                    << " history_upload_us=" << report.history_index_upload_us
                    << " brush_input_full_hash_count=" << runtime.brush_input_full_hash_count
                    << " wire_base_segment_count=" << report.wire_base_segment_count
                    << " applied_segment_count=" << report.applied_segment_count
                    << " slice_segment_count=" << report.slice_segment_count
                    << " checkpoint=" << report.cow_checkpoint_requested
                    << " residency_backpressure=" << report.checkpoint_residency_backpressure;
            });
        }
    } timing {runtime, out_report};
    GpuPaintPersistentHierarchyWorkingRuntimeOptions options =
        requested_options;
    if (runtime.brush_input_frozen && options.page_native_height_fast_path)
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
    const bool entering_height_fast_drain = options.page_native_height_fast_path &&
        !runtime.height_fast_drain_adaptive_batching;
    runtime.height_fast_drain_adaptive_batching = options.page_native_height_fast_path;
    if (runtime.height_fast_drain_adaptive_batching) {
        // Leave one ordinary Page bucket outside the private window. A single
        // continuation may cross the configured archive target before its
        // receipt is polled; this reserve guarantees that the verified prefix
        // can become a checkpoint seed before the hard 4M local ceiling.
        const uint32_t reserve = std::min<uint32_t>(
            262'144u, options.cow_override_page_max_capacity / 4u);
        const uint32_t safe_ceiling =
            options.cow_override_page_max_capacity > reserve ?
                options.cow_override_page_max_capacity - reserve :
                options.cow_override_page_max_capacity;
        runtime.height_fast_drain_checkpoint_page_threshold =
            std::min(options.archive_checkpoint_pages, safe_ceiling);
    } else {
        runtime.height_fast_drain_input_frozen = false;
        runtime.height_fast_drain_checkpoint_page_threshold = 0u;
        clear_height_fast_drain_gpu_sample(runtime);
    }
    if (runtime.frontier_capacity_hint != 0u)
        options.frontier_capacity = runtime.frontier_capacity_hint;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    populate_wire_compaction_report(runtime, report);
    report.frontier_capacity = options.frontier_capacity;
    report.update_serial = update_serial;
    report.evidence_allocation_planned = true;
    report.dispatch_evidence_layout = GpuPaintDispatchEvidenceLayout::PageDirtyBitmap;
    report.scratch_budget_bytes = options.scratch_budget_bytes;
    report.residency_budget_bytes = options.total_residency_budget_bytes;
    report.cow_local_page_max_capacity =
        requested_options.cow_override_page_max_capacity;
    report.requested_segment_count =
        static_cast<uint32_t>(wire.segments.size());
    report.previous_ready_preserved = runtime.ready.publication_verified;
    report.cow_checkpoint_count = runtime.cow_checkpoint_count;
    report.cow_checkpoint_no_progress = runtime.cow_checkpoint_no_progress;
    if (!bind_owner(runtime)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::WrongThread,
                    out_report);
    }

    report.initial_cow_requested_page_capacity =
        requested_options.cow_override_page_initial_capacity;
    if (!source_tuple_matches(runtime)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::SourceStale,
                    out_report);
    }
    if (!paint_compute::available()) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::MissingOpenGl43,
                    out_report);
    }
    const ScopedWorkingDispatchCallerState caller_gl_state;
    poll_working_gpu_timer_queries(runtime);
    apply_height_fast_drain_gpu_sample(
        runtime, runtime.ready);
    if (working_program == 0u) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::MissingProgram,
                    out_report);
    }
    if (!diagnostic_program_matches(runtime, options.diagnostic_variant, working_program)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }
    if (update_serial == 0u || options.frontier_capacity == 0u ||
        options.frontier_capacity >
            kGpuPaintPersistentHierarchyWorkingMaxFrontier ||
        options.cow_root_override_initial_capacity == 0u ||
        options.cow_root_override_initial_capacity > options.cow_root_override_max_capacity ||
        options.cow_override_page_initial_capacity == 0u ||
        options.cow_override_page_minimum_capacity == 0u ||
        options.cow_override_page_minimum_capacity >
            options.cow_override_page_initial_capacity ||
        options.cow_override_page_max_capacity == 0u ||
        options.cow_override_page_initial_capacity >
            options.cow_override_page_max_capacity ||
        options.max_cell_visits == 0u || options.max_segment_cell_tests == 0u ||
        options.continuation_max_cell_visits == 0u ||
        options.continuation_max_segment_cell_tests == 0u ||
        options.max_segments_per_continuation_slice == 0u ||
        !wire.valid_initial_frontier_storage() ||
        wire.initial_frontier_count() > runtime.source.root_count) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }
    LayeredWorkingState& layers = layered_state(runtime);
    if (layers.archive_checkpoint) {
        populate_working_evidence_report(report, runtime.ready);
        report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Busy;
        out_report = report;
        return report.status;
    }
    layers.archive_prefetch_budget = options.total_residency_budget_bytes;
    const CanonicalRebasePatch* possible_canonical_rebase =
        layers.promoted_commit_valid &&
                !layers.promoted_page_semantic_valid &&
                layers.committed_canonical_rebase.prepared &&
                layers.committed_canonical_rebase.target_identity ==
                    layers.promoted_structural_identity ?
            &layers.committed_canonical_rebase : nullptr;
    const uint64_t canonical_root_floor = possible_canonical_rebase != nullptr ?
        possible_canonical_rebase->root_facets.size() : 0u;
    const uint64_t canonical_page_floor = possible_canonical_rebase != nullptr ?
        possible_canonical_rebase->pages.size() : 0u;
    const uint64_t effective_page_max_64 = canonical_page_floor +
        options.cow_override_page_max_capacity;
    const uint64_t effective_page_initial_64 = canonical_page_floor +
        options.cow_override_page_initial_capacity;
    const uint64_t effective_page_minimum_64 = canonical_page_floor +
        options.cow_override_page_minimum_capacity;
    if (canonical_root_floor > runtime.source.root_count ||
        effective_page_max_64 > std::numeric_limits<uint32_t>::max()) {
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
            out_report);
    }

    const uint32_t source_page_capacity = runtime.source.page_capacity;
    runtime.cow_override_page_max_capacity =
        static_cast<uint32_t>(effective_page_max_64);
    // The first accepted height input replaces the unknown-demand preference.
    // Include any mandatory canonical seed floor; overflow-learned demand is
    // never reduced. Actual retained buffers remain in peak admission below.
    if (runtime.cow_override_page_capacity_hint == 0u ||
        (entering_height_fast_drain && runtime.cow_override_page_growth_floor == 0u))
        runtime.cow_override_page_capacity_hint =
            static_cast<uint32_t>(effective_page_initial_64);
    uint32_t page_override_capacity = std::min(
        runtime.cow_override_page_max_capacity,
        std::max(static_cast<uint32_t>(effective_page_minimum_64),
                 runtime.cow_override_page_capacity_hint));
    report.initial_cow_selected_page_capacity = page_override_capacity;
    // Validate the inactive delta before deriving its physical layout. Scratch
    // recovery may shrink only the independent traversal queues: its existing
    // root/page offsets must remain stable when that exact prefix is resumed.
    auto append_compatible_prefix = [&](const auto& set) {
        if (!set.publication_verified || set.dispatch_pending ||
            set.update_serial == 0u || set.update_serial > update_serial ||
            set.target_state != wire.target_state ||
            set.wire_base_segment_count !=
                runtime.wire_base_segment_count ||
            set.applied_segment_count == 0u ||
            set.applied_segment_count > wire.segments.size() ||
            set.dispatch_evidence_ssbo == 0u ||
            set.dispatch_evidence_layout != GpuPaintDispatchEvidenceLayout::PageDirtyBitmap)
            return false;
        uint64_t current_prefix_hash = 0u;
        return runtime_wire_prefix_hash(
                   wire, set.applied_segment_count, current_prefix_hash) &&
               current_prefix_hash == set.applied_wire_prefix_hash;
    };
    const bool sealed_ready_parent_is_current =
        (runtime.height_fast_drain_input_frozen || brush_input_seal_is_current(runtime)) &&
        layers.candidate_uses_shared_base && layers.candidate_parent_is_ready &&
        !layers.shared_base_valid && runtime.ready.publication_verified &&
        !runtime.ready.dispatch_pending &&
        layers.candidate_generation == layers.generation + 1u &&
        layers.candidate_base_page_capacity == uint64_t(runtime.source.page_capacity) +
            runtime.ready.cow_override_page_capacity;
    const bool candidate_layer_is_current = sealed_ready_parent_is_current ||
        (layers.candidate_uses_shared_base ?
            (layers.shared_base_valid &&
             !layers.candidate_parent_is_ready &&
             layers.candidate_generation == layers.generation) :
            (!layers.shared_base_valid &&
             !layers.candidate_parent_is_ready &&
             layers.candidate_generation == 0u));
    const uint32_t resume_base_page_capacity =
        layers.candidate_uses_shared_base ?
            layers.candidate_base_page_capacity :
            runtime.source.page_capacity;
    const bool candidate_prefix_is_current =
        candidate_layer_is_current && append_compatible_prefix(runtime.candidate);
    const bool candidate_shape_can_be_retained = candidate_prefix_is_current &&
        !runtime.candidate.work_continuation_pending &&
        !runtime.append_rebase_relocation_in_flight &&
        runtime.candidate.cow_root_override_capacity <= runtime.source.root_count &&
        runtime.candidate.cow_root_override_count <= runtime.candidate.cow_root_override_capacity &&
        runtime.candidate.cow_override_page_count <= runtime.candidate.cow_override_page_capacity &&
        runtime.candidate.dispatch_evidence_word_capacity ==
            gpu_paint_persistent_hierarchy_page_dirty_bitmap_word_capacity(
                runtime.candidate.cow_root_override_capacity, page_override_capacity) &&
        cow_set_matches(runtime.candidate, runtime.source, resume_base_page_capacity,
                        runtime.candidate.cow_root_override_capacity, page_override_capacity);
    // Canonical roots and newly touched stroke roots share the local
    // append-only override list. Reserve their union (clamped by the model's
    // root count), not merely the larger operand; otherwise disjoint roots can
    // overflow even though both inputs independently satisfy admission.
    GLint64 planning_max_block_bytes = 0;
    GLint planning_max_texture_buffer_texels = 0;
    GLint planning_max_group_count = 0;
    ::Slic3r::GUI::paint_compute::GetInteger64v(
        GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &planning_max_block_bytes);
    ::Slic3r::GUI::paint_compute::GetIntegerv(
        GL_MAX_TEXTURE_BUFFER_SIZE, &planning_max_texture_buffer_texels);
    ::Slic3r::GUI::paint_compute::GetIntegeri_v(
        GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0u, &planning_max_group_count);
    const uint64_t validation_record_limit =
        planning_max_group_count > 0 ?
            static_cast<uint64_t>(planning_max_group_count) *
                kGpuPaintPersistentHierarchyWorkingWorkgroupSize : 0u;
    // Root capacity participates in the same validation dispatch as pages.
    // 4,194,304 roots need 65,536 groups; a 65,535-group device must clamp the
    // optional window before allocating or refining it, not reject it afterward.
    if (validation_record_limit == 0u || canonical_root_floor > validation_record_limit) {
        report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::DeviceLimit;
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
    }
    const bool brush_root_window = !wire.segments.empty() &&
        wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::Brush);
    const bool height_root_window = !wire.segments.empty() &&
        wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::HeightRange);
    // The COW table accumulates distinct edits since the last checkpoint.
    // A pressure-trimmed dispatch queue says nothing about that union.
    const bool cumulative_root_window = brush_root_window || height_root_window;
    uint64_t local_root_reserve = cumulative_root_window ?
        options.cow_root_override_initial_capacity : options.frontier_capacity;
    if (height_root_window && layers.height_private_replay_worker)
        local_root_reserve = std::max<uint64_t>(local_root_reserve, wire.initial_frontier_count());
    const uint32_t initial_root_capacity = static_cast<uint32_t>(std::min<uint64_t>(
        runtime.source.root_count, canonical_root_floor + local_root_reserve));
    runtime.cow_root_override_max_capacity = cumulative_root_window ?
        static_cast<uint32_t>(std::min<uint64_t>({runtime.source.root_count,
            canonical_root_floor + options.cow_root_override_max_capacity, validation_record_limit})) : 0u;
    if (cumulative_root_window && runtime.cow_root_override_growth_ceiling != 0u)
        runtime.cow_root_override_max_capacity = std::min(runtime.cow_root_override_max_capacity,
            runtime.cow_root_override_growth_ceiling);
    if (cumulative_root_window && runtime.cow_root_override_capacity_hint == 0u)
        runtime.cow_root_override_capacity_hint = initial_root_capacity;
    const uint32_t root_override_capacity = std::max(cumulative_root_window ?
        std::min(runtime.cow_root_override_capacity_hint, runtime.cow_root_override_max_capacity) :
        initial_root_capacity,
        candidate_shape_can_be_retained ? runtime.candidate.cow_root_override_capacity : 0u);
    const auto decline_optional_root_growth = [&](GpuPaintPersistentHierarchyWorkingAdmissionReason reason) {
        const uint32_t admitted = runtime.cow_root_override_admitted_capacity;
        if (!cumulative_root_window || admitted == 0u || admitted < canonical_root_floor ||
            root_override_capacity <= admitted || candidate_shape_can_be_retained)
            return false;
        // Only the unallocated preference changes. READY, its immutable parent,
        // and accepted input stay intact; the next call uses the admitted window.
        runtime.cow_root_override_capacity_hint = admitted;
        runtime.cow_root_override_growth_ceiling = admitted;
        runtime.cow_root_override_max_capacity = std::min(runtime.cow_root_override_max_capacity, admitted);
        report.admission_reason = reason;
        report.continuation_pending = true;
        report.continuation_pause_count = ++runtime.continuation_pause_count;
        report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_cow_root_growth result=declined_before_allocation"
                << " stroke_id=" << runtime.stroke_id << " requested_capacity=" << root_override_capacity
                << " retained_capacity=" << admitted << " reason="
                << gpu_paint_persistent_hierarchy_working_admission_reason_name(reason);
        });
        out_report = report;
        return true;
    };
    const uint64_t cow_fixed_words =
        static_cast<uint64_t>(runtime.source.root_count) +
        static_cast<uint64_t>(root_override_capacity) *
            (1u + kCowNodeWords);
    const uint64_t ssbo_word_limit = planning_max_block_bytes > 0 ?
        static_cast<uint64_t>(planning_max_block_bytes) /
            sizeof(uint32_t) : 0u;
    const uint64_t texture_word_limit =
        planning_max_texture_buffer_texels > 0 ?
            static_cast<uint64_t>(
                planning_max_texture_buffer_texels) : 0u;
    const uint64_t address_word_limit =
        static_cast<uint64_t>(
            std::numeric_limits<GLsizeiptr>::max()) /
        sizeof(uint32_t);
    const uint64_t cow_word_limit = std::min(
        std::min(ssbo_word_limit, texture_word_limit),
        address_word_limit);
    const uint64_t device_page_ceiling_64 =
        cow_word_limit > cow_fixed_words ?
            std::min((cow_word_limit - cow_fixed_words) / kCowPageWords,
                     validation_record_limit) : 0u;
    report.cow_device_page_ceiling = static_cast<uint32_t>(
        std::min<uint64_t>(device_page_ceiling_64,
                           std::numeric_limits<uint32_t>::max()));
    if (report.cow_device_page_ceiling < canonical_page_floor ||
        report.cow_device_page_ceiling == 0u) {
        if (decline_optional_root_growth(GpuPaintPersistentHierarchyWorkingAdmissionReason::DeviceLimit))
            return out_report.status;
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::DeviceLimit;
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
            out_report, ::Slic3r::GUI::paint_compute::GetError());
    }
    runtime.cow_device_page_ceiling =
        report.cow_device_page_ceiling;
    runtime.cow_override_page_max_capacity = std::min(
        runtime.cow_override_page_max_capacity,
        report.cow_device_page_ceiling);
    runtime.cow_override_page_capacity_hint = std::min(
        runtime.cow_override_page_capacity_hint,
        runtime.cow_override_page_max_capacity);
    page_override_capacity = std::min(
        page_override_capacity, runtime.cow_override_page_max_capacity);
    report.cow_local_page_max_capacity =
        runtime.cow_override_page_max_capacity;
    report.initial_cow_selected_page_capacity = page_override_capacity;
    const uint64_t page_capacity_64 =
        static_cast<uint64_t>(source_page_capacity) + page_override_capacity;
    const uint64_t dispatch_evidence_word_capacity_64 =
        gpu_paint_persistent_hierarchy_page_dirty_bitmap_word_capacity(
            root_override_capacity, page_override_capacity);
    if (root_override_capacity == 0u ||
        !cow_virtual_page_capacity_fits(page_capacity_64) ||
        dispatch_evidence_word_capacity_64 > std::numeric_limits<uint32_t>::max()) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report);
    }
    uint32_t page_capacity = static_cast<uint32_t>(page_capacity_64);
    const uint32_t dispatch_evidence_word_capacity =
        static_cast<uint32_t>(dispatch_evidence_word_capacity_64);
    const uint32_t dirty_root_word_count =
        options.page_native_fast_path ? static_cast<uint32_t>(
            (static_cast<uint64_t>(root_override_capacity) + 31u) / 32u) :
            0u;
    const uint32_t dirty_page_word_count =
        options.page_native_fast_path ? static_cast<uint32_t>(
            (static_cast<uint64_t>(page_override_capacity) + 31u) / 32u) :
            0u;
    report.validation_dirty_root_word_count = dirty_root_word_count;
    report.validation_dirty_page_word_count = dirty_page_word_count;
    populate_working_evidence_report(report,
        dispatch_evidence_word_capacity, GpuPaintDispatchEvidenceLayout::PageDirtyBitmap);
    GpuPaintPersistentHierarchyWorkingReport admission;
    // Runtime admission below accounts retained growing capacities and can
    // recover with a READY checkpoint. Keep this call as the structural/size
    // overflow validator; applying the budget here would reject before the
    // checkpoint protocol has accepted the newest wire identity.
    // Admit retained history against its operation-specific host union limit.
    // Queue storage remains independently bounded by options.frontier_capacity
    // and is sized for the selected dispatch, not the cumulative union.
    report.wire_status = gpu_paint_admit_persistent_hierarchy_working_wire(
        wire, options.frontier_capacity,
        std::numeric_limits<uint64_t>::max(), admission);
    if (report.wire_status != GpuPaintPersistentHierarchyWorkingStatus::Success) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report);
    }

    uint64_t complete_wire_hash = 0u;
    if (!(runtime.brush_input_frozen ?
            sealed_brush_wire_hash(runtime, wire, complete_wire_hash) :
            runtime_wire_prefix_hash(
                wire, static_cast<uint32_t>(wire.segments.size()), complete_wire_hash))) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }
    const bool brush_private_drain_supported = !wire.segments.empty() &&
        wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::Brush) &&
        options.page_native_fast_path && !options.page_native_height_fast_path &&
        options.archive_page_checkpoints && options.archive_checkpoint_pages != 0u &&
        options.use_history_index && options.use_incremental_history_index;
    if (runtime.brush_input_frozen &&
        (!brush_private_drain_supported || update_serial != runtime.brush_frozen_update_serial ||
         !brush_wire_matches_seal(runtime, wire, complete_wire_hash))) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
    }
    // Equality is legal only for the exact wire retained after Busy. Binding
    // serial to a prefix hash prevents a caller from replacing an accepted
    // request while keeping the same renderer-visible update identity.
    if (update_serial < runtime.latest_requested_update_serial ||
        (update_serial == runtime.latest_requested_update_serial &&
         runtime.latest_requested_wire_hash != complete_wire_hash)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }
    if (update_serial > runtime.latest_requested_update_serial) {
        runtime.latest_requested_update_serial = update_serial;
        runtime.latest_requested_wire_hash = complete_wire_hash;
    }
    runtime.brush_private_drain_supported = brush_private_drain_supported;
    if (brush_private_drain_supported) {
        const uint32_t reserve = std::min<uint32_t>(262'144u, runtime.cow_override_page_max_capacity / 4u);
        const uint32_t safe_ceiling = runtime.cow_override_page_max_capacity > reserve ?
            runtime.cow_override_page_max_capacity - reserve : runtime.cow_override_page_max_capacity;
        runtime.brush_checkpoint_page_threshold = std::min(options.archive_checkpoint_pages, safe_ceiling);
    }
    if (runtime.continuation_segment_batch_limit == 0u)
        runtime.continuation_segment_batch_limit =
            options.page_native_height_fast_path ?
                options.max_segments_per_continuation_slice :
                std::max(
                    std::max(options.max_segments_per_continuation_slice,
                             options.max_segments_per_catch_up_slice),
                    layers.page_cache ?
                        std::max(options.max_single_root_segments_per_slice,
                                 options.max_single_root_segments_per_catch_up_slice) :
                        0u);
    // Visibility follows the newest accepted host request, not the newest GPU
    // completion. Busy therefore makes an older READY set temporarily
    // ineligible; retrying this exact serial/hash later will seed from whatever
    // append-compatible READY result completed in the meantime.
    if (runtime.candidate.dispatch_pending) {
        populate_working_evidence_report(report, runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::Busy,
                    out_report);
    }
    // A transient post-seed refusal may be retried with the SAME accepted key.
    // Retire only after every private fence/seed/checkpoint has joined; main
    // READY, the accepted journal and its key remain owned throughout.
    if (layers.height_replay_job &&
        layers.height_replay_job->phase == HeightReplayJob::Phase::Rejected &&
        !replay_worker_pending(*layers.height_replay_job))
        layers.height_replay_job.reset();
    if (layers.height_replay_job &&
        (!replay_job_matches(runtime, layers, *layers.height_replay_job) ||
         requested_options.total_residency_budget_bytes < layers.height_replay_job->real_budget)) {
        if (replay_worker_pending(*layers.height_replay_job)) {
            replay_private_report(runtime, out_report, GpuPaintPersistentHierarchyWorkingRuntimeStatus::Busy);
            return out_report.status;
        }
        layers.height_replay_job.reset();
    }
    if (options.page_native_height_fast_path) {
        const auto proof_status = qualify_accepted_height_independence(runtime, layers, wire, complete_wire_hash);
        if (proof_status != GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success) {
            if (proof_status == GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected)
                report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
            out_report = report;
            return fail(proof_status, out_report);
        }
        if (layers.height_replay_required) {
            if (layers.height_private_replay_worker) {
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::SourceStale, out_report);
            }
            if (!layers.height_replay_job)
                return replay_start(runtime, layers, wire, working_program, requested_options, out_report);
            return replay_dispatch(runtime, layers, out_report);
        }
    }
    // Apply once, after routing to the private worker with its own (smaller)
    // residency allowance. Non-default scratch budgets remain hard limits.
    if (options.page_native_height_fast_path && options.use_history_index &&
        options.scratch_budget_bytes == kGpuPaintWorkingScratchDefaultBytes &&
        (runtime.height_fast_drain_input_frozen || layers.height_private_replay_worker)) {
        options.scratch_budget_bytes = gpu_paint_height_scratch_budget(runtime.source.root_count,
            uint32_t(wire.roots.size()), uint32_t(wire.segments.size()), options.total_residency_budget_bytes);
        report.scratch_budget_bytes = options.scratch_budget_bytes;
    }
    // A checkpoint READY is not append-compatible with the uncompressed host
    // history it just materialized. Register the newest serial/hash above, but
    // deliberately leave CANDIDATE idle until the bridge rebases the retained
    // wire. This makes compaction an ordering requirement instead of a best-
    // effort optimization during uninterrupted input.
    if (runtime.checkpoint_wire_compaction_required) {
        report.status =
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
        report.applied_segment_count = runtime.ready.applied_segment_count;
        report.slice_base_segment_count = runtime.ready.applied_segment_count;
        report.slice_segment_count = 0u;
        report.continuation_pending = true;
        report.ready_prefix_published = true;
        report.checkpoint_wire_compaction_required = true;
        out_report = report;
        return report.status;
    }
    if (runtime.candidate.work_continuation_pending) {

        return dispatch_work_cursor_continuation(
            runtime, wire, working_program, options, out_report);
    }
    // A rearmed READY can hold many pages from prior committed strokes, but
    // its stroke prefix is empty. It is an immutable seed, not an archive
    // candidate for the new transaction. In particular, switching brush ->
    // height enables archive thresholds before the first height slice exists.
    // Checkpointing here would fail SourceNotReady (zero applied segments).
    // A compacted suffix cannot replay removed edits from the preceding stroke's
    // committed baseline. Materialize exact READY before selecting that parent,
    // including uniform root-only edits with no allocated child pages.
    const bool compacted_ready_needs_materialized_seed = runtime.wire_base_segment_count != 0u &&
        layers.shared_base_valid && shared_base_is_current_committed_baseline(runtime, layers);
    if (options.archive_page_checkpoints && runtime.ready.publication_verified &&
        runtime.ready.applied_segment_count != 0u &&
        !ready_is_current_committed_baseline(runtime, layers) &&
        (runtime.ready.cow_override_page_count >= options.archive_checkpoint_pages ||
         compacted_ready_needs_materialized_seed) &&
        // A zero page threshold can request a root-only checkpoint. Do not
        // checkpoint the empty child of that same archive again.
        (!layers.height_private_replay_worker || runtime.ready.cow_root_override_count != 0u ||
         runtime.ready.cow_override_page_count != 0u))
        runtime.cow_checkpoint_required = true;
    if (runtime.cow_checkpoint_required) {
        trace_layout_proof_checkpoint_units(runtime, layers, wire, update_serial, complete_wire_hash);

        return dispatch_cow_checkpoint(runtime, wire, working_program,
                                       update_serial, options, out_report, complete_wire_hash);
    }
    if (runtime.ready.publication_verified &&
        ready_page_layout_is_valid(runtime, &layers) &&
        !runtime.ready.continuation_pending &&
        runtime.ready.wire_base_segment_count ==
            runtime.wire_base_segment_count &&
        runtime.ready.update_serial == update_serial &&
        runtime.ready.applied_segment_count == wire.segments.size() &&
        runtime.ready.applied_wire_prefix_hash == complete_wire_hash) {
        report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
        report.root_count = runtime.source.root_count;
        report.page_capacity = runtime.ready.hierarchy.page_capacity;
        report.allocation_count = runtime.ready.hierarchy.allocation_count;
        report.cow_root_override_count = runtime.ready.cow_root_override_count;
        report.cow_root_override_capacity = runtime.ready.cow_root_override_capacity;
        report.cow_override_page_count = runtime.ready.cow_override_page_count;
        report.cow_override_page_capacity = runtime.ready.cow_override_page_capacity;
        report.cow_override_bytes = runtime.ready.cow_override_bytes;
        populate_working_evidence_report(report, runtime.ready);
        report.applied_segment_count = runtime.ready.applied_segment_count;
        out_report = report;
        return report.status;
    }

    // Normally each ping-pong delta advances from its own older exact prefix.
    // If that image cannot be resumed, seed only its small root metadata from
    // an immutable parent. Parent pages stay in place and are
    // addressed through a disjoint virtual-page range; no large seed copy is
    // performed on the drag path.
    const bool resume_candidate = candidate_prefix_is_current &&
        runtime.candidate.dispatch_evidence_word_capacity == dispatch_evidence_word_capacity &&
        cow_set_matches(runtime.candidate, runtime.source,
                        resume_base_page_capacity,
                        root_override_capacity, page_override_capacity);

    // A replay/reallocation starts another physical window. Its speculative
    // CPU accumulator can never be reused even if GL recycles a buffer name.
    if (!resume_candidate) layers.archive_prefetch.reset();
    else poll_archive_prefetch(runtime, layers);

    const auto immutable_seed_shape_compatible = [&](const auto& set) {
        return set.hierarchy.header_ssbo != 0u &&
            set.cow_override_ssbo != 0u && set.cow_override_tbo != 0u &&
            set.cow_initialized &&
            set.hierarchy.root_count == runtime.source.root_count &&
            set.cow_root_override_count <= set.cow_root_override_capacity &&
            set.cow_override_page_count <=
                set.cow_override_page_capacity;
    };
    const GpuPaintPersistentHierarchyWorkingGlSet* immutable_seed = nullptr;
    bool immutable_seed_is_committed_baseline = false;
    bool seed_parent_is_ready = false;
    const bool shared_base_is_committed_baseline =
        shared_base_is_current_committed_baseline(runtime, layers);
    if (!resume_candidate && options.use_history_index) {
        if (layers.shared_base_valid &&
            ((shared_base_is_committed_baseline && runtime.wire_base_segment_count == 0u) ||
             append_compatible_prefix(layers.shared_base)) &&
            immutable_seed_shape_compatible(layers.shared_base)) {
            // A committed baseline starts a new wire epoch. Its zeroed
            // per-stroke counters are intentional, not evidence of an
            // incompatible parent. Ordinary same-stroke shared bases still
            // take the append-prefix validation path above.
            immutable_seed = &layers.shared_base;
            immutable_seed_is_committed_baseline =
                shared_base_is_committed_baseline;
        } else if (!layers.shared_base_valid &&
                   ((runtime.wire_base_segment_count == 0u &&
                     ready_is_current_committed_baseline(runtime, layers)) ||
                    append_compatible_prefix(runtime.ready)) &&
                   immutable_seed_shape_compatible(runtime.ready)) {
            // A committed READY baseline belongs to the preceding stroke, so
            // its wire serial/count are deliberately unrelated to this new
            // append epoch. Its hierarchy root metadata is nevertheless the
            // exact immutable seed. The input history starts at zero below; only
            // the hierarchy bytes are shared into the new child COW layer.
            immutable_seed = &runtime.ready;
            seed_parent_is_ready = true;
            immutable_seed_is_committed_baseline =
                ready_is_current_committed_baseline(runtime, layers);
        }
    }
    if (!resume_candidate &&
        ((layers.shared_base_valid && immutable_seed == nullptr) ||
         (runtime.wire_base_segment_count != 0u && immutable_seed_is_committed_baseline))) {
        // A live parent must match this wire epoch, including root-only edits
        // retired from the suffix. Fail before allocation rather than replay
        // behind an older committed baseline or publish an incomplete delta.
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::SourceStale,
                    out_report);
    }
    const bool seed_shared_root_metadata = immutable_seed != nullptr;
    const bool seed_from_ready = resume_candidate ||
        seed_shared_root_metadata;
    const uint64_t candidate_base_page_capacity_64 = resume_candidate ?
        resume_base_page_capacity :
        (immutable_seed != nullptr ?
            static_cast<uint64_t>(source_page_capacity) +
                immutable_seed->cow_override_page_capacity :
            source_page_capacity);
    if (!cow_virtual_page_capacity_fits(candidate_base_page_capacity_64) ||
        !cow_virtual_page_capacity_fits(
            candidate_base_page_capacity_64 + page_override_capacity)) {
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::CowLayout;
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
            out_report);
    }
    const uint32_t candidate_base_page_capacity =
        static_cast<uint32_t>(candidate_base_page_capacity_64);
    page_capacity = candidate_base_page_capacity + page_override_capacity;
    // Once a host prefix has been compacted, committed source no longer
    // contains the materialized base represented by the suffix wire. Never
    // silently replay that suffix from Phase-0 if both READY seeds are lost.
    if (!seed_from_ready && runtime.wire_base_segment_count != 0u) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::SourceStale,
                    out_report);
    }
    const GpuPaintPersistentHierarchyWorkingGlSet* ready_seed =
        resume_candidate ? &runtime.candidate : immutable_seed;
    const bool seed_is_promoted_baseline =
        !resume_candidate && immutable_seed_is_committed_baseline;
    const CanonicalRebasePatch* canonical_seed_patch =
        seed_is_promoted_baseline ? possible_canonical_rebase : nullptr;
    if (seed_is_promoted_baseline &&
        !layers.promoted_page_semantic_valid &&
        (canonical_seed_patch == nullptr ||
         canonical_seed_patch->expected_base_page_capacity !=
             candidate_base_page_capacity ||
         canonical_seed_patch->target_identity !=
             layers.promoted_structural_identity)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::SourceStale,
                    out_report);
    }
    const uint32_t canonical_seed_root_count =
        canonical_seed_patch != nullptr ? static_cast<uint32_t>(
            canonical_seed_patch->root_facets.size()) : 0u;
    const uint32_t canonical_seed_page_count =
        canonical_seed_patch != nullptr ? static_cast<uint32_t>(
            canonical_seed_patch->pages.size()) : 0u;
    const uint32_t validation_seed_root_count =
        resume_candidate ? ready_seed->cow_root_override_count : 0u;
    const uint32_t validation_seed_page_count =
        resume_candidate ? ready_seed->cow_override_page_count : 0u;
    report.seeded_from_ready = seed_from_ready;
    report.resumed_inactive_ready = resume_candidate;
    report.cloned_ready_seed = seed_shared_root_metadata;
    report.seed_update_serial = ready_seed != nullptr ?
        ready_seed->update_serial : 0u;
    if (!resume_candidate && immutable_seed_is_committed_baseline &&
        !seed_parent_is_ready) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_lineage_seed"
                << " stroke_id=" << runtime.stroke_id
                << " result=shared_committed_baseline"
                << " update_serial=" << update_serial
                << " baseline_update_serial="
                << ready_seed->update_serial
                << " shared_generation=" << layers.generation
                << " baseline_cow_roots="
                << ready_seed->cow_root_override_count;
        });
    }
    const uint32_t applied_segment_count =
        options.use_history_index && ready_seed != nullptr &&
                !seed_is_promoted_baseline ?
            ready_seed->applied_segment_count : 0u;
    const uint32_t requested_segment_count =
        static_cast<uint32_t>(wire.segments.size());
    auto slice_caps = gpu_paint_working_slice_limits(
        wire, applied_segment_count, options, layers.page_cache != nullptr, brush_input_seal_is_current(runtime));
    // Batch mixed descriptors only for the immutable replay. Preserve
    // deliberately smaller configured quanta and the ordinary live-input path.
    const bool replay_batch = layers.height_private_replay_worker &&
        options.max_segments_per_continuation_slice >= 64u;
    const uint32_t height_root_cap = replay_batch ? kGpuPaintHeightReplayRoots : kGpuPaintHeightSingleRootSliceRoots;
    const uint64_t height_work_cap = replay_batch ? kGpuPaintHeightReplayWork : kGpuPaintHeightSingleRootSliceWork;
    GpuPaintHeightWorkSlice height_root_slice;
    if (options.page_native_height_fast_path && layers.page_cache) {
        height_root_slice = replay_batch ?
            gpu_paint_plan_height_replay_slice(wire, applied_segment_count) :
            gpu_paint_plan_height_single_root_slice(wire, applied_segment_count);
    }
    const bool height_single_root_slice = height_root_slice.segment_count != 0u;
    if (height_single_root_slice) {
        if (runtime.continuation_height_root_limit == 0u)
            runtime.continuation_height_root_limit = height_root_cap;
        slice_caps.normal = slice_caps.catch_up = height_root_slice.segment_count;
    } else if (replay_batch && height_root_window && applied_segment_count < requested_segment_count &&
               wire.segments[applied_segment_count].root_count > 1u) {
        // A multi-root packet above either scheduling limit is indivisible,
        // but falling back to a full catch-up batch here can also pull in
        // dozens of expensive boundary packets and overflow the fitted queue.
        slice_caps.normal = slice_caps.catch_up = 1u;
    }
    auto& active_slice_limit = height_single_root_slice ?
        runtime.continuation_height_root_limit : runtime.continuation_segment_batch_limit;
    uint32_t adaptive_slice_ceiling = slice_caps.normal;
    if (options.page_native_height_fast_path)
        adaptive_slice_ceiling = std::max(slice_caps.normal,
                                          slice_caps.catch_up);
    if (options.page_native_height_fast_path && ready_seed != nullptr &&
        ready_seed->cow_override_page_capacity != 0u &&
        ready_seed->cow_override_page_count <=
            ready_seed->cow_override_page_capacity &&
        ready_seed->cow_override_page_capacity -
                ready_seed->cow_override_page_count <
            ready_seed->cow_override_page_capacity / 4u)
        adaptive_slice_ceiling = slice_caps.normal;
    const uint32_t configured_slice_limit = std::max<uint32_t>(1u,
        std::min(active_slice_limit,
                 adaptive_slice_ceiling));
    uint32_t slice_limit = configured_slice_limit;
    if (options.page_native_height_fast_path && resume_candidate &&
        layers.height_pages_per_segment != 0u &&
        ready_seed->cow_override_page_count < ready_seed->cow_override_page_capacity) {
        const uint64_t remaining = ready_seed->cow_override_page_capacity - ready_seed->cow_override_page_count;
        // Recent density is only a scheduling estimate. Keep 2x headroom;
        // shader overflow/WORK receipts remain the correctness boundaries.
        slice_limit = std::min(slice_limit, static_cast<uint32_t>(std::max<uint64_t>(
            1u, remaining / (uint64_t(layers.height_pages_per_segment) * 2u))));
    }
    const bool ready_prefix_is_same_epoch =
        runtime.ready.publication_verified &&
        !runtime.ready.dispatch_pending &&
        runtime.ready.wire_base_segment_count ==
            runtime.wire_base_segment_count &&
        runtime.ready.target_state == wire.target_state &&
        runtime.ready.applied_segment_count != 0u &&
        runtime.ready.applied_segment_count <= requested_segment_count;
    if (resume_candidate && ready_prefix_is_same_epoch &&
        runtime.ready.applied_segment_count >= applied_segment_count &&
        applied_segment_count < requested_segment_count) {
        // The two immutable ping-pong deltas may finish at different times.
        // Resuming the older delta with only the normal quantum can therefore
        // produce a valid-but-older prefix than the READY image currently used
        // by the renderer. Catch up through READY and, when possible, advance
        // one segment beyond it in the same dispatch. This remains bounded by
        // the configured per-dispatch maximum, so a very stale candidate is
        // recovered over hidden slices without creating an unbounded compute
        // spike on the drag thread. The epoch metadata is sufficient here:
        // accepted wires are append-only and their complete hash is validated
        // above before either READY or CANDIDATE can enter this path.
        slice_limit = gpu_paint_persistent_hierarchy_catch_up_slice_limit(
            requested_segment_count, applied_segment_count, runtime.ready.applied_segment_count,
            slice_caps.normal, slice_caps.catch_up, active_slice_limit);
        if (slice_limit > configured_slice_limit) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_catch_up_plan"
                    << " stroke_id=" << runtime.stroke_id
                    << " seed_prefix=" << applied_segment_count
                    << " ready_prefix=" << runtime.ready.applied_segment_count
                    << " requested_prefix=" << requested_segment_count
                    << " selected_segment_count=" << slice_limit
                    << " adaptive_limit=" << active_slice_limit;
            });
        }
    }
    auto continuation_slice =
        gpu_paint_plan_persistent_hierarchy_continuation_slice(
            requested_segment_count, applied_segment_count, slice_limit);
    if (!continuation_slice.valid) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }
    uint32_t target_segment_count = continuation_slice.target_segment_count;
    if (height_root_window) {
        const uint32_t planned_end = target_segment_count;
        const uint32_t previous_capacity = options.frontier_capacity;
        target_segment_count = gpu_paint_bound_height_slice(
            wire, applied_segment_count, planned_end, options.frontier_capacity);
        if (target_segment_count <= applied_segment_count) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
        }
        continuation_slice.target_segment_count = target_segment_count;
        continuation_slice.continuation_pending = target_segment_count < requested_segment_count;
        report.frontier_capacity = options.frontier_capacity;
        if (planned_end != target_segment_count || previous_capacity != options.frontier_capacity)
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_height_frontier_fit stroke_id=" << runtime.stroke_id
                    << " applied=" << applied_segment_count << " planned_end=" << planned_end
                    << " selected_end=" << target_segment_count << " previous_capacity=" << previous_capacity
                    << " frontier_capacity=" << options.frontier_capacity;
            });
    }
    const uint32_t proposed_slice_segment_count = target_segment_count - applied_segment_count;
    bool brush_batch_reduced = false;
    bool ordered_brush_batch = false;
    if (options.use_history_index) {
        try {
            const uint64_t plan_started_us = PaintProfiling::timestamp_us();
            const auto brush_batch = gpu_paint_plan_brush_facet_batch(
                wire, applied_segment_count, target_segment_count, runtime.source.root_count,
                options.use_incremental_history_index && seed_from_ready ?
                    GpuPaintBrushBatchSemantics::Adaptive64 :
                    GpuPaintBrushBatchSemantics::IndependentFacets);
            if (!brush_batch.valid) {
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
            }
            ordered_brush_batch = brush_batch.ordered_predicates;
            if (brush_batch.target_segment_count < target_segment_count) {
                brush_batch_reduced = true;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_brush_facet_batch_plan"
                        << " stroke_id=" << runtime.stroke_id
                        << " policy=" << (ordered_brush_batch ? "ordered_predicates64_v1" : "ordered_facet_steps_v1")
                        << " applied_segment_count=" << applied_segment_count
                        << " proposed_target_segment_count=" << target_segment_count
                        << " selected_target_segment_count=" << brush_batch.target_segment_count
                        << " conflicting_facet=" << brush_batch.conflicting_facet
                        << " inspected_roots=" << brush_batch.inspected_root_count
                        << " workspace_payload_bytes=" << brush_batch.workspace_payload_bytes
                        << " adaptive_segment_limit=" << active_slice_limit
                        << " plan_wall_us=" << (PaintProfiling::timestamp_us() - plan_started_us);
                });
                target_segment_count = brush_batch.target_segment_count;
                continuation_slice.target_segment_count = target_segment_count;
                continuation_slice.continuation_pending = target_segment_count < requested_segment_count;
            }
        } catch (const std::bad_alloc&) {
            gpu_paint_log_host_memory_rejection("brush_facet_batch", runtime.stroke_id);
            report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
        }
    }
    uint32_t next_unit_required_blocks = 0u;
    uint32_t next_unit_pin_limit = 0u;
    bool next_unit_dependency_complete = !layers.page_cache;
    uint32_t next_unit_retained_blocks = 0u;
    uint32_t next_unit_draw_reserve_blocks = 0u;
    uintptr_t next_unit_archive_id = 0u;
    uint64_t next_unit_archive_revision = 0u, next_unit_generation = 0u;
    if (layers.page_cache) try {
        const uint32_t requested_slice_segments = target_segment_count - applied_segment_count;
        // The largest pinnable prefix depends on *this* archive and retained
        // pins. Re-probe it on the next height dispatch. A cache boundary must
        // not overwrite the independent GPU time/overflow limit.
        uint32_t local_pin_limit = requested_slice_segments;
        auto& pin_limit = options.page_native_height_fast_path ? local_pin_limit : active_slice_limit;
        uint32_t reductions = 0u;
        uint32_t pin_prefix_probes = 0u;
        uint32_t pin_prefix_selected = 0u;
        uint64_t pin_prefix_probe_us = 0u;
        std::vector<uint32_t> facets;
        bool pinned = false;
        for (;;) {
            facets.clear();
            for (uint32_t i = applied_segment_count; i < target_segment_count; ++i) {
                const auto& segment = wire.segments[i];
                if (!visit_working_facet_roots(wire, segment,
                        [&](uint32_t root, uint32_t) {
                            const uint32_t facet = wire.roots[root].facet_id;
                            if (facet >= runtime.source.root_count) return false;
                            facets.push_back(facet);
                            return true;
                        })) {
                    out_report = report;
                    return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
                }
            }
            pinned = layers.page_cache->pin_roots(facets);
            if (pinned) break;
            if (layers.page_cache->failed) {
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed, out_report);
            }
            // A completed read-only prefix has no child pointer into this
            // archive. It needs neither a new checkpoint nor retained pins.
            // Never apply this while any receipt/WORK cursor is still in flight.
            if (layers.page_cache->pinned_block_count() != 0u &&
                !runtime.ready.dispatch_pending && !runtime.candidate.dispatch_pending &&
                !runtime.ready.work_continuation_pending && !runtime.candidate.work_continuation_pending &&
                runtime.ready.cow_root_override_count == 0u && runtime.candidate.cow_root_override_count == 0u) {
                const size_t retired_pins = layers.page_cache->pinned_block_count();
                layers.page_cache->clear_pins();
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_cache_backpressure stroke_id=" << runtime.stroke_id
                        << " action=release_read_only_pins retired_blocks=" << retired_pins
                        << " archive_revision=" << layers.page_cache->archive->revision
                        << " applied_segment_count=" << applied_segment_count;
                });
                continue; // At most once: pins are now empty.
            }
            const uint32_t current_slice_segments = target_segment_count - applied_segment_count;
            if (current_slice_segments <= 1u) break;
            if ((options.page_native_height_fast_path ||
                    (options.use_history_index && options.use_incremental_history_index &&
                     seed_from_ready &&
                      (wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::Brush) ||
                       wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::RegionCells)))) &&
                layers.page_cache->last_pin_required_blocks > layers.page_cache->pin_limit_blocks()) {
                const uint64_t probe_started_us = PaintProfiling::timestamp_us();
                // The rejected prefix above validated every descriptor/root
                // span. Probes inspect only that prefix and immutable directory
                // metadata, including all retained pins; no GL call or unpin.
                const auto plan = gpu_paint_plan_maximum_page_pin_prefix(
                    current_slice_segments, [&](uint32_t segments) {
                        facets.clear();
                        for (uint32_t i = applied_segment_count;
                             i < applied_segment_count + segments; ++i) {
                            const auto& segment = wire.segments[i];
                            if (!visit_working_facet_roots(wire, segment,
                                    [&](uint32_t root, uint32_t) {
                                        facets.push_back(wire.roots[root].facet_id);
                                        return true;
                                    }))
                                return false;
                        }
                        return layers.page_cache->required_pin_blocks(facets) <=
                            layers.page_cache->pin_limit_blocks();
                    });
                pin_prefix_probe_us += PaintProfiling::timestamp_us() - probe_started_us;
                pin_prefix_probes += plan.probes;
                pin_prefix_selected = plan.segments;
                pin_limit = std::max(1u, plan.segments);
                continuation_slice = gpu_paint_plan_persistent_hierarchy_continuation_slice(
                    requested_segment_count, applied_segment_count, pin_limit);
                target_segment_count = continuation_slice.target_segment_count;
                ++reductions;
                // Revalidate/ensure the selected prefix through actual pin
                // admission. Zero retains the old singleton/checkpoint path.
                continue;
            }
            // A rejected pin set performs no GL uploads. Search the smaller
            // prefix here; yielding a frame per halving turned ordinary cache
            // pressure into hundreds of delayed dispatches on a small mesh.
            pin_limit = std::max(1u, current_slice_segments / 2u);
            continuation_slice = gpu_paint_plan_persistent_hierarchy_continuation_slice(
                requested_segment_count, applied_segment_count, pin_limit);
            target_segment_count = continuation_slice.target_segment_count;
            ++reductions;
        }
        if (reductions != 0u || !pinned) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_cache_backpressure stroke_id=" << runtime.stroke_id
                    << " requested_slice_segments=" << requested_slice_segments
                    << " slice_segments=" << target_segment_count - applied_segment_count
                    << " reductions=" << reductions
                    << " prefix_policy=" << (pin_prefix_probes ?
                        (options.page_native_height_fast_path ? "maximum_height_pin_prefix_v1" :
                         wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::RegionCells) ?
                             "maximum_region_pin_prefix_v1" : "maximum_ordered_brush_pin_prefix_v1") : "halving_v1")
                    << " pin_prefix_probes=" << pin_prefix_probes
                    << " pin_prefix_selected=" << pin_prefix_selected
                    << " pin_prefix_probe_us=" << pin_prefix_probe_us
                    << " required_blocks=" << layers.page_cache->last_pin_required_blocks
                    << " unit_blocks=" << layers.page_cache->required_pin_blocks(facets, false)
                    << " retained_blocks=" << layers.page_cache->pinned_block_count()
                    << " unit_roots=" << facets.size()
                    << " archive_revision=" << layers.page_cache->archive->revision
                    << " pin_limit_blocks=" << layers.page_cache->pin_limit_blocks()
                    << " draw_reserve_blocks=" << layers.page_cache->draw_reserve_blocks
                    << " action=" << (pinned ? "admitted_reduced_slice" :
                        runtime.ready.cow_root_override_count != 0u ? "checkpoint" : "reject_single_unit")
                    << " failure_class=" << (pinned ? "none" :
                        layers.page_cache->required_pin_blocks(facets, false) > layers.page_cache->pin_limit_blocks() ?
                            "unit_exceeds_cache_contract" : "retained_window_pressure");
                if (!pinned && options.page_native_height_fast_path &&
                    wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::HeightRange) &&
                    layers.page_cache->last_pin_required_blocks > layers.page_cache->pin_limit_blocks()) {
                    // Rejected admission leaves pins unchanged; these are metadata sets, not a safe-unpin proof.
                    log << " schema=1 observation_only=1 sampling=rejected_selected_prefix"
                        << " operation=height_range dependency_basis=archive_root_metadata_only"
                        << " runtime_id=" << reinterpret_cast<uintptr_t>(&runtime)
                        << " runtime_incarnation=" << runtime.observation_incarnation
                        << " archive_id=" << reinterpret_cast<uintptr_t>(layers.page_cache->archive.get())
                        << " generation=" << layers.generation
                        << " allocator_epoch=" << runtime.source.allocator_epoch
                        << " update_serial=" << update_serial
                        << " wire_hash=" << runtime.latest_requested_wire_hash
                        << " wire_base=" << runtime.wire_base_segment_count
                        << " applied=" << applied_segment_count << " target=" << target_segment_count
                        << " ready_dispatch_pending=" << runtime.ready.dispatch_pending
                        << " candidate_dispatch_pending=" << runtime.candidate.dispatch_pending
                        << " ready_work_continuation_pending=" << runtime.ready.work_continuation_pending
                        << " candidate_work_continuation_pending=" << runtime.candidate.work_continuation_pending
                        << " ready_cow_roots=" << runtime.ready.cow_root_override_count
                        << " candidate_cow_roots=" << runtime.candidate.cow_root_override_count
                        << " closure_complete=unknown safe_unpin_blocks=unknown compute_exact_read_blocks=unknown"
                        << " cow_future_blocks=unknown work_future_blocks=unknown draw_future_blocks=unknown rollback_blocks=unknown";
                }
            });
        }
        if (!pinned) {
            if (runtime.ready.cow_root_override_count != 0u) {
                runtime.cow_checkpoint_required = true;
                runtime.checkpoint_admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::PageCachePins;
            } else {
                report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::PageCachePins;
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
            }
            report.continuation_pending = true;
            report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
            out_report = report;
            return report.status;
        }
        // A Brush descriptor is indivisible: include ALL of its actual facet
        // roots, plus retained pins. A larger packet may still be reduced by
        // ordinary pin-prefix admission; this never authorizes unpinning.
        if ((options.page_native_height_fast_path || brush_private_drain_supported) &&
            options.archive_page_checkpoints && target_segment_count < requested_segment_count) {
            const auto& next = wire.segments[target_segment_count];
            facets.clear();
            if (!visit_working_facet_roots(wire, next,
                    [&](uint32_t root, uint32_t) {
                        const uint32_t facet = wire.roots[root].facet_id;
                        if (facet >= runtime.source.root_count) return false;
                        facets.push_back(facet);
                        return true;
                    })) {
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
            }
            const size_t required = layers.page_cache->required_pin_blocks(facets);
            next_unit_required_blocks = static_cast<uint32_t>(std::min<size_t>(required, UINT32_MAX));
            next_unit_pin_limit = layers.page_cache->pin_limit_blocks();
            next_unit_dependency_complete = true;
            next_unit_retained_blocks = static_cast<uint32_t>(layers.page_cache->pinned_block_count());
            next_unit_archive_id = reinterpret_cast<uintptr_t>(layers.page_cache->archive.get());
            next_unit_archive_revision = layers.page_cache->archive->revision;
            next_unit_generation = layers.generation;
            next_unit_draw_reserve_blocks = layers.page_cache->draw_reserve_blocks;
        }
    } catch (const std::bad_alloc&) {
        gpu_paint_log_host_memory_rejection("page_cache_admission", runtime.stroke_id);
        report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
    }
    if (height_single_root_slice) {
        PaintProfiling::log_info([&](auto& log) {
            const auto& last = wire.segments[target_segment_count - 1u];
            const uint32_t roots = last.root_offset - wire.segments[applied_segment_count].root_offset + last.root_count;
            const auto actual = height_root_slice.segment_count == target_segment_count - applied_segment_count ?
                height_root_slice : (replay_batch ?
                    gpu_paint_plan_height_replay_slice(wire, applied_segment_count, roots) :
                    gpu_paint_plan_height_single_root_slice(wire, applied_segment_count, roots));
            log << "phase=gpu_paint_height_root_dispatch stroke_id=" << runtime.stroke_id
                << " update_serial=" << update_serial
                << " result=pin_admitted_slice"
                << " scheduling_policy=" << (replay_batch ? "height_replay_work_bounded_v1" : "height_single_root_work_bounded_v1")
                << " selected_segments=" << actual.segment_count
                << " selected_roots=" << actual.root_count
                << " estimated_work=" << actual.estimated_work
                << " root_cap=" << height_root_cap
                << " work_cap=" << height_work_cap
                << " oversized_single_root=" << (actual.root_count == 1u &&
                    actual.estimated_work > height_work_cap ? 1 : 0)
                << " pressure_root_limit=" << runtime.continuation_height_root_limit
                << " required_blocks=" << layers.page_cache->last_pin_required_blocks
                << " pin_limit_blocks=" << layers.page_cache->pin_limit_blocks();
        });
    }
    if (slice_caps.single_root_brush &&
        (applied_segment_count == 0u || runtime.publication_serial % 64u == 0u)) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_brush_root_dispatch"
                << " stroke_id=" << runtime.stroke_id << " update_serial=" << update_serial
                << " scheduling_policy=paged_brush_root_quantum_v1"
                << " working_abi=" << kGpuPaintPersistentHierarchyWorkingAbiVersion
                << " history_traversal_policy="
                << (options.use_history_index && options.use_incremental_history_index ?
                        "facet_chain_incremental_v1" : "legacy_incremental_linear")
                << " target_state=" << wire.target_state
                << " wire_base=" << runtime.wire_base_segment_count
                << " seed_prefix=" << applied_segment_count
                << " ready_prefix=" << runtime.ready.applied_segment_count
                << " requested_prefix=" << requested_segment_count
                << " normal_limit=" << slice_caps.normal << " catch_up_limit=" << slice_caps.catch_up
                << " adaptive_limit=" << runtime.continuation_segment_batch_limit
                << " selected_roots=" << target_segment_count - applied_segment_count;
        });
    }
    uint64_t target_wire_hash = 0u;
    if (!runtime_wire_prefix_hash(
            wire, target_segment_count, target_wire_hash)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }
    const auto& target_descriptor = wire.segments[target_segment_count - 1u];
    const uint64_t target_root_count_64 =
        static_cast<uint64_t>(target_descriptor.root_offset) +
        target_descriptor.root_count;
    if (target_root_count_64 > wire.roots.size() ||
        target_root_count_64 > std::numeric_limits<uint32_t>::max()) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }
    const uint32_t target_root_count =
        static_cast<uint32_t>(target_root_count_64);
    report.requested_segment_count = requested_segment_count;
    report.applied_segment_count = target_segment_count;
    report.slice_base_segment_count = applied_segment_count;
    report.slice_segment_count = target_segment_count - applied_segment_count;
    report.continuation_pending = continuation_slice.continuation_pending;
    report.continuation_pause_count = runtime.continuation_pause_count;
    uint64_t cow_override_bytes = 0u;
    uint64_t one_image_bytes = 0u;
    uint64_t candidate_evidence_bytes = 0u;
    uint64_t ready_evidence_bytes = 0u;
    ScratchCapacityPlan amortized_scratch;
    ScratchCapacityPlan exact_scratch;
    // Before this stroke publishes anything, READY can still be the prior
    // committed value. It will become the immutable parent at first publish;
    // reserve both child windows beside that actual retained owner now.
    const bool committed_seed_startup = seed_is_promoted_baseline &&
        seed_parent_is_ready && !resume_candidate &&
        !layers.shared_base_valid && !runtime.candidate.dispatch_pending &&
        runtime.wire_base_segment_count == 0u && applied_segment_count == 0u &&
        runtime.ready.applied_segment_count == 0u &&
        ready_is_current_committed_baseline(runtime, layers);
    // Re-entry seeds the same immutable predecessor directly in shared_base,
    // with an empty READY child. Its large parent root list is not a lower
    // bound for this new stroke's private frontier/COW window. Preserve both
    // the parent and the seed READY while resizing only unused child reserves.
    const bool shared_committed_seed_startup = seed_is_promoted_baseline &&
        !seed_parent_is_ready && shared_base_is_committed_baseline &&
        !resume_candidate && !runtime.candidate.dispatch_pending &&
        runtime.wire_base_segment_count == 0u && applied_segment_count == 0u &&
        layers.ready_uses_shared_base &&
        runtime.ready.update_serial == 0u &&
        runtime.ready.applied_segment_count == 0u &&
        runtime.ready.cow_root_override_count == 0u &&
        runtime.ready.cow_override_page_count == 0u;
    const bool retain_committed_seed =
        committed_seed_startup || shared_committed_seed_startup;
    // A completed archive checkpoint is the exact current-stroke prefix, not
    // a committed rollback baseline. Its READY child contains no local links;
    // an oversized carried preference may therefore shrink without discarding
    // any paint. Keep both READY metadata and the parent cache throughout retry,
    // including after wire compaction has advanced the append epoch.
    // A newer private candidate does not make the archived READY reclaimable
    // again. Qualify that archive independently from idle startup resizing.
    const bool ready_is_archived_prefix = options.page_native_fast_path &&
        layers.page_cache && !layers.page_cache_borrowed &&
        layers.shared_base_valid && layers.ready_uses_shared_base &&
        !layers.shared_base_is_committed_baseline &&
        ready_page_layout_is_valid(runtime, &layers) &&
        !runtime.ready.work_continuation_pending &&
        runtime.ready.cow_root_override_count == 0u && runtime.ready.cow_override_page_count == 0u &&
        runtime.ready.wire_base_segment_count == runtime.wire_base_segment_count &&
        runtime.ready.applied_segment_count == layers.shared_base.applied_segment_count &&
        runtime.ready.applied_wire_prefix_hash == layers.shared_base.applied_wire_prefix_hash;
    const bool empty_archive_resume = ready_is_archived_prefix &&
        !resume_candidate && immutable_seed == &layers.shared_base &&
        !runtime.candidate.dispatch_pending && !runtime.candidate.work_continuation_pending &&
        runtime.candidate.cow_root_override_count == 0u && runtime.candidate.cow_override_page_count == 0u &&
        runtime.ready.applied_segment_count == applied_segment_count;
    if (!cow_override_layout_bytes(
            runtime.source.root_count, root_override_capacity,
            page_override_capacity, cow_override_bytes) ||
        cow_override_bytes > std::numeric_limits<uint64_t>::max() -
            sizeof(GpuPaintPersistentHierarchyGpuHeader)) {
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::CowLayout;
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report);
    }
    one_image_bytes = cow_override_bytes +
        sizeof(GpuPaintPersistentHierarchyGpuHeader);
    if (!working_evidence_bytes(dispatch_evidence_word_capacity,
                       candidate_evidence_bytes) ||
        !working_evidence_bytes(dispatch_evidence_word_capacity,
                       ready_evidence_bytes)) {
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::PageEvidenceLayout;
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report);
    }
    if (!planned_scratch_capacity(
            runtime, wire, options, target_segment_count, target_root_count,
            false, amortized_scratch) ||
        !planned_scratch_capacity(
            runtime, wire, options, target_segment_count, target_root_count,
            true, exact_scratch)) {
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchLayout;
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report);
    }
    uint64_t phase0_owner_bytes = runtime.source.owner_resident_bytes;
    if (layers.archive_prefetch &&
        !checked_add_u64(layers.archive_prefetch->bytes, phase0_owner_bytes)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
    }
    uint64_t shared_base_evidence_bytes = 0u;
    uint64_t shared_base_resident_bytes = 0u;
    const auto* retained_base = layers.shared_base_valid ? &layers.shared_base :
        (committed_seed_startup ? &runtime.ready : nullptr);
    if (retained_base != nullptr) {
        if (!working_evidence_bytes(retained_base->dispatch_evidence_word_capacity,
                                    shared_base_evidence_bytes) ||
            retained_base->hierarchy.resident_bytes >
                std::numeric_limits<uint64_t>::max() -
                    shared_base_evidence_bytes) {
            report.admission_reason =
                GpuPaintPersistentHierarchyWorkingAdmissionReason::PageEvidenceLayout;
            out_report = report;
            return fail(
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                out_report);
        }
        shared_base_resident_bytes =
            retained_base->hierarchy.resident_bytes + shared_base_evidence_bytes;
    }
    uint64_t immutable_owner_bytes = 0u;
    // An owned archive cache is not owned by its scalar parent GL view. It
    // remains live through every COW/append retry and must be charged once.
    // A borrowed cache is already included in the source owner's residency.
    if (!gpu_paint_working_immutable_owner_bytes(phase0_owner_bytes,
            shared_base_resident_bytes,
            layers.page_cache ? layers.page_cache->resident_bytes : 0u,
            layers.page_cache_borrowed, immutable_owner_bytes)) {
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
            out_report);
    }
    // READY stays live while an older compatible inactive delta advances.
    // Its physical COW/evidence reserves can exceed that delta's selected
    // layout after queue shrink. The two planned images below cover only the
    // selected shape, so charge READY's positive excess beside the immutable
    // owner. Startup already counts a retained READY parent in full above.
    uint64_t ready_excess_residency_bytes = 0u;
    if (retained_base != &runtime.ready) {
        uint64_t actual_ready_bytes = runtime.ready.hierarchy.resident_bytes;
        uint64_t actual_ready_evidence_bytes = 0u;
        uint64_t planned_ready_bytes = one_image_bytes;
        if (!working_evidence_bytes(runtime.ready.dispatch_evidence_word_capacity,
                                    actual_ready_evidence_bytes) ||
            !checked_add_u64(actual_ready_evidence_bytes, actual_ready_bytes) ||
            !checked_add_u64(ready_evidence_bytes, planned_ready_bytes)) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
        }
        if (actual_ready_bytes > planned_ready_bytes) {
            ready_excess_residency_bytes = actual_ready_bytes - planned_ready_bytes;
            if (!checked_add_u64(ready_excess_residency_bytes, immutable_owner_bytes)) {
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
            }
        }
    }
    report.phase0_owner_resident_bytes = phase0_owner_bytes;
    report.cow_root_override_capacity = root_override_capacity;
    report.cow_override_page_capacity = page_override_capacity;
    report.cow_override_bytes = cow_override_bytes;
    const bool height_reservation = height_root_window && options.page_native_height_fast_path &&
        (layers.height_private_replay_worker || runtime.height_fast_drain_input_frozen) &&
        options.use_history_index && options.use_incremental_history_index &&
        target_segment_count < requested_segment_count;
    if (height_reservation) {
        uint64_t image_peak = 0u;
        if (gpu_paint_persistent_hierarchy_working_admit_peak_residency(immutable_owner_bytes,
                one_image_bytes, ready_evidence_bytes, candidate_evidence_bytes, 0u,
                options.total_residency_budget_bytes, image_peak)) {
            const uint64_t available = std::min<uint64_t>(options.scratch_budget_bytes,
                options.total_residency_budget_bytes - image_peak);
            // An already over-budget resident queue still goes through the
            // existing idle-only retirement transaction. Respect an observed
            // traversal overflow floor even if a smaller window would fit.
            const bool can_resize = (runtime.frontier_capacity == 0u || exact_scratch.total_bytes <= available) &&
                !runtime.candidate.work_continuation_pending && !runtime.ready.work_continuation_pending &&
                !runtime.append_rebase_relocation_in_flight &&
                (layers.frontier_growth_stroke_id != runtime.stroke_id ||
                 layers.frontier_growth_slice_segment_count == 0u);
            const uint32_t packet_roots = target_root_count - wire.segments[applied_segment_count].root_offset;
            const uint32_t minimum = can_resize ? std::max(packet_roots, std::min(
                kGpuPaintHeightRangeRootsPerBatch, options.frontier_capacity / 4u)) : options.frontier_capacity;
            ScratchCapacityPlan reserved;
            if (plan_height_append_window(runtime, wire, options, target_segment_count, target_root_count,
                    minimum, available, std::min(ssbo_word_limit, address_word_limit) * sizeof(uint32_t),
                    exact_scratch, reserved)) {
                amortized_scratch = reserved;
                if (reserved.frontier_bytes < exact_scratch.frontier_bytes) {
                    options.frontier_capacity = uint32_t(reserved.frontier_bytes /
                        sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord));
                    runtime.frontier_capacity_hint = report.frontier_capacity = options.frontier_capacity;
                    exact_scratch.frontier_bytes = reserved.frontier_bytes;
                    if (!finish_scratch_plan(runtime, options, exact_scratch)) {
                        out_report = report;
                        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
                    }
                }
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_height_append_reserve stroke_id=" << runtime.stroke_id
                        << " target_segments=" << target_segment_count
                        << " reserved_segments=" << reserved.segment_bytes / sizeof(wire.segments.front())
                        << " reserved_roots=" << reserved.root_bytes / sizeof(wire.roots.front())
                        << " frontier=" << options.frontier_capacity
                        << " scratch_bytes=" << reserved.total_bytes << " available_bytes=" << available;
                });
            }
        }
    }
    report.scratch_amortized_bytes = amortized_scratch.total_bytes;
    report.scratch_exact_bytes = exact_scratch.total_bytes;
    gpu_paint_persistent_hierarchy_working_admit_peak_residency(
        immutable_owner_bytes, one_image_bytes, ready_evidence_bytes,
        candidate_evidence_bytes, amortized_scratch.total_bytes,
        options.total_residency_budget_bytes,
        report.total_residency_amortized_bytes);
    gpu_paint_persistent_hierarchy_working_admit_peak_residency(
        immutable_owner_bytes, one_image_bytes, ready_evidence_bytes,
        candidate_evidence_bytes, exact_scratch.total_bytes,
        options.total_residency_budget_bytes,
        report.total_residency_exact_bytes);
    if (report.total_residency_amortized_bytes == 0u ||
        report.total_residency_exact_bytes == 0u) {
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchLayout;
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
            out_report);
    }
    const auto scratch_choice =
        gpu_paint_choose_persistent_hierarchy_scratch_growth(
            amortized_scratch.total_bytes, exact_scratch.total_bytes,
            options.scratch_budget_bytes,
            report.total_residency_amortized_bytes,
            report.total_residency_exact_bytes,
            options.total_residency_budget_bytes);
    const ScratchCapacityPlan* selected_scratch = nullptr;
    if (scratch_choice.policy ==
        GpuPaintPersistentHierarchyScratchGrowthPolicy::Amortized) {
        selected_scratch = &amortized_scratch;
    } else if (scratch_choice.policy ==
               GpuPaintPersistentHierarchyScratchGrowthPolicy::ExactFit) {
        selected_scratch = &exact_scratch;
        report.scratch_growth_exact_fit = true;
        report.scratch_growth_saved_bytes = scratch_choice.saved_scratch_bytes;
        ++runtime.scratch_exact_fit_count;
        report.scratch_exact_fit_count = runtime.scratch_exact_fit_count;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_scratch_growth_plan"
                << " stroke_id=" << runtime.stroke_id
                << " result=exact_fit"
                << " update_serial=" << update_serial
                << " requested_segment_count=" << requested_segment_count
                << " target_segment_count=" << target_segment_count
                << " amortized_scratch_bytes="
                << amortized_scratch.total_bytes
                << " exact_scratch_bytes=" << exact_scratch.total_bytes
                << " saved_scratch_bytes="
                << scratch_choice.saved_scratch_bytes
                << " scratch_budget_bytes="
                << options.scratch_budget_bytes
                << " amortized_residency_bytes="
                << report.total_residency_amortized_bytes
                << " exact_residency_bytes="
                << report.total_residency_exact_bytes
                << " residency_budget_bytes="
                << options.total_residency_budget_bytes
                << " exact_fit_count=" << runtime.scratch_exact_fit_count;
        });
    }

    report.scratch_append_migration_bytes = selected_scratch != nullptr ?
        selected_scratch->append_migration_bytes :
        exact_scratch.append_migration_bytes;

    if (selected_scratch == nullptr) {
        const bool scratch_pressure =
            exact_scratch.total_bytes > options.scratch_budget_bytes;
        if (decline_optional_root_growth(scratch_pressure ?
                GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget :
                GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget))
            return out_report.status;
        const auto pressure_reason = scratch_pressure ?
            GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget :
            GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget;
        report.admission_reason = pressure_reason;
        report.scratch_bytes = exact_scratch.total_bytes;
        report.total_residency_bytes =
            report.total_residency_exact_bytes;
        report.scratch_budget_exceeded = scratch_pressure;
        report.residency_budget_exceeded =
            !scratch_pressure && report.total_residency_exact_bytes != 0u &&
            report.total_residency_exact_bytes >
                options.total_residency_budget_bytes;

        // Frozen input may retain a validated newer prefix privately.
        // resume_candidate already proves its wire hash, current parent
        // generation and exact COW layout. Total residency pressure must also
        // preserve that Brush work instead of checkpointing the older READY.
        const bool private_height_prefix = options.page_native_height_fast_path &&
            runtime.height_fast_drain_adaptive_batching && runtime.height_fast_drain_input_frozen &&
            wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::HeightRange);
        const bool private_brush_prefix = brush_wire_matches_seal(runtime, wire, complete_wire_hash);
        const bool private_sealed_prefix = resume_candidate && (private_height_prefix || private_brush_prefix) &&
            runtime.candidate.continuation_pending && !runtime.candidate.cow_checkpoint_candidate &&
            runtime.candidate.applied_segment_count > runtime.ready.applied_segment_count;
        if (scratch_pressure || (private_sealed_prefix && private_brush_prefix)) {
            // Retire only idle traversal queues; retain both COW images and
            // accepted append/history storage throughout this recovery.
            const bool idle = !runtime.ready.dispatch_pending && !runtime.candidate.dispatch_pending &&
                !runtime.ready.work_continuation_pending && !runtime.candidate.work_continuation_pending &&
                !runtime.append_rebase_relocation_in_flight &&
                (!resume_candidate || (append_compatible_prefix(runtime.ready) &&
                    (runtime.ready.applied_segment_count >= runtime.candidate.applied_segment_count ||
                     private_sealed_prefix)));
            // A WORK cursor owns its traversal buffers until exact continuation
            // completes. Never discard it merely to make byte admission pass.
            if (!idle) {
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
            }
            const uint32_t old_frontier = options.frontier_capacity;
            const uint32_t old_uploaded = runtime.uploaded_root_count;
            const size_t old_history_nodes = runtime.history_node_segment.size();
            const uint64_t retired = release_idle_frontier_and_patch(runtime);
            report.checkpoint_retired_scratch_bytes = retired;
            layers.archive_prefetch.reset();
            // An idle append-compatible ping-pong delta is an exact local
            // prefix, even when READY is newer. Keep it beside READY and the
            // shared parent; replaying from a zero-prefix parent after every
            // queue trim can otherwise repeat forever without advancing.
            uint32_t retry_slice = target_segment_count - applied_segment_count;
            ScratchCapacityPlan retry_scratch;
            uint64_t retry_peak = 0u;
            uint32_t selected_frontier = 0u;
            uint32_t lookahead_segment_count = 0u;
            uint32_t lookahead_root_count = 0u;
            uint32_t lookahead_frontier = 0u;
            uint64_t lookahead_minimum_scratch_bytes = 0u;
            uint64_t lookahead_append_migration_bytes = 0u;
            bool lookahead_selected = false;
            const uint32_t demand_slice = layers.frontier_growth_stroke_id == runtime.stroke_id ?
                layers.frontier_growth_slice_segment_count : 0u;
            for (;;) {
                const uint32_t retry_target = applied_segment_count + retry_slice;
                const auto& last = wire.segments[retry_target - 1u];
                const uint64_t root_count = uint64_t(last.root_offset) + last.root_count;
                uint32_t new_roots = 0u;
                if (root_count > wire.roots.size() || root_count > UINT32_MAX ||
                    !gpu_paint_working_new_slice_root_count(wire, applied_segment_count, retry_target, new_roots)) {
                    out_report = report;
                    return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
                }
                uint32_t frontier_predicates = new_roots;
                if (wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::RegionCells)) {
                    frontier_predicates = 0u;
                    for (uint32_t index = applied_segment_count; index < retry_target; ++index) {
                        if (!visit_working_facet_roots(wire, wire.segments[index],
                                [&](uint32_t, uint32_t) {
                                    if (frontier_predicates == UINT32_MAX) return false;
                                    ++frontier_predicates;
                                    return true;
                                })) {
                            out_report = report;
                            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
                        }
                    }
                }
                const uint32_t minimum_frontier = std::max(1u, std::min(runtime.source.root_count, frontier_predicates));
                auto retry_options = options;
                retry_options.frontier_capacity = minimum_frontier;
                uint64_t minimum_peak = 0u;
                const bool planned = planned_scratch_capacity(runtime, wire, retry_options, retry_target,
                    uint32_t(root_count), true, retry_scratch) &&
                    gpu_paint_persistent_hierarchy_working_admit_peak_residency(immutable_owner_bytes,
                        one_image_bytes, ready_evidence_bytes, candidate_evidence_bytes,
                        retry_scratch.total_bytes, UINT64_MAX, minimum_peak);
                if (planned && retry_scratch.total_bytes <= options.scratch_budget_bytes &&
                    minimum_peak <= options.total_residency_budget_bytes) {
                    constexpr uint64_t entry_bytes =
                        2u * sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
                    const uint64_t fit = uint64_t(minimum_frontier) + std::min(
                        (options.scratch_budget_bytes - retry_scratch.total_bytes) / entry_bytes,
                        (options.total_residency_budget_bytes - minimum_peak) / entry_bytes);
                    uint32_t frontier = uint32_t(std::min<uint64_t>(old_frontier, fit));
                    // Preserve observed overflow demand unless the packet
                    // shrank. Unqualified hints, including +16B at slice=1,
                    // may shrink by even one queue entry.
                    if (frontier >= minimum_frontier && (frontier == old_frontier ||
                            demand_slice == 0u || retry_slice < demand_slice)) {
                        // Frozen height reserves bounded append windows on retry.
                        // For Brush leave room for its exact fixed inputs
                        // before fitting the queues to today's short suffix;
                        // otherwise every small append can trim/reallocate both
                        // queues again. Full pending patches are conservative,
                        // and the queue minimum remains this dispatch's work.
                        // This optional lookahead never rejects current work.
                        // Later amortized growth/COW shape changes still pass
                        // ordinary admission and may need another recovery.
                        if (wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::Brush) &&
                            requested_segment_count > retry_target) {
                            const auto& last_accepted = wire.segments.back();
                            const uint64_t accepted_roots = uint64_t(last_accepted.root_offset) + last_accepted.root_count;
                            if (accepted_roots <= wire.roots.size() && accepted_roots <= UINT32_MAX) {
                                ScratchCapacityPlan future_scratch;
                                uint64_t future_peak = 0u;
                                lookahead_segment_count = requested_segment_count;
                                lookahead_root_count = uint32_t(accepted_roots);
                                const bool future_planned = planned_scratch_capacity(runtime, wire, retry_options,
                                        requested_segment_count, lookahead_root_count, true, future_scratch) &&
                                    gpu_paint_persistent_hierarchy_working_admit_peak_residency(immutable_owner_bytes,
                                        one_image_bytes, ready_evidence_bytes, candidate_evidence_bytes,
                                        future_scratch.total_bytes, UINT64_MAX, future_peak);
                                lookahead_minimum_scratch_bytes = future_scratch.total_bytes;
                                lookahead_append_migration_bytes = future_scratch.append_migration_bytes;
                                if (future_planned && future_scratch.total_bytes <= options.scratch_budget_bytes &&
                                    future_peak <= options.total_residency_budget_bytes) {
                                    const uint64_t future_fit = uint64_t(minimum_frontier) + std::min(
                                        (options.scratch_budget_bytes - future_scratch.total_bytes) / entry_bytes,
                                        (options.total_residency_budget_bytes - future_peak) / entry_bytes);
                                    lookahead_frontier = uint32_t(std::min<uint64_t>(frontier, future_fit));
                                    if (lookahead_frontier >= minimum_frontier && (lookahead_frontier == old_frontier ||
                                            demand_slice == 0u || retry_slice < demand_slice)) {
                                        lookahead_selected = lookahead_frontier < frontier;
                                        frontier = lookahead_frontier;
                                    }
                                }
                            }
                        }
                        selected_frontier = frontier;
                        retry_scratch.total_bytes += uint64_t(frontier - minimum_frontier) * entry_bytes;
                        retry_peak = minimum_peak + uint64_t(frontier - minimum_frontier) * entry_bytes;
                        break;
                    }
                }
                if (retry_slice <= 1u) break;
                retry_slice = std::max(1u, retry_slice / 2u);
            }
            if (selected_frontier != 0u) {
                runtime.frontier_capacity_hint = selected_frontier;
                // A naturally short tail (e.g. one descriptor before a peer)
                // must not throttle every later replay packet after a trim.
                if ((!private_height_prefix && !layers.height_private_replay_worker) ||
                    retry_slice < target_segment_count - applied_segment_count)
                    active_slice_limit = retry_slice;
                ++runtime.continuation_pause_count;
                report.continuation_pause_count = runtime.continuation_pause_count;
                report.continuation_pending = true;
                report.checkpoint_retired_scratch_bytes = retired;
                report.checkpoint_recovery_selected_peak_bytes = retry_peak;
                report.checkpoint_recovery_peak_bytes_saved =
                    exact_scratch.total_bytes > retry_scratch.total_bytes ?
                        exact_scratch.total_bytes - retry_scratch.total_bytes : 0u;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_scratch_prefix_recovery result=paused"
                        << " stroke_id=" << runtime.stroke_id << " trigger="
                        << gpu_paint_persistent_hierarchy_working_admission_reason_name(pressure_reason)
                        << " previous_frontier=" << old_frontier << " selected_frontier=" << selected_frontier
                        << " previous_slice=" << target_segment_count - applied_segment_count
                        << " selected_slice=" << retry_slice << " retired_transient_bytes=" << retired
                        << " uploaded_roots_retained=" << old_uploaded
                        << " history_nodes_retained=" << old_history_nodes
                        << " inactive_candidate_retained=" << (resume_candidate ? 1 : 0)
                        << " retained_candidate_prefix=" << (resume_candidate ? applied_segment_count : 0u)
                        << " cow_root_override_capacity=" << root_override_capacity
                        << " initial_root_override_capacity=" << initial_root_capacity
                        << " cow_override_page_capacity=" << page_override_capacity
                        << " ready_excess_residency_bytes=" << ready_excess_residency_bytes
                        << " accepted_wire_lookahead_selected=" << (lookahead_selected ? 1 : 0)
                        << " lookahead_segment_count=" << lookahead_segment_count
                        << " lookahead_root_count=" << lookahead_root_count
                        << " lookahead_frontier=" << lookahead_frontier
                        << " lookahead_minimum_scratch_bytes=" << lookahead_minimum_scratch_bytes
                        << " lookahead_append_migration_bytes=" << lookahead_append_migration_bytes
                        << " lookahead_fixed_input_only=1"
                        << " prefix_preserved=1 history_rebuilt_nodes=0"
                        << " exact_scratch_before=" << exact_scratch.total_bytes
                        << " exact_scratch_after=" << retry_scratch.total_bytes
                        << " receipt_bytes=" << completion_receipt_bytes(runtime.diagnostic_variant)
                        << " patch_buffer_minimum_bytes=" << kMinimumBufferBytes
                        << " scratch_budget_bytes=" << options.scratch_budget_bytes
                        << " residency_budget_bytes=" << options.total_residency_budget_bytes
                        << " selected_peak_bytes=" << retry_peak;
                });
                report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
                out_report = report;
                return report.status;
            }
            if (retired != 0u) {
                // This capacity change also invalidates the pre-release exact
                // plan for Region/Height fallback. Re-enter once with actual
                // retained capacities before checkpointing or finite rejection.
                ++runtime.continuation_pause_count;
                report.continuation_pause_count = runtime.continuation_pause_count;
                report.continuation_pending = true;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_scratch_prefix_recovery result=paused_transient_retired"
                        << " stroke_id=" << runtime.stroke_id << " trigger="
                        << gpu_paint_persistent_hierarchy_working_admission_reason_name(pressure_reason)
                        << " prefix_preserved=1 retired_transient_bytes=" << retired
                        << " inactive_candidate_retained=" << (resume_candidate ? 1 : 0)
                        << " retained_candidate_prefix=" << (resume_candidate ? applied_segment_count : 0u)
                        << " cow_root_override_capacity=" << root_override_capacity
                        << " initial_root_override_capacity=" << initial_root_capacity
                        << " cow_override_page_capacity=" << page_override_capacity
                        << " uploaded_roots_retained=" << old_uploaded
                        << " history_nodes_retained=" << old_history_nodes;
                });
                report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
                out_report = report;
                return report.status;
            }
            // Materializing a Brush prefix cannot retire its geometric history
            // or reduce these fixed inputs. Retain READY and reject finitely
            // instead of repeating the same budget checkpoint/reset shape.
            if (wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::Brush)) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_scratch_prefix_recovery result=rejected"
                        << " stroke_id=" << runtime.stroke_id << " trigger="
                        << gpu_paint_persistent_hierarchy_working_admission_reason_name(pressure_reason)
                        << " uploaded_roots_retained=" << old_uploaded
                        << " history_nodes_retained=" << old_history_nodes
                        << " prefix_preserved=1 history_retirement_allowed=0"
                        << " retired_transient_bytes=" << retired
                        << " minimum_scratch_bytes=" << retry_scratch.total_bytes
                        << " observed_frontier_demand_slice=" << demand_slice
                        << " scratch_budget_bytes=" << options.scratch_budget_bytes
                        << " residency_budget_bytes=" << options.total_residency_budget_bytes;
                });
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
            }
        }

        // Before any new stroke result is published, its private COW
        // reserves may shrink. A rearmed committed READY is an immutable parent,
        // not empty scratch: retain it for rendering and cancellation rollback.
        // This is the critical cross-stroke
        // case: the persistent shadow inherited from the previous commit can
        // make the preferred startup shape exceed the same 1 GiB budget even
        // though a much smaller, fully functional active window fits. Return
        // Paused after installing the smaller hints; the accepted host wire
        // is retried unchanged and subsequent shader overflow grows from an
        // observed lower bound. Published current-stroke deltas are ineligible.
        const bool startup_rebalance_eligible =
            !scratch_pressure && report.residency_budget_exceeded &&
            (!runtime.ready.publication_verified || retain_committed_seed) &&
            !runtime.candidate.dispatch_pending &&
            (!layers.shared_base_valid || shared_committed_seed_startup) &&
            runtime.wire_base_segment_count == 0u &&
            applied_segment_count == 0u;
        const bool archive_resume_rebalance_eligible =
            !scratch_pressure && report.residency_budget_exceeded && empty_archive_resume;
        const uint32_t startup_cow_page_floor = std::min(
            runtime.cow_override_page_max_capacity,
            std::max(static_cast<uint32_t>(effective_page_minimum_64),
                     runtime.cow_override_page_growth_floor));
        const auto startup_capacity_plan =
            (startup_rebalance_eligible || archive_resume_rebalance_eligible) ?
            gpu_paint_plan_persistent_hierarchy_initial_capacities(
                page_override_capacity, startup_cow_page_floor,
                report.total_residency_exact_bytes,
                options.total_residency_budget_bytes) :
            GpuPaintPersistentHierarchyInitialCapacityPlan {};
        if (startup_capacity_plan.valid &&
            startup_capacity_plan.rebalanced) {
            runtime.cow_override_page_capacity_hint =
                startup_capacity_plan.selected_cow_page_capacity;
            ++runtime.continuation_pause_count;
            report.continuation_pause_count =
                runtime.continuation_pause_count;
            report.continuation_pending = true;
            report.applied_segment_count = applied_segment_count;
            report.slice_base_segment_count = applied_segment_count;
            report.slice_segment_count = 0u;
            report.initial_capacity_rebalanced = true;
            report.initial_cow_requested_page_capacity =
                startup_capacity_plan.requested_cow_page_capacity;
            report.initial_cow_selected_page_capacity =
                startup_capacity_plan.selected_cow_page_capacity;
            report.initial_capacity_peak_bytes_saved =
                startup_capacity_plan.peak_bytes_saved;
            report.initial_capacity_budget_headroom_bytes =
                startup_capacity_plan.budget_headroom_bytes;
            report.cow_override_page_capacity =
                startup_capacity_plan.selected_cow_page_capacity;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_initial_capacity_plan"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=paused_budget_rebalanced"
                    << " dispatch_evidence_layout="
                    << gpu_paint_dispatch_evidence_layout_name(report.dispatch_evidence_layout)
                    << " page_dirty_bitmap_words=" << report.page_dirty_bitmap_word_capacity
                    << " page_dirty_bitmap_bytes=" << report.page_dirty_bitmap_bytes
                    << " committed_baseline_retained=" << (retain_committed_seed ? 1 : 0)
                    << " shared_committed_seed=" << (shared_committed_seed_startup ? 1 : 0)
                    << " retained_baseline_bytes=" << shared_base_resident_bytes
                    << " archive_prefix_retained=" << (archive_resume_rebalance_eligible ? 1 : 0)
                    << " update_serial=" << update_serial
                    << " requested_cow_page_capacity="
                    << startup_capacity_plan.requested_cow_page_capacity
                    << " selected_cow_page_capacity="
                    << startup_capacity_plan.selected_cow_page_capacity
                    << " cow_growth_floor="
                    << runtime.cow_override_page_growth_floor
                    << " requested_peak_residency_bytes="
                    << startup_capacity_plan.requested_peak_residency_bytes
                    << " selected_peak_residency_bytes="
                    << startup_capacity_plan.selected_peak_residency_bytes
                    << " peak_bytes_saved="
                    << startup_capacity_plan.peak_bytes_saved
                    << " budget_headroom_bytes="
                    << startup_capacity_plan.budget_headroom_bytes
                    << " residency_budget_bytes="
                    << options.total_residency_budget_bytes;
            });
            // Retire empty prewarm slots, but never a committed seed or the
            // exact archived prefix retained for rendering and suffix retry.
            if (!retain_committed_seed && !archive_resume_rebalance_eligible)
                release_work_set(runtime.ready);
            release_work_set(runtime.candidate);
            report.status =
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
            out_report = report;
            return report.status;
        }
        // Page reserves alone cannot recover a large cold Store seed:
        // the preferred frontier also reserves two queues and two root lists.
        // These empty allocations carry no published result. Retire them before
        // retrying the identical wire under a smaller frontier; real overflow
        // still grows through the existing validator and is never shrunk back.
        const uint32_t smaller_startup_frontier =
            startup_rebalance_eligible &&
                (canonical_root_floor == 0u || retain_committed_seed) ?
            gpu_paint_persistent_hierarchy_smaller_startup_frontier(
                options.frontier_capacity, target_root_count,
                runtime.frontier_capacity_grow_count) : 0u;
        if (smaller_startup_frontier != 0u) {
            runtime.frontier_capacity_hint = smaller_startup_frontier;
            if (!retain_committed_seed)
                release_work_set(runtime.ready);
            release_work_set(runtime.candidate);
            release_scratch_buffers(runtime);
            ++runtime.continuation_pause_count;
            report.continuation_pause_count = runtime.continuation_pause_count;
            report.continuation_pending = true;
            report.applied_segment_count = 0u;
            report.slice_segment_count = 0u;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_initial_capacity_plan"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=paused_smaller_frontier"
                    << " dispatch_evidence_layout="
                    << gpu_paint_dispatch_evidence_layout_name(report.dispatch_evidence_layout)
                    << " page_dirty_bitmap_words=" << report.page_dirty_bitmap_word_capacity
                    << " page_dirty_bitmap_bytes=" << report.page_dirty_bitmap_bytes
                    << " committed_baseline_retained=" << (retain_committed_seed ? 1 : 0)
                    << " shared_committed_seed=" << (shared_committed_seed_startup ? 1 : 0)
                    << " retained_baseline_bytes=" << shared_base_resident_bytes
                    << " previous_frontier_capacity=" << options.frontier_capacity
                    << " selected_frontier_capacity=" << smaller_startup_frontier
                    << " phase0_owner_resident_bytes=" << phase0_owner_bytes
                    << " requested_peak_residency_bytes=" << report.total_residency_exact_bytes
                    << " residency_budget_bytes=" << options.total_residency_budget_bytes
                    << " accepted_wire_retained=1";
            });
            report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
            out_report = report;
            return report.status;
        }
        const bool checkpoint_ready_has_shared_base =
            layers.shared_base_valid && layers.ready_uses_shared_base &&
            layers.ready_generation == layers.generation;
        // READY's local page cursor is not the checkpoint source size once an
        // immutable parent exists. Plan against both gap-free physical ranges:
        // otherwise a large shared parent can make an apparently valid compact
        // destination too small, or make the progress test compare a combined
        // page count with only the child's capacity.
        const uint64_t checkpoint_source_page_count_64 =
            static_cast<uint64_t>(runtime.ready.cow_override_page_count) +
            (checkpoint_ready_has_shared_base ?
                layers.shared_base.cow_override_page_count : 0u);
        const uint64_t checkpoint_source_page_capacity_64 =
            static_cast<uint64_t>(runtime.ready.cow_override_page_capacity) +
            (checkpoint_ready_has_shared_base ?
                layers.shared_base.cow_override_page_capacity : 0u);
        const bool checkpoint_source_page_shape_fits =
            cow_virtual_page_capacity_fits(checkpoint_source_page_count_64) &&
            cow_virtual_page_capacity_fits(checkpoint_source_page_capacity_64);
        const uint32_t checkpoint_source_page_count =
            checkpoint_source_page_shape_fits ?
                static_cast<uint32_t>(checkpoint_source_page_count_64) : 0u;
        const uint32_t checkpoint_source_page_capacity =
            checkpoint_source_page_shape_fits ?
                static_cast<uint32_t>(checkpoint_source_page_capacity_64) : 0u;
        const auto operation =
            static_cast<GpuPaintWorkingOperation>(wire.segments.front().operation);
        const bool history_may_retire = !layers.height_private_replay_worker &&
            gpu_paint_working_history_may_retire(operation);
        const bool checkpoint_has_progress = !(layers.height_private_replay_worker && ready_is_archived_prefix) &&
            gpu_paint_budget_pressure_checkpoint_has_progress(
                ready_is_archived_prefix, runtime.ready.applied_segment_count, operation);
        const auto checkpoint_plan = checkpoint_has_progress ?
            gpu_paint_plan_persistent_hierarchy_checkpoint_after_budget_pressure(
                pressure_reason, true,
                runtime.ready.publication_verified,
                runtime.ready.applied_segment_count,
                requested_segment_count,
                runtime.ready.cow_root_override_count,
                checkpoint_source_page_count,
                checkpoint_source_page_capacity,
                1u,
                runtime.cow_checkpoint_no_progress) :
            GpuPaintPersistentHierarchyCowCheckpointPlan{};
        if (!checkpoint_has_progress) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_rolling_checkpoint_request"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=skipped_materialized_prefix"
                    << " trigger="
                    << gpu_paint_persistent_hierarchy_working_admission_reason_name(pressure_reason)
                    << " ready_applied_segment_count=" << runtime.ready.applied_segment_count
                    << " ready_root_override_count=" << runtime.ready.cow_root_override_count
                    << " ready_page_count=" << runtime.ready.cow_override_page_count
                    << " requested_segment_count=" << requested_segment_count
                    << " previous_ready_preserved=1";
            });
        }
        if (checkpoint_plan.request_checkpoint) {
            const uint32_t retained_segment_count = history_may_retire ?
                gpu_paint_persistent_hierarchy_checkpoint_retained_segment_count(
                    runtime.ready.applied_segment_count) : runtime.ready.applied_segment_count;
            const uint32_t removed_segment_count =
                runtime.ready.applied_segment_count - retained_segment_count;
            if (removed_segment_count != 0u) {
                if (removed_segment_count >= wire.segments.size()) {
                    out_report = report;
                    return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                                    InvalidArgument,
                                out_report);
                }
                const uint32_t removed_root_count =
                    wire.segments[removed_segment_count].root_offset;
                const auto append_rebase_status = prepare_append_arena_rebase(
                    runtime, wire, removed_segment_count, removed_root_count,
                    update_serial, report);
                if (append_rebase_status !=
                    GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success) {
                    out_report = report;
                    return fail(append_rebase_status, out_report,
                                ::Slic3r::GUI::paint_compute::GetError());
                }
            }
            // The checkpoint destination is an exact compact image, not a
            // growth retry. Keep its target separate so publication can resume
            // the known-required suffix shape instead of retrying floor + 1.
            runtime.cow_checkpoint_page_capacity_hint =
                checkpoint_plan.checkpoint_page_capacity;
            runtime.cow_checkpoint_required = true;
            runtime.checkpoint_admission_reason = pressure_reason;
            ++runtime.continuation_pause_count;
            report.continuation_pause_count =
                runtime.continuation_pause_count;
            report.applied_segment_count =
                runtime.ready.applied_segment_count;
            report.slice_base_segment_count =
                runtime.ready.applied_segment_count;
            report.slice_segment_count = 0u;
            report.continuation_pending = true;
            report.cow_checkpoint_requested = true;
            report.cow_checkpoint_count = runtime.cow_checkpoint_count + 1u;
            report.cow_checkpoint_page_capacity =
                checkpoint_plan.checkpoint_page_capacity;
            report.cow_checkpoint_source_page_count =
                checkpoint_source_page_count;
            report.cow_growth_admission_rejected =
                pressure_reason ==
                    GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget &&
                page_override_capacity >
                    runtime.ready.cow_override_page_capacity;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_rolling_checkpoint_request"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=paused_recoverable"
                    << " update_serial=" << update_serial
                    << " trigger="
                    << gpu_paint_persistent_hierarchy_working_admission_reason_name(
                           pressure_reason)
                    << " requested_segment_count=" << requested_segment_count
                    << " ready_applied_segment_count="
                    << runtime.ready.applied_segment_count
                    << " retained_overlap_segment_count=" << retained_segment_count
                    << " history_retirement_allowed=" << (history_may_retire ? 1 : 0)
                    << " selected_checkpoint_page_capacity="
                    << checkpoint_plan.checkpoint_page_capacity
                    << " ready_root_override_count="
                    << runtime.ready.cow_root_override_count
                    << " ready_page_count="
                    << runtime.ready.cow_override_page_count
                    << " ready_page_capacity="
                    << runtime.ready.cow_override_page_capacity
                    << " checkpoint_source_page_count="
                    << checkpoint_source_page_count
                    << " checkpoint_source_page_capacity="
                    << checkpoint_source_page_capacity
                    << " checkpoint_has_shared_base="
                    << (checkpoint_ready_has_shared_base ? 1 : 0)
                    << " preserved_cow_growth_capacity="
                    << runtime.cow_override_page_capacity_hint
                    << " append_rebase_gpu_copy_bytes="
                    << report.wire_rebase_gpu_copy_bytes
                    << " history_rebase_head_patch_count="
                    << report.history_rebase_head_patch_count
                    << " amortized_scratch_bytes="
                    << amortized_scratch.total_bytes
                    << " exact_scratch_bytes=" << exact_scratch.total_bytes
                    << " scratch_budget_bytes="
                    << options.scratch_budget_bytes
                    << " exact_residency_bytes="
                    << report.total_residency_exact_bytes
                    << " residency_budget_bytes="
                    << options.total_residency_budget_bytes;
            });
            release_work_set(runtime.candidate);
            // The checkpoint does not consume wire/history records, but their
            // compact append epoch must remain resident until bridge rebase.
            // Dropping it here would force the exact full uploads this path is
            // designed to eliminate; admission above already accounts for the
            // compacted capacity.
            report.status =
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
            out_report = report;
            return report.status;
        }

        // A COW overflow first asks for the normal doubled shape. If that
        // shape crosses total residency and the latest READY prefix is too
        // short (or already proved unable) to checkpoint, retry with the
        // largest arbitrary capacity that actually fits the budget. The
        // overflow-learned floor prevents repeatedly selecting a capacity
        // already known to be insufficient.
        const uint32_t current_cow_page_capacity =
            runtime.ready.publication_verified &&
                    runtime.ready.cow_override_page_capacity != 0u ?
                runtime.ready.cow_override_page_capacity :
                options.cow_override_page_initial_capacity;
        // A committed seed may own just one empty page. Its capacity is not
        // the execution floor of the next mutable window. A fit below that
        // floor would be clamped back up on every retry without doing work.
        const uint32_t minimum_growth_capacity =
            current_cow_page_capacity <
                    runtime.cow_override_page_max_capacity ?
                std::max({current_cow_page_capacity + 1u,
                          startup_cow_page_floor,
                          runtime.cow_override_page_growth_floor}) :
                current_cow_page_capacity;
        if (pressure_reason ==
                GpuPaintPersistentHierarchyWorkingAdmissionReason::
                    ResidencyBudget &&
            report.residency_budget_exceeded &&
            page_override_capacity > current_cow_page_capacity &&
            minimum_growth_capacity > current_cow_page_capacity &&
            minimum_growth_capacity <= page_override_capacity) {
            const auto cow_growth =
                gpu_paint_choose_persistent_hierarchy_cow_growth(
                    current_cow_page_capacity, minimum_growth_capacity,
                    page_override_capacity,
                    runtime.cow_override_page_max_capacity,
                    report.total_residency_exact_bytes,
                    options.total_residency_budget_bytes);
            // Paused promises a changed retry shape. If no legal smaller
            // window fits, continue to bounded slice/scratch recovery and
            // ultimately AdmissionRejected, preserving committed paint.
            if (cow_growth.policy != GpuPaintPersistentHierarchyCowGrowthPolicy::Rejected &&
                cow_growth.selected_page_capacity < page_override_capacity &&
                cow_growth.selected_page_capacity != runtime.cow_override_page_capacity_hint) {
                runtime.cow_override_page_capacity_hint =
                    cow_growth.selected_page_capacity;
                ++runtime.continuation_pause_count;
                report.continuation_pause_count =
                    runtime.continuation_pause_count;
                report.applied_segment_count =
                    runtime.ready.publication_verified ?
                        runtime.ready.applied_segment_count : 0u;
                report.slice_base_segment_count =
                    report.applied_segment_count;
                report.slice_segment_count = 0u;
                report.continuation_pending = true;
                report.cow_override_capacity_grow_count = 1u;
                report.cow_growth_requested_page_capacity =
                    page_override_capacity;
                report.cow_growth_selected_page_capacity =
                    cow_growth.selected_page_capacity;
                report.cow_growth_requested_peak_residency_bytes =
                    report.total_residency_exact_bytes;
                report.cow_growth_selected_peak_residency_bytes =
                    cow_growth.selected_peak_residency_bytes;
                report.cow_growth_budget_headroom_bytes =
                    cow_growth.budget_headroom_bytes;
                report.cow_growth_peak_bytes_saved =
                    cow_growth.peak_bytes_saved;
                report.cow_growth_admission_rejected = true;
                report.cow_growth_budget_exact_fit =
                    cow_growth.policy ==
                    GpuPaintPersistentHierarchyCowGrowthPolicy::
                        BudgetExactFit;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_persistent_hierarchy_cow_growth_plan"
                        << " stroke_id=" << runtime.stroke_id
                        << " result=paused_budget_exact_fit"
                        << " update_serial=" << update_serial
                        << " current_page_capacity="
                        << current_cow_page_capacity
                        << " minimum_growth_capacity="
                        << minimum_growth_capacity
                        << " requested_page_capacity="
                        << page_override_capacity
                        << " selected_page_capacity="
                        << cow_growth.selected_page_capacity
                        << " requested_peak_residency_bytes="
                        << report.total_residency_exact_bytes
                        << " selected_peak_residency_bytes="
                        << cow_growth.selected_peak_residency_bytes
                        << " peak_bytes_saved="
                        << cow_growth.peak_bytes_saved
                        << " budget_headroom_bytes="
                        << cow_growth.budget_headroom_bytes
                        << " residency_budget_bytes="
                        << options.total_residency_budget_bytes
                        << " ready_applied_segment_count="
                        << report.applied_segment_count
                        << " checkpoint_available=0";
                });
                release_work_set(runtime.candidate);
                report.status =
                    GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
                out_report = report;
                return report.status;
            }
        }
        const uint32_t reduced_slice =
            gpu_paint_reduce_persistent_hierarchy_segment_slice_after_budget_pressure(
                pressure_reason, report.slice_segment_count);
        const bool scratch_allocation_resident =
            runtime.segment_capacity_bytes != 0u ||
            runtime.fixed_root_capacity_bytes != 0u ||
            runtime.frontier_capacity != 0u || runtime.control_ssbo != 0u ||
            runtime.history_facet_head_capacity_bytes != 0u ||
            runtime.history_node_capacity_bytes != 0u ||
            runtime.history_patch_capacity_bytes != 0u;
        const uint32_t known_frontier_demand_slice =
            layers.frontier_growth_stroke_id == runtime.stroke_id ?
                layers.frontier_growth_slice_segment_count : 0u;
        const uint32_t retry_slice = reduced_slice != 0u ?
            reduced_slice : report.slice_segment_count;
        const bool frontier_reduction_allowed = known_frontier_demand_slice == 0u ||
            retry_slice < known_frontier_demand_slice;
        const bool dependency_frontier_retry = brush_batch_reduced &&
            reduced_slice == 0u && frontier_reduction_allowed;
        if (!scratch_pressure && (reduced_slice != 0u || dependency_frontier_retry)) {
            const uint32_t previous_slice = reduced_slice != 0u ? report.slice_segment_count :
                (known_frontier_demand_slice != 0u ? known_frontier_demand_slice :
                    proposed_slice_segment_count);
            // A facet dependency bounds this dispatch only. Persist a smaller
            // adaptive quantum only when byte admission itself reduced it.
            if (reduced_slice != 0u)
                active_slice_limit = reduced_slice;
            release_work_set(runtime.candidate);
            // READY owns no scratch buffers. Retire the old high-water shape
            // before planning the smaller retry, otherwise optional append
            // reserves are mistaken for its minimum required scratch bytes.
            release_scratch_buffers(runtime);
            const uint32_t retry_target = applied_segment_count + retry_slice;
            const auto& retry_descriptor = wire.segments[retry_target - 1u];
            const uint64_t retry_roots_64 = uint64_t(retry_descriptor.root_offset) +
                retry_descriptor.root_count;
            ScratchCapacityPlan retry_scratch;
            uint64_t retry_residency = 0u;
            uint32_t retry_new_roots = 0u;
            const bool retry_scratch_valid = gpu_paint_working_new_slice_root_count(
                    wire, applied_segment_count, retry_target, retry_new_roots) &&
                retry_roots_64 <= wire.roots.size() &&
                retry_roots_64 <= std::numeric_limits<uint32_t>::max() &&
                planned_scratch_capacity(runtime, wire, options, retry_target,
                    uint32_t(retry_roots_64), true, retry_scratch);
            if (retry_scratch_valid)
                gpu_paint_persistent_hierarchy_working_admit_peak_residency(
                    immutable_owner_bytes, one_image_bytes, ready_evidence_bytes,
                    candidate_evidence_bytes, retry_scratch.total_bytes,
                    options.total_residency_budget_bytes, retry_residency);
            const uint32_t reduced_frontier = frontier_reduction_allowed && retry_residency != 0u ?
                gpu_paint_reduced_slice_frontier_capacity(
                    previous_slice, retry_slice, options.frontier_capacity,
                    requested_options.frontier_capacity,
                    // Only the new slice enters the initial frontier. The
                    // cumulative prefix above remains charged to wire/history.
                    std::min(runtime.source.root_count, retry_new_roots),
                    retry_scratch.total_bytes, options.scratch_budget_bytes,
                    retry_residency, options.total_residency_budget_bytes) : 0u;
            if (reduced_frontier != 0u)
                runtime.frontier_capacity_hint = reduced_frontier;
            const bool retry_changed = reduced_slice != 0u || reduced_frontier != 0u ||
                scratch_allocation_resident;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_segment_slice_plan"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=" << (retry_changed ? "paused_admission_reduced" : "unchanged_admission_rejected")
                    << " update_serial=" << update_serial
                    << " trigger="
                    << gpu_paint_persistent_hierarchy_working_admission_reason_name(
                           pressure_reason)
                    << " previous_slice_segment_count=" << previous_slice
                    << " proposed_slice_segment_count=" << proposed_slice_segment_count
                    << " actual_slice_segment_count=" << report.slice_segment_count
                    << " selected_segment_batch_limit=" << retry_slice
                    << " dependency_frontier_retry=" << (dependency_frontier_retry ? 1 : 0)
                    << " frontier_demand_slice_segment_count=" << known_frontier_demand_slice
                    << " frontier_reduction_allowed=" << (frontier_reduction_allowed ? 1 : 0)
                    << " previous_frontier_capacity=" << options.frontier_capacity
                    << " selected_frontier_capacity=" << (reduced_frontier != 0u ?
                        reduced_frontier : options.frontier_capacity)
                    << " frontier_policy=smaller_slice_budget_v1"
                    << " retry_scratch_plan_valid=" << (retry_residency != 0u ? 1 : 0)
                    << " retry_target_segment_count=" << retry_target
                    << " retry_root_record_count=" << retry_roots_64
                    << " retry_new_root_record_count=" << retry_new_roots
                    << " retry_exact_scratch_bytes=" << retry_scratch.total_bytes
                    << " retry_exact_residency_bytes=" << retry_residency
                    << " exact_scratch_bytes=" << exact_scratch.total_bytes
                    << " exact_residency_bytes="
                    << report.total_residency_exact_bytes
                    << " scratch_budget_bytes="
                    << options.scratch_budget_bytes
                    << " residency_budget_bytes="
                    << options.total_residency_budget_bytes;
            });
            if (retry_changed) {
                ++runtime.continuation_pause_count;
                report.continuation_pause_count = runtime.continuation_pause_count;
                report.continuation_pending = true;
                report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
                out_report = report;
                return report.status;
            }
        }
        if (!scratch_pressure && gpu_paint_should_release_persistent_hierarchy_scratch_high_water(
                pressure_reason, scratch_allocation_resident)) {
            ++runtime.continuation_pause_count;
            report.continuation_pause_count =
                runtime.continuation_pause_count;
            report.continuation_pending = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_scratch_growth_plan"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=paused_high_water_release"
                    << " update_serial=" << update_serial
                    << " trigger="
                    << gpu_paint_persistent_hierarchy_working_admission_reason_name(
                           pressure_reason)
                    << " slice_segment_count="
                    << report.slice_segment_count
                    << " exact_scratch_bytes=" << exact_scratch.total_bytes
                    << " exact_residency_bytes="
                    << report.total_residency_exact_bytes;
            });
            release_work_set(runtime.candidate);
            release_scratch_buffers(runtime);
            report.status =
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
            out_report = report;
            return report.status;
        }
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
            out_report);
    }
    report.scratch_bytes = selected_scratch->total_bytes;
    report.total_residency_bytes =
        scratch_choice.selected_peak_residency_bytes;
    report.working_reserved_bytes =
        report.total_residency_bytes - phase0_owner_bytes;

    GLint max_bindings = 0;
    GLint max_compute_blocks = 0;
    GLint64 max_block_bytes = 0;
    GLint max_group_count = 0;
    GLint max_texture_buffer_texels = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &max_bindings);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &max_compute_blocks);
    ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_block_bytes);
    ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0u, &max_group_count);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texture_buffer_texels);
    const uint64_t frontier_bytes = static_cast<uint64_t>(options.frontier_capacity) *
                                    sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
    const uint64_t dispatch_evidence_bytes =
        static_cast<uint64_t>(dispatch_evidence_word_capacity) * sizeof(uint32_t);
    if (max_bindings < static_cast<GLint>(kGpuPaintPersistentHierarchyWorkingRequiredBindings) ||
        max_compute_blocks < static_cast<GLint>(kGpuPaintPersistentHierarchyWorkingRequiredBindings) ||
        max_block_bytes <= 0 || max_group_count <= 0 ||
        max_texture_buffer_texels <= 0 ||
        cow_override_bytes / sizeof(uint32_t) >
            static_cast<uint64_t>(max_texture_buffer_texels) ||
        frontier_bytes > static_cast<uint64_t>(max_block_bytes) ||
        dispatch_evidence_bytes > static_cast<uint64_t>(max_block_bytes) ||
        cow_override_bytes > static_cast<uint64_t>(max_block_bytes) ||
        root_override_capacity > validation_record_limit ||
        wire.segments.size() * sizeof(wire.segments.front()) >
            static_cast<uint64_t>(max_block_bytes) ||
        wire.roots.size() * sizeof(wire.roots.front()) >
            static_cast<uint64_t>(max_block_bytes)) {
        if (decline_optional_root_growth(GpuPaintPersistentHierarchyWorkingAdmissionReason::DeviceLimit))
            return out_report.status;
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::DeviceLimit;
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }

    const size_t maximum_scratch_buffer_capacity = static_cast<size_t>(
        std::min<uint64_t>(
            static_cast<uint64_t>(max_block_bytes),
            static_cast<uint64_t>(
                std::numeric_limits<GLsizeiptr>::max())));
    // A non-resumable ping-pong set is logically rebuilt as an empty overlay.
    // Compatible prewarmed storage is retained; populated storage is cleared
    // below before replaying the cumulative wire.
    const bool reusable_empty_storage =
        !runtime.candidate.dispatch_pending &&
        cow_set_storage_matches(runtime.candidate, runtime.source.root_count,
                                root_override_capacity,
                                page_override_capacity);
    if (!resume_candidate &&
        (runtime.candidate.hierarchy.header_ssbo != 0u ||
         runtime.candidate.cow_override_ssbo != 0u ||
         runtime.candidate.dispatch_evidence_ssbo != 0u) &&
        !reusable_empty_storage)
        release_work_set(runtime.candidate);

    bool cow_created = false;
    if (!ensure_cow_set(runtime.candidate, runtime.source,
                        candidate_base_page_capacity,
                        root_override_capacity, page_override_capacity,
                        cow_created) ||
        !ensure_working_evidence_set(runtime.candidate,
                            dispatch_evidence_word_capacity,
                            GpuPaintDispatchEvidenceLayout::PageDirtyBitmap) ||
        (resume_candidate && cow_created)) {
        release_work_set(runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCreateFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }

    if (cumulative_root_window)
        runtime.cow_root_override_admitted_capacity = root_override_capacity;

    // Page-native binding 13 is dispatch-local dirty evidence. Clear it even
    // when resuming the same private candidate; the already-qualified prefix
    // is represented by the seed counts below, not by retained bitmap bits.
    if (options.page_native_fast_path &&
        !clear_u32_buffer(runtime.candidate.dispatch_evidence_ssbo, 0u)) {
        release_work_set(runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCopyFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }
    if (options.page_native_fast_path)
        runtime.candidate.dispatch_evidence_empty = true;
    if (!resume_candidate) {
        layers.candidate_uses_shared_base = seed_shared_root_metadata;
        layers.candidate_parent_is_ready = seed_parent_is_ready;
        layers.candidate_generation = seed_shared_root_metadata ?
            (seed_parent_is_ready ? layers.generation + 1u :
                                    layers.generation) : 0u;
        layers.candidate_base_page_capacity = candidate_base_page_capacity;
    }

    // Parent root lookup is now a real fallback, so a fresh child never
    // clones the parent's dense directory or root list. Only the canonical
    // touched-root patch is uploaded below; unchanged roots remain immutable
    // in the parent and are resolved there by compute and fragment lookup.
    uint32_t revision_words[2];
    split_u64(update_serial, revision_words[0], revision_words[1]);
    const uint32_t staging = static_cast<uint32_t>(
        GpuPaintPersistentHierarchyPublicationState::Staging);
    if (!resume_candidate) {
        // Storage reuse must invalidate the old publication before the first
        // clear/upload. If a later staging step fails, this inactive set must
        // never be mistaken for its previous verified contents.
        runtime.candidate.hierarchy.working_revision = 0u;
        runtime.candidate.hierarchy.logical_hash = 0u;
        runtime.candidate.hierarchy.wire_hash = 0u;
        runtime.candidate.hierarchy.allocation_count = 0u;
        runtime.candidate.hierarchy.publication_dispatched = false;
        runtime.candidate.hierarchy.publication_verified = false;
        runtime.candidate.update_serial = 0u;
        runtime.candidate.target_state = 0u;
        runtime.candidate.applied_segment_count = 0u;
        runtime.candidate.requested_segment_count = 0u;
        runtime.candidate.slice_base_segment_count = 0u;
        runtime.candidate.continuation_pending = false;
        runtime.candidate.applied_wire_prefix_hash = 0u;
        runtime.candidate.wire_base_segment_count = 0u;
        runtime.candidate.seed_update_serial = 0u;
        runtime.candidate.seeded_from_ready = false;
        runtime.candidate.resumed_inactive_ready = false;
        runtime.candidate.cloned_ready_seed = false;
        runtime.candidate.publication_verified = false;
        runtime.candidate.cow_root_override_count =
            canonical_seed_root_count;
        runtime.candidate.cow_override_page_count =
            canonical_seed_page_count;
        if ((!runtime.candidate.cow_directory_empty &&
             !clear_cow_root_directory(runtime.candidate,
                                       runtime.source.root_count)) ||
            (!runtime.candidate.dispatch_evidence_empty &&
             !clear_u32_buffer(
                 runtime.candidate.dispatch_evidence_ssbo,
                 0u))) {
            release_work_set(runtime.candidate);
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCopyFailed,
                        out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
        runtime.candidate.dispatch_evidence_empty = true;
        runtime.candidate.cow_directory_empty = true;

        const size_t root_facet_offset = static_cast<size_t>(
            runtime.source.root_count) * sizeof(uint32_t);
        const size_t root_node_offset =
            (static_cast<size_t>(runtime.source.root_count) +
             root_override_capacity) * sizeof(uint32_t);
        const size_t page_offset =
            (static_cast<size_t>(runtime.source.root_count) +
             static_cast<size_t>(root_override_capacity) *
                 (1u + kCowNodeWords)) * sizeof(uint32_t);
        const size_t root_facet_bytes = canonical_seed_patch != nullptr ?
            canonical_seed_patch->root_facets.size() * sizeof(uint32_t) : 0u;
        const size_t root_node_bytes = canonical_seed_patch != nullptr ?
            canonical_seed_patch->root_nodes.size() *
                sizeof(GpuPaintPersistentHierarchyRoot) : 0u;
        const size_t page_bytes = canonical_seed_patch != nullptr ?
            canonical_seed_patch->pages.size() *
                sizeof(CanonicalRebasePage) : 0u;
        if (canonical_seed_patch != nullptr &&
            ((root_facet_bytes != 0u && !upload_buffer_offset(
                runtime.candidate.cow_override_ssbo,
                canonical_seed_patch->root_facets.data(),
                root_facet_offset, root_facet_bytes)) ||
             (root_node_bytes != 0u && !upload_buffer_offset(
                runtime.candidate.cow_override_ssbo,
                canonical_seed_patch->root_nodes.data(),
                root_node_offset, root_node_bytes)) ||
             (page_bytes != 0u && !upload_buffer_offset(
                runtime.candidate.cow_override_ssbo,
                canonical_seed_patch->pages.data(),
                page_offset, page_bytes)))) {
            release_work_set(runtime.candidate);
            out_report = report;
            return fail(
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCopyFailed,
                out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
        report.hierarchy_seed_copy_bytes =
            root_facet_bytes + root_node_bytes + page_bytes;

        GpuPaintPersistentHierarchyGpuHeader initial_header;
        initial_header.root_count = runtime.source.root_count;
        initial_header.page_capacity = page_capacity;
        split_u64(runtime.source.allocator_epoch,
                  initial_header.allocator_epoch_lo,
                  initial_header.allocator_epoch_hi);
        initial_header.working_revision_lo = revision_words[0];
        initial_header.working_revision_hi = revision_words[1];
        initial_header.free_base = candidate_base_page_capacity;
        initial_header.free_count = page_override_capacity;
        initial_header.allocation_count = canonical_seed_page_count;
        initial_header.allocation_cursor = canonical_seed_page_count;
        initial_header.reserved2 = canonical_seed_root_count;
        initial_header.publication_state = staging;
        if (!upload_buffer(runtime.candidate.hierarchy.header_ssbo,
                           &initial_header, sizeof(initial_header))) {
            release_work_set(runtime.candidate);
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCopyFailed,
                        out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
    }

    // Preserve the resumed/cloned overlay allocator/root counts, but reset all
    // publication-local evidence for the new dispatch. No hierarchy bytes are
    // copied here: the committed source stays bound as the read-only base.
    const uint32_t zero_words[5] = {0u, 0u, 0u, 0u, 0u};
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER,
                   runtime.candidate.hierarchy.header_ssbo);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 16,
                      sizeof(uint32_t), &page_capacity);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 28,
                      sizeof(revision_words), revision_words);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 36,
                      sizeof(uint32_t) * 4u, zero_words);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 56,
                      sizeof(uint32_t) * 2u, zero_words);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 68,
                      sizeof(uint32_t), zero_words);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 72,
                      sizeof(uint32_t), &staging);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 76,
                      sizeof(uint32_t) * 2u, zero_words);
    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 84,
                      sizeof(uint32_t), &page_override_capacity);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, 0u);
    if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
        release_work_set(runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCopyFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }
    size_t unused_frontier_capacity_bytes = runtime.frontier_capacity *
        sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
    if (runtime.frontier_capacity != options.frontier_capacity ||
        runtime.frontier_a_ssbo == 0u || runtime.frontier_b_ssbo == 0u) {
        delete_buffer(runtime.frontier_a_ssbo);
        delete_buffer(runtime.frontier_b_ssbo);
        runtime.frontier_capacity = 0u;
        const size_t bytes = static_cast<size_t>(options.frontier_capacity) *
                             sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
        if (!create_buffer(runtime.frontier_a_ssbo, bytes, GL_DYNAMIC_DRAW) ||
            !create_buffer(runtime.frontier_b_ssbo, bytes, GL_DYNAMIC_DRAW)) {
            delete_buffer(runtime.frontier_a_ssbo);
            delete_buffer(runtime.frontier_b_ssbo);
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCreateFailed,
                        out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
        runtime.frontier_capacity = options.frontier_capacity;
        unused_frontier_capacity_bytes = bytes;
    }
    (void)unused_frontier_capacity_bytes;
    SurfacePaintHostVector<GpuPaintPersistentHierarchyWorkingFrontierGpuRecord>
        dispatch_frontier;
    try {
        if (!build_incremental_frontier(
                wire, applied_segment_count, target_segment_count,
                !seed_from_ready,
                options.use_history_index && options.use_incremental_history_index &&
                    (wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::Brush) ||
                     wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::RegionCells)),
                ordered_brush_batch && target_segment_count - applied_segment_count > 1u,
                options.page_native_height_fast_path ? &layers : nullptr,
                dispatch_frontier) || dispatch_frontier.empty()) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
        }
    } catch (const std::bad_alloc&) {
        gpu_paint_log_host_memory_rejection("brush_frontier_plan", runtime.stroke_id);
        report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
        // No commands for this slice have been dispatched. Retire only its
        // private partial allocation; READY, immutable parent and wire survive.
        release_work_set(runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
    }
    // Check the actual deduplicated queue before any incremental uploads.
    if (dispatch_frontier.size() > runtime.frontier_capacity) {
        report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchLayout;
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
    }
    if (height_root_window && runtime.frontier_capacity_hint != 0u)
        runtime.frontier_capacity_hint = runtime.frontier_capacity;
    if (!ensure_control_storage(runtime) || !ensure_completion_receipt(runtime)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCreateFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }

    // Persistent incremental upload: only records appended since the previous
    // dispatch are copied into the retained GPU segment/root buffers.
    const size_t segment_record_size = sizeof(wire.segments.front());
    const size_t root_record_size = sizeof(wire.roots.front());
    const size_t required_segment_bytes =
        static_cast<size_t>(target_segment_count) * segment_record_size;
    const size_t required_root_bytes =
        static_cast<size_t>(target_root_count) * root_record_size;
    const auto fail_scratch_buffer_ensure =
        [&](const PlannedScratchBufferEnsureResult& ensure_result) {
            out_report = report;
            if (ensure_result.status ==
                PlannedScratchBufferEnsureStatus::PlanRejected) {
                out_report.admission_reason =
                    GpuPaintPersistentHierarchyWorkingAdmissionReason::
                        ScratchLayout;
                return fail(
                    GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                        AdmissionRejected,
                    out_report, ensure_result.gl_error);
            }
            if (ensure_result.status ==
                PlannedScratchBufferEnsureStatus::CopyFailed)
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                                BufferCopyFailed,
                            out_report, ensure_result.gl_error);
            return fail(
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                    BufferCreateFailed,
                out_report, ensure_result.gl_error);
        };
    const auto segment_ensure = ensure_planned_scratch_buffer(
            runtime.segment_ssbo, runtime.segment_capacity_bytes,
            required_segment_bytes, selected_scratch->segment_bytes,
            maximum_scratch_buffer_capacity, "segment", runtime.stroke_id,
            update_serial, true,
            static_cast<size_t>(runtime.uploaded_segment_count) *
                segment_record_size);
    if (!segment_ensure.success())
        return fail_scratch_buffer_ensure(segment_ensure);
    const auto root_ensure = ensure_planned_scratch_buffer(
            runtime.fixed_root_ssbo, runtime.fixed_root_capacity_bytes,
            required_root_bytes, selected_scratch->root_bytes,
            maximum_scratch_buffer_capacity, "fixed_root", runtime.stroke_id,
            update_serial, true,
            static_cast<size_t>(runtime.uploaded_root_count) *
                root_record_size);
    if (!root_ensure.success())
        return fail_scratch_buffer_ensure(root_ensure);
    if (segment_ensure.prefix_copied) {
        ++report.wire_gpu_migration_call_count;
        report.wire_gpu_migration_bytes += segment_ensure.prefix_copy_bytes;
    }
    if (root_ensure.prefix_copied) {
        ++report.wire_gpu_migration_call_count;
        report.wire_gpu_migration_bytes += root_ensure.prefix_copy_bytes;
    }
    if (runtime.uploaded_segment_count == 0u) {
        if (!upload_buffer(runtime.segment_ssbo, wire.segments.data(),
                           required_segment_bytes)) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed,
                        out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
        ++report.wire_full_upload_call_count;
        report.wire_upload_bytes += required_segment_bytes;
    } else if (target_segment_count > runtime.uploaded_segment_count) {
        const size_t offset =
            static_cast<size_t>(runtime.uploaded_segment_count) *
            segment_record_size;
        const size_t bytes =
            (target_segment_count - runtime.uploaded_segment_count) *
            segment_record_size;
        if (!upload_buffer_offset(
                runtime.segment_ssbo,
                wire.segments.data() + runtime.uploaded_segment_count,
                offset, bytes)) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed,
                        out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
        ++report.wire_segment_append_upload_call_count;
        report.wire_upload_bytes += bytes;
    }
    runtime.uploaded_segment_count = std::max(
        runtime.uploaded_segment_count, target_segment_count);
    if (runtime.uploaded_root_count == 0u) {
        if (!upload_buffer(runtime.fixed_root_ssbo, wire.roots.data(),
                           required_root_bytes)) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed,
                        out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
        ++report.wire_full_upload_call_count;
        report.wire_upload_bytes += required_root_bytes;
    } else if (target_root_count > runtime.uploaded_root_count) {
        const size_t offset =
            static_cast<size_t>(runtime.uploaded_root_count) *
            root_record_size;
        const size_t bytes =
            (target_root_count - runtime.uploaded_root_count) *
            root_record_size;
        if (!upload_buffer_offset(
                runtime.fixed_root_ssbo,
                wire.roots.data() + runtime.uploaded_root_count,
                offset, bytes)) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed,
                        out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
        ++report.wire_root_append_upload_call_count;
        report.wire_upload_bytes += bytes;
    }
    runtime.uploaded_root_count = std::max(
        runtime.uploaded_root_count, target_root_count);
    if (!upload_buffer(runtime.frontier_a_ssbo, dispatch_frontier.data(), dispatch_frontier.size() * sizeof(dispatch_frontier.front()))) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed, out_report, ::Slic3r::GUI::paint_compute::GetError());
    }

    uint32_t history_patch_count = 0u;
    uint32_t history_prefix_patch_count = 0u;
    bool history_rebase_head_patches_pending = false;
    bool history_cross_stroke_reset_patches_pending = false;
    bool history_sparse_restore_patches_pending = false;
    if (options.use_history_index) {
        const uint64_t history_index_started_us = PaintProfiling::timestamp_us();
        const uint32_t facet_count              = runtime.source.root_count;
        try {
            if (runtime.history_facet_head.empty()) {
                gpu_paint_assign_history_facet_indices(runtime.history_facet_head,
                    runtime.history_facet_tail, facet_count, kGpuPaintSparseInvalidSlot);
                runtime.history_active_facets.clear();
                runtime.history_uploaded_facet_count = facet_count;
                runtime.history_uploaded_segment_count = 0u;
                runtime.history_node_segment.clear();
                runtime.history_node_next.clear();
                runtime.history_node_root.clear();
            }
            // Admit touched CPU pages before changing any append-only chain.
            for (uint32_t s = runtime.history_uploaded_segment_count; s < target_segment_count; ++s) {
                const auto& descriptor = wire.segments[s];
                if (descriptor.root_offset > wire.roots.size() ||
                    descriptor.root_count > wire.roots.size() - descriptor.root_offset) {
                    out_report = report;
                    return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
                }
                if (!visit_working_facet_roots(wire, descriptor,
                        [&](uint32_t root, uint32_t count) {
                            const uint32_t facet = wire.roots[root].facet_id;
                            if (facet >= facet_count) return false;
                            if (descriptor.operation == uint32_t(GpuPaintWorkingOperation::RegionCells)) {
                                uint32_t verified_count = 0u;
                                if (!gpu_paint_region_span_valid(
                                        wire.roots.data() + descriptor.root_offset,
                                        descriptor.root_count, root - descriptor.root_offset,
                                        verified_count) || verified_count != count)
                                    return false;
                            }
                            runtime.history_facet_head.prepare(facet);
                            runtime.history_facet_tail.prepare(facet);
                            return true;
                        })) {
                    out_report = report;
                    return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
                }
            }
            // Preserve the dense history/root bijection without reallocating
            // midway through a span or linking a partially allocated head.
            const auto& last = wire.segments[target_segment_count - 1u];
            const size_t node_count = size_t(last.root_offset) + last.root_count;
            const auto reserve_nodes = [node_count](auto& nodes) {
                if (nodes.capacity() < node_count)
                    nodes.reserve(std::max(node_count,
                        nodes.capacity() + nodes.capacity() / 2u));
            };
            reserve_nodes(runtime.history_node_segment);
            reserve_nodes(runtime.history_node_next);
            reserve_nodes(runtime.history_node_root);
        } catch (const std::bad_alloc&) {
            report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
        }
        const size_t                               old_node_count = runtime.history_node_segment.size();
        std::vector<uint32_t>                      changed_heads;
        std::vector<std::pair<uint32_t, uint32_t>> changed_tails;
        // Per-facet chains are append-only in segment order. The shader relies
        // on that ordering to stop safely at a smaller retry prefix when a
        // rejected slice halves its segment quantum.
        for (uint32_t segment_index = runtime.history_uploaded_segment_count; segment_index < target_segment_count; ++segment_index) {
            const auto& descriptor = wire.segments[segment_index];
            if (descriptor.root_offset > wire.roots.size() || descriptor.root_count > wire.roots.size() - descriptor.root_offset) {
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
            }
            if (runtime.history_node_segment.size() != descriptor.root_offset ||
                runtime.history_node_next.size() != descriptor.root_offset ||
                runtime.history_node_root.size() != descriptor.root_offset ||
                !visit_working_facet_roots(wire, descriptor,
                    [&](uint32_t root, uint32_t count) {
                        const uint32_t facet = wire.roots[root].facet_id;
                        if (facet >= facet_count) return false;
                        const uint32_t node_index = uint32_t(runtime.history_node_segment.size());
                        if (node_index != root) return false;
                        runtime.history_node_segment.emplace_back(segment_index);
                        runtime.history_node_next.emplace_back(kGpuPaintSparseInvalidSlot);
                        runtime.history_node_root.emplace_back(root);
                        // Keep one history record per fixed root so CPU/GPU
                        // relocation still subtracts the same root prefix.
                        // Members are transport payload, never facet predicates.
                        for (uint32_t member = 1u; member < count; ++member) {
                            runtime.history_node_segment.emplace_back(kGpuPaintSparseInvalidSlot);
                            runtime.history_node_next.emplace_back(kGpuPaintSparseInvalidSlot);
                            runtime.history_node_root.emplace_back(root + member);
                        }
                        if (runtime.history_facet_head[facet] == kGpuPaintSparseInvalidSlot) {
                            runtime.history_facet_head[facet] = node_index;
                            runtime.history_active_facets.emplace_back(facet);
                            changed_heads.emplace_back(facet);
                        } else {
                            runtime.history_node_next[runtime.history_facet_tail[facet]] = node_index;
                            changed_tails.emplace_back(runtime.history_facet_tail[facet], node_index);
                        }
                        runtime.history_facet_tail[facet] = node_index;
                        return true;
                    })) {
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
            }
        }

        if (const char* debug_history = std::getenv("CREALITY_PAINT_DEBUG_HISTORY")) {
            if (std::strtol(debug_history, nullptr, 10) != 0) {
                const uint32_t        invalid = kGpuPaintSparseInvalidSlot;
                std::vector<uint32_t> ref_head(facet_count, invalid);
                std::vector<uint32_t> ref_tail(facet_count, invalid);
                std::vector<uint32_t> ref_segment;
                std::vector<uint32_t> ref_active_facets;
                std::vector<uint32_t> ref_next;
                std::vector<uint32_t> ref_root;
                for (uint32_t segment = 0u; segment < target_segment_count; ++segment) {
                    const auto& descriptor = wire.segments[segment];
                    if (!visit_working_facet_roots(wire, descriptor,
                            [&](uint32_t root, uint32_t count) {
                                const uint32_t facet = wire.roots[root].facet_id;
                                const uint32_t node_index = uint32_t(ref_segment.size());
                                if (facet >= facet_count || node_index != root) return false;
                                ref_segment.emplace_back(segment);
                                ref_next.emplace_back(invalid);
                                ref_root.emplace_back(root);
                                for (uint32_t member = 1u; member < count; ++member) {
                                    ref_segment.emplace_back(invalid);
                                    ref_next.emplace_back(invalid);
                                    ref_root.emplace_back(root + member);
                                }
                                if (ref_head[facet] == invalid) {
                                    ref_head[facet] = node_index;
                                    ref_active_facets.emplace_back(facet);
                                } else {
                                    ref_next[ref_tail[facet]] = node_index;
                                }
                                ref_tail[facet] = node_index;
                                return true;
                            })) {
                        out_report = report;
                        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
                    }
                }
                std::vector<uint32_t> sorted_runtime_active_facets =
                    runtime.history_active_facets;
                std::sort(ref_active_facets.begin(),
                          ref_active_facets.end());
                std::sort(sorted_runtime_active_facets.begin(),
                          sorted_runtime_active_facets.end());
                const auto& history_heads = std::as_const(runtime.history_facet_head);
                const bool history_ok = history_heads.equals_dense(ref_head) && ref_segment == runtime.history_node_segment &&
                                        ref_next == runtime.history_node_next && ref_root == runtime.history_node_root &&
                                        ref_active_facets == sorted_runtime_active_facets;
                if (!history_ok) {
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_history_incremental_mismatch"
                            << " ref_nodes=" << ref_segment.size() << " runtime_nodes=" << runtime.history_node_segment.size()
                            << " facet_count=" << facet_count;
                        for (uint32_t facet = 0u; facet < facet_count; ++facet) {
                            if (ref_head[facet] != history_heads[facet])
                                log << " head_diff_facet=" << facet << " ref=" << ref_head[facet]
                                    << " runtime=" << history_heads[facet];
                        }
                        const size_t nodes = std::min(ref_segment.size(), runtime.history_node_segment.size());
                        for (size_t index = 0u; index < nodes; ++index) {
                            if (ref_segment[index] != runtime.history_node_segment[index] ||
                                ref_next[index] != runtime.history_node_next[index] || ref_root[index] != runtime.history_node_root[index])
                                log << " node_diff=" << index << " ref_seg=" << ref_segment[index]
                                    << " runtime_seg=" << runtime.history_node_segment[index] << " ref_next=" << ref_next[index]
                                    << " runtime_next=" << runtime.history_node_next[index] << " ref_root=" << ref_root[index]
                                    << " runtime_root=" << runtime.history_node_root[index];
                        }
                    });
                    out_report = report;
                    return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
                }
            }
        }

        using HistoryPatch = GpuPaintPersistentHierarchyHistoryPatchGpuRecord;
        std::vector<HistoryPatch> history_patches;
        size_t pending_head_restore_count = 0u;
        if (runtime.history_facet_head_sparse_restore_required) {
            pending_head_restore_count = runtime.history_active_facets.size();
        } else {
            pending_head_restore_count =
                runtime.history_cross_stroke_reset_facets.size() +
                runtime.history_rebase_head_facets.size();
        }
        const uint64_t requested_history_patch_count =
            static_cast<uint64_t>(pending_head_restore_count) +
            static_cast<uint64_t>(changed_heads.size()) +
            static_cast<uint64_t>(changed_tails.size());
        if (requested_history_patch_count >
            std::numeric_limits<uint32_t>::max()) {
            out_report = report;
            out_report.admission_reason =
                GpuPaintPersistentHierarchyWorkingAdmissionReason::
                    DeviceLimit;
            return fail(
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                    AdmissionRejected,
                out_report);
        }
        history_patches.reserve(pending_head_restore_count +
                                changed_heads.size() + changed_tails.size());
        const uint64_t history_index_upload_started_us = PaintProfiling::timestamp_us();
        report.history_index_build_us                  = history_index_upload_started_us - history_index_started_us;

        const size_t head_bytes        = runtime.history_facet_head.size() * sizeof(uint32_t);
        const size_t old_head_capacity = runtime.history_facet_head_capacity_bytes;
        const GLuint old_head_ssbo = runtime.history_facet_head_ssbo;
        if (!ensure_scratch_buffer(runtime.history_facet_head_ssbo, runtime.history_facet_head_capacity_bytes, head_bytes)) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCreateFailed, out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
        const bool head_storage_created = old_head_ssbo == 0u ||
            old_head_capacity != runtime.history_facet_head_capacity_bytes;
        if (runtime.history_facet_head_sparse_restore_required ||
            head_storage_created) {
            // A retired or newly allocated table has undefined contents.
            // Establish INVALID entirely on the GPU, then restore only the
            // current stroke's nonempty heads. The normal prewarm performs
            // this clear before pointer-down, so this branch is a recovery
            // path rather than a per-stroke cost.
            if (!clear_u32_buffer(runtime.history_facet_head_ssbo,
                                  kGpuPaintSparseInvalidSlot)) {
                out_report = report;
                return fail(
                    GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                        ScratchUploadFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
            }
            history_prefix_patch_count = static_cast<uint32_t>(
                runtime.history_active_facets.size());
            report.history_head_patch_count = history_prefix_patch_count;
            report.history_head_sparse_restore = true;
            for (uint32_t facet : runtime.history_active_facets) {
                HistoryPatch patch;
                patch.target = static_cast<uint32_t>(
                    GpuPaintPersistentHierarchyHistoryPatchTarget::FacetHead);
                patch.index = facet;
                patch.value = runtime.history_facet_head[facet];
                history_patches.emplace_back(patch);
            }
            history_sparse_restore_patches_pending =
                history_prefix_patch_count != 0u;
            if (!history_sparse_restore_patches_pending) {
                runtime.history_facet_head_sparse_restore_required = false;
                runtime.history_rebase_head_facets.clear();
                runtime.history_cross_stroke_reset_facets.clear();
            }
        } else {
            const uint32_t cross_stroke_reset_patch_count =
                static_cast<uint32_t>(
                    runtime.history_cross_stroke_reset_facets.size());
            const uint32_t rebase_patch_count = static_cast<uint32_t>(
                runtime.history_rebase_head_facets.size());
            history_prefix_patch_count =
                cross_stroke_reset_patch_count + rebase_patch_count;
            report.history_cross_stroke_reset_patch_count =
                cross_stroke_reset_patch_count;
            report.history_rebase_head_patch_count = static_cast<uint32_t>(
                runtime.history_rebase_head_facets.size());
            report.history_head_patch_count =
                history_prefix_patch_count +
                static_cast<uint32_t>(changed_heads.size());
            history_rebase_head_patches_pending =
                !runtime.history_rebase_head_facets.empty();
            history_cross_stroke_reset_patches_pending =
                !runtime.history_cross_stroke_reset_facets.empty();
            // Cross-stroke invalidations and checkpoint repairs form the
            // prefix range. Newly-created heads run after a barrier, so a
            // facet touched in consecutive strokes deterministically receives
            // its new node-zero head after its old head was invalidated.
            for (uint32_t facet :
                 runtime.history_cross_stroke_reset_facets) {
                HistoryPatch patch;
                patch.target = static_cast<uint32_t>(
                    GpuPaintPersistentHierarchyHistoryPatchTarget::FacetHead);
                patch.index = facet;
                patch.value = kGpuPaintSparseInvalidSlot;
                history_patches.emplace_back(patch);
            }
            for (uint32_t facet : runtime.history_rebase_head_facets) {
                HistoryPatch patch;
                patch.target = static_cast<uint32_t>(GpuPaintPersistentHierarchyHistoryPatchTarget::FacetHead);
                patch.index  = facet;
                patch.value  = runtime.history_facet_head[facet];
                history_patches.emplace_back(patch);
            }
            for (uint32_t facet : changed_heads) {
                HistoryPatch patch;
                patch.target = static_cast<uint32_t>(GpuPaintPersistentHierarchyHistoryPatchTarget::FacetHead);
                patch.index  = facet;
                patch.value  = runtime.history_facet_head[facet];
                history_patches.emplace_back(patch);
            }
        }

        const size_t node_bytes        = runtime.history_node_segment.size() * 4u * sizeof(uint32_t);
        const auto history_node_ensure = ensure_planned_scratch_buffer(
                runtime.history_node_ssbo,
                runtime.history_node_capacity_bytes, node_bytes,
                selected_scratch->history_node_bytes,
                maximum_scratch_buffer_capacity, "history_node",
                runtime.stroke_id, update_serial, true,
                old_node_count * 4u * sizeof(uint32_t));
        if (!history_node_ensure.success())
            return fail_scratch_buffer_ensure(history_node_ensure);
        if (history_node_ensure.prefix_copied) {
            ++report.history_node_gpu_migration_call_count;
            report.history_node_gpu_migration_bytes +=
                history_node_ensure.prefix_copy_bytes;
        }
        std::vector<uint32_t> appended_nodes;
        appended_nodes.reserve(
            (runtime.history_node_segment.size() - old_node_count) * 4u);
        for (size_t index = old_node_count;
             index < runtime.history_node_segment.size(); ++index) {
            appended_nodes.emplace_back(runtime.history_node_segment[index]);
            appended_nodes.emplace_back(runtime.history_node_next[index]);
            appended_nodes.emplace_back(runtime.history_node_root[index]);
            appended_nodes.emplace_back(0u);
        }
        if (!appended_nodes.empty() &&
            !upload_buffer_offset(runtime.history_node_ssbo,
                                  appended_nodes.data(),
                                  old_node_count * 4u * sizeof(uint32_t),
                                  appended_nodes.size() * sizeof(uint32_t))) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed, out_report, ::Slic3r::GUI::paint_compute::GetError());
        }
        if (!appended_nodes.empty())
            ++report.history_node_append_upload_call_count;
        report.history_tail_patch_count = 0u;
        for (const auto& tail : changed_tails) {
            // Newly appended nodes already carry their final next value in
            // the contiguous append upload; only pre-existing tails need a
            // random GPU patch.
            if (tail.first >= old_node_count)
                continue;
            HistoryPatch patch;
            patch.target = static_cast<uint32_t>(GpuPaintPersistentHierarchyHistoryPatchTarget::NodeNext);
            patch.index  = tail.first;
            patch.value  = tail.second;
            history_patches.emplace_back(patch);
            ++report.history_tail_patch_count;
        }

        const size_t patch_bytes = history_patches.size() * sizeof(HistoryPatch);
        if (patch_bytes != 0u) {

            if (patch_bytes > static_cast<size_t>(std::numeric_limits<GLsizeiptr>::max()) ||
                static_cast<uint64_t>(patch_bytes) > static_cast<uint64_t>(max_block_bytes)) {
                out_report = report;
                out_report.admission_reason =
                    GpuPaintPersistentHierarchyWorkingAdmissionReason::
                        DeviceLimit;
                return fail(
                    GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                        AdmissionRejected,
                    out_report);
            }
            const auto history_patch_ensure = ensure_planned_scratch_buffer(
                    runtime.history_patch_ssbo,
                    runtime.history_patch_capacity_bytes, patch_bytes,
                    selected_scratch->history_patch_bytes,
                    maximum_scratch_buffer_capacity, "history_patch",
                    runtime.stroke_id, update_serial);
            if (!history_patch_ensure.success())
                return fail_scratch_buffer_ensure(history_patch_ensure);
            if (!upload_buffer(runtime.history_patch_ssbo, history_patches.data(), patch_bytes)) {
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed, out_report, ::Slic3r::GUI::paint_compute::GetError());
            }
            history_patch_count                    = static_cast<uint32_t>(history_patches.size());
            report.history_patch_upload_call_count = 1u;
            report.history_patch_upload_bytes      = patch_bytes;
        }
        report.history_index_upload_us         = PaintProfiling::timestamp_us() - history_index_upload_started_us;
        runtime.history_uploaded_segment_count = std::max(runtime.history_uploaded_segment_count, target_segment_count);
        if (!appended_nodes.empty()) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_history_append_memory stroke_id=" << runtime.stroke_id
                    << " old_nodes=" << old_node_count
                    << " appended_nodes=" << runtime.history_node_segment.size() - old_node_count
                    << " uploaded_bytes=" << appended_nodes.size() * sizeof(uint32_t)
                    << " cpu_capacity_bytes=" << uint64_t(runtime.history_node_segment.capacity() +
                        runtime.history_node_next.capacity() + runtime.history_node_root.capacity()) * sizeof(uint32_t)
                    << " gpu_capacity_bytes=" << runtime.history_node_capacity_bytes
                    << " full_cpu_rebuild=" << (old_node_count == 0u && applied_segment_count != 0u ? 1 : 0)
                    << " applied_segment_count=" << applied_segment_count;
            });
        }
    }

    uint32_t suffix_frontier_count = 0u;
    for (const auto& frontier : dispatch_frontier) {
        if ((frontier.reserved &
                kGpuPaintPersistentHierarchyWorkingFrontierIncrementalHistoryStart) == 0u)
            continue;
        const uint32_t cursor = frontier.reserved1;
        // Rebase removes the same root prefix from both append arenas. Check
        // this local bijection after append/CPU relocation instead of trusting
        // an upload high-water mark or rescanning every retained history node.
        if (cursor >= runtime.history_node_segment.size() ||
            cursor >= runtime.history_node_root.size() || cursor >= wire.roots.size() ||
            runtime.history_node_root[cursor] != cursor ||
            runtime.history_node_segment[cursor] < applied_segment_count ||
            runtime.history_node_segment[cursor] >= target_segment_count ||
            wire.roots[cursor].facet_id != frontier.facet_id) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument, out_report);
        }
        ++suffix_frontier_count;
    }
    if (suffix_frontier_count != 0u) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_history_suffix_plan stroke_id=" << runtime.stroke_id
                << " policy=qualified_first_new_facet_node_v1"
                << " applied_segment_count=" << applied_segment_count
                << " target_segment_count=" << target_segment_count
                << " uploaded_segment_count=" << runtime.history_uploaded_segment_count
                << " initial_frontier_count=" << dispatch_frontier.size()
                << " suffix_frontier_count=" << suffix_frontier_count
                << " inactive_candidate_retained=" << (resume_candidate ? 1 : 0)
                << " frontier_capacity=" << options.frontier_capacity
                << " initial_root_override_capacity=" << initial_root_capacity
                << " cow_root_override_capacity=" << root_override_capacity
                << " cow_override_page_capacity=" << page_override_capacity
                << " cow_layout_bytes=" << cow_override_bytes
                << " ready_excess_residency_bytes=" << ready_excess_residency_bytes
                << " scratch_frontier_record_bytes=" << sizeof(dispatch_frontier.front());
        });
    }

    GpuPaintPersistentHierarchyWorkingControlGpuRecord control;
    control.current_count     = static_cast<uint32_t>(dispatch_frontier.size());
    control.frontier_capacity = options.frontier_capacity;
    control.segment_count     = target_segment_count;
    control.indirect_args[0]  = std::max<uint32_t>(1u, (control.current_count + kGpuPaintPersistentHierarchyWorkingWorkgroupSize - 1u) /
                                                           kGpuPaintPersistentHierarchyWorkingWorkgroupSize);
    control.publication_state = staging;
    if (!reset_control_storage(runtime, control)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }

    const uint64_t cpu_gl_command_submit_started_us =
        PaintProfiling::timestamp_us();
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT |
                      GL_SHADER_STORAGE_BARRIER_BIT |
                      GL_COMMAND_BARRIER_BIT);
    // From this point onward a submitted mode may publish root/Page dirty indices.
    // Treat both cleared regions as dirty even if a later GL validation fails;
    // the next fresh replay will conservatively clear them again.
    runtime.candidate.cow_directory_empty = false;
    runtime.candidate.dispatch_evidence_empty = false;
    ::Slic3r::GUI::paint_compute::UseProgram(working_program);
    GLint mode_location = -1, segment_count_location = -1;
    GLint root_count_location = -1, frontier_capacity_location = -1;
    GLint target_state_location = -1, max_cells_location = -1;
    GLint max_tests_location = -1;
    GLint history_indexed_location = -1;
    GLint height_history_complete_location = -1;
    GLint applied_segment_count_location = -1;
    GLint incremental_validation_location = -1;
    GLint seed_root_override_count_location = -1;
    GLint seed_page_allocation_count_location = -1;
    GLint dirty_root_word_count_location = -1;
    GLint dirty_page_word_count_location = -1;
    GLint history_patch_count_location = -1;
    GLint indexed_mode_base_location = -1;
    GLint indexed_mode_end_location = -1;
    GLint rebase_removed_segment_count_location = -1;
    GLint rebase_removed_root_count_location = -1;
    GLint rebase_segment_count_location = -1;
    GLint rebase_history_node_count_location = -1;
    GLint source_page_capacity_location = -1;
    GLint base_page_capacity_location = -1;
    GLint base_implicit_default_roots_location = -1;
    GLint parent_enabled_location = -1;
    GLint parent_root_capacity_location = -1;
    GLint parent_root_count_location = -1;
    GLint parent_page_count_location = -1;
    GLint root_override_capacity_location = -1;
    GLint override_page_capacity_location = -1;
    GLint base_root_buffer_location = -1;
    GLint base_child_buffer_location = -1;
    GLint base_slot_buffer_location = -1;
    GLint parent_cow_buffer_location = -1;
    if (!uniform_location(working_program, "u_mode", mode_location) ||
        !uniform_location(working_program, "u_segment_count", segment_count_location) ||
        !uniform_location(working_program, "u_fixed_root_count", root_count_location) ||
        !uniform_location(working_program, "u_frontier_capacity", frontier_capacity_location) ||
        !uniform_location(working_program, "u_target_state", target_state_location) ||
        !uniform_location(working_program, "u_max_cell_visits", max_cells_location) ||
        !uniform_location(working_program, "u_max_segment_cell_tests", max_tests_location) ||
        !uniform_location(working_program, "u_history_indexed", history_indexed_location) ||
        !uniform_location(working_program, "u_height_history_complete",
                          height_history_complete_location) ||
        !uniform_location(working_program, "u_applied_segment_count",
                          applied_segment_count_location) ||
        !uniform_location(working_program, "u_incremental_validation",
                          incremental_validation_location) ||
        !uniform_location(working_program, "u_seed_root_override_count",
                          seed_root_override_count_location) ||
        !uniform_location(working_program, "u_seed_page_allocation_count",
                          seed_page_allocation_count_location) ||
        !uniform_location(working_program, "u_dirty_root_word_count",
                          dirty_root_word_count_location) ||
        !uniform_location(working_program, "u_dirty_page_word_count",
                          dirty_page_word_count_location) ||
        !uniform_location(working_program, "u_history_patch_count",
                          history_patch_count_location) ||
        !uniform_location(working_program, "u_indexed_mode_base",
                          indexed_mode_base_location) ||
        !uniform_location(working_program, "u_indexed_mode_end",
                          indexed_mode_end_location) ||
        !uniform_location(working_program, "u_rebase_removed_segment_count",
                          rebase_removed_segment_count_location) ||
        !uniform_location(working_program, "u_rebase_removed_root_count",
                          rebase_removed_root_count_location) ||
        !uniform_location(working_program, "u_rebase_segment_count",
                          rebase_segment_count_location) ||
        !uniform_location(working_program, "u_rebase_history_node_count",
                          rebase_history_node_count_location) ||
        !uniform_location(working_program, "u_source_page_capacity",
                          source_page_capacity_location) ||
        !uniform_location(working_program, "u_base_page_capacity",
                          base_page_capacity_location) ||
        !uniform_location(working_program, "u_base_implicit_default_roots",
                          base_implicit_default_roots_location) ||
        !uniform_location(working_program, "u_parent_enabled",
                          parent_enabled_location) ||
        !uniform_location(working_program, "u_parent_root_override_capacity",
                          parent_root_capacity_location) ||
        !uniform_location(working_program, "u_parent_root_override_count",
                          parent_root_count_location) ||
        !uniform_location(working_program, "u_parent_override_page_count",
                          parent_page_count_location) ||
        !uniform_location(working_program, "u_root_override_capacity",
                          root_override_capacity_location) ||
        !uniform_location(working_program, "u_override_page_capacity",
                          override_page_capacity_location) ||
        !uniform_location(working_program, "u_base_root_buffer",
                          base_root_buffer_location) ||
        !uniform_location(working_program, "u_base_child_buffer",
                          base_child_buffer_location) ||
        !uniform_location(working_program, "u_base_slot_buffer",
                          base_slot_buffer_location) ||
        !uniform_location(working_program, "u_parent_cow_buffer",
                          parent_cow_buffer_location)) {
        clear_dispatch_bindings();
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::DispatchFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }
    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(
        working_program, "u_suspend_work_cursor"), options.suspend_work_cursor ? 1u : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(segment_count_location,
                   static_cast<GLuint>(target_segment_count));
    ::Slic3r::GUI::paint_compute::Uniform1ui(root_count_location,
                   static_cast<GLuint>(target_root_count));
    ::Slic3r::GUI::paint_compute::Uniform1ui(frontier_capacity_location, options.frontier_capacity);
    ::Slic3r::GUI::paint_compute::Uniform1ui(target_state_location, wire.target_state);
    ::Slic3r::GUI::paint_compute::Uniform1ui(max_cells_location, options.max_cell_visits);
    ::Slic3r::GUI::paint_compute::Uniform1ui(max_tests_location, options.max_segment_cell_tests);
    ::Slic3r::GUI::paint_compute::Uniform1ui(history_indexed_location, options.use_history_index ?
                   (options.use_incremental_history_index ? 2u : 1u) : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(height_history_complete_location,
        height_history_covers_retained_wire(runtime, layers, target_segment_count,
            requested_segment_count, runtime.wire_base_segment_count) ? 1u : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(applied_segment_count_location, applied_segment_count);
    ::Slic3r::GUI::paint_compute::Uniform1ui(incremental_validation_location,
                   options.page_native_fast_path ? 1u : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(seed_root_override_count_location,
                   validation_seed_root_count);
    ::Slic3r::GUI::paint_compute::Uniform1ui(seed_page_allocation_count_location,
                   validation_seed_page_count);
    ::Slic3r::GUI::paint_compute::Uniform1ui(dirty_root_word_count_location, dirty_root_word_count);
    ::Slic3r::GUI::paint_compute::Uniform1ui(dirty_page_word_count_location, dirty_page_word_count);
    ::Slic3r::GUI::paint_compute::Uniform1ui(history_patch_count_location, history_patch_count);
    ::Slic3r::GUI::paint_compute::Uniform1ui(indexed_mode_base_location, 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(indexed_mode_end_location, 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(rebase_removed_segment_count_location,
                   runtime.pending_rebase_removed_segment_count);
    ::Slic3r::GUI::paint_compute::Uniform1ui(rebase_removed_root_count_location,
                   runtime.pending_rebase_removed_root_count);
    ::Slic3r::GUI::paint_compute::Uniform1ui(rebase_segment_count_location,
                   runtime.pending_rebase_segment_count);
    ::Slic3r::GUI::paint_compute::Uniform1ui(rebase_history_node_count_location,
                   runtime.pending_rebase_history_node_count);
    const GpuPaintPersistentHierarchyWorkingGlSet* dispatch_parent = nullptr;
    if (layers.candidate_uses_shared_base) {
        dispatch_parent = layers.candidate_parent_is_ready ?
            &runtime.ready : &layers.shared_base;
    }
    ::Slic3r::GUI::paint_compute::Uniform1ui(source_page_capacity_location, source_page_capacity);
    ::Slic3r::GUI::paint_compute::Uniform1ui(base_page_capacity_location,
                   candidate_base_page_capacity);
    ::Slic3r::GUI::paint_compute::Uniform1ui(base_implicit_default_roots_location,
                   runtime.source.implicit_default_roots ? 1u : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(parent_enabled_location,
                   dispatch_parent != nullptr ? 1u : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(parent_root_capacity_location,
                   dispatch_parent != nullptr ?
                       dispatch_parent->cow_root_override_capacity : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(parent_root_count_location,
                   dispatch_parent != nullptr ?
                       dispatch_parent->cow_root_override_count : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(parent_page_count_location,
                   dispatch_parent != nullptr ?
                       dispatch_parent->cow_override_page_count : 0u);
    ::Slic3r::GUI::paint_compute::Uniform1ui(root_override_capacity_location, root_override_capacity);
    ::Slic3r::GUI::paint_compute::Uniform1ui(override_page_capacity_location, page_override_capacity);
    ::Slic3r::GUI::paint_compute::Uniform1i(base_root_buffer_location, 0);
    ::Slic3r::GUI::paint_compute::Uniform1i(base_child_buffer_location, 1);
    ::Slic3r::GUI::paint_compute::Uniform1i(base_slot_buffer_location, 2);
    ::Slic3r::GUI::paint_compute::Uniform1ui(::Slic3r::GUI::paint_compute::GetUniformLocation(working_program, "u_parent_archive_block_count"),
        layers.page_cache ? static_cast<uint32_t>(layers.page_cache->archive->blocks.size()) : 0u);
    const auto active_cache_rejections = surface_paint_host_memory_thread_rejections();
    if (layers.page_cache && !layers.page_cache->prepare_active()) {
        const bool host_refused = !layers.page_cache->failed &&
            surface_paint_host_memory_thread_rejections() != active_cache_rejections;
        if (host_refused)
            report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
        out_report = report;
        return fail(host_refused ? GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected :
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed, out_report);
    }
    ::Slic3r::GUI::paint_compute::Uniform1i(parent_cow_buffer_location, 4);
    ::glActiveTexture(GL_TEXTURE0);
    ::glBindTexture(GL_TEXTURE_BUFFER, runtime.source.root_tbo);
    ::glActiveTexture(GL_TEXTURE1);
    ::glBindTexture(GL_TEXTURE_BUFFER, runtime.source.child_block_tbo);
    ::glActiveTexture(GL_TEXTURE2);
    ::glBindTexture(GL_TEXTURE_BUFFER, runtime.source.pool_slot_tbo);
    ::glActiveTexture(GL_TEXTURE4);
    ::glBindTexture(GL_TEXTURE_BUFFER,
                    dispatch_parent != nullptr ?
                        dispatch_parent->cow_override_tbo : 0u);
    ::glActiveTexture(GL_TEXTURE0);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0u,
                       runtime.candidate.hierarchy.header_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1u,
                       runtime.candidate.cow_override_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 4u, runtime.segment_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 5u, runtime.fixed_root_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 8u, runtime.control_ssbo);
    ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 13u,
                       runtime.candidate.dispatch_evidence_ssbo);
    if (options.use_history_index) {
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 11u,
                           runtime.history_facet_head_ssbo);
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 12u,
                           runtime.history_node_ssbo);
    }
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_DISPATCH_INDIRECT_BUFFER, runtime.control_ssbo);

    GLuint current = runtime.frontier_a_ssbo;
    uint32_t max_lod = 0u;
    for (uint32_t segment_index = 0u;
         segment_index < target_segment_count; ++segment_index)
        max_lod = std::max(max_lod, wire.segments[segment_index].max_lod);
    GpuPaintPersistentHierarchyWorkingTimerQuery* gpu_timer =
        acquire_working_gpu_timer_query(
            runtime, update_serial, history_patch_count, max_lod + 1u,
            static_cast<uint32_t>(dispatch_frontier.size()),
            target_segment_count,
            target_segment_count - applied_segment_count);
    const uint64_t adaptive_batch_token =
        gpu_timer != nullptr ? gpu_timer->adaptive_batch_token : 0u;
    if (gpu_timer != nullptr)
        ::glQueryCounter(gpu_timer->ids[0], GL_TIMESTAMP);
    const auto dispatch_indexed_range =
        [&](GLuint mode, uint32_t record_count,
            uint32_t first_record = 0u) {
            // A huge brush can make either relocation or sparse history-patch
            // streams exceed one-dimensional GL_MAX_COMPUTE_WORK_GROUP_COUNT.
            // Chunking with an explicit base covers every legal SSBO without
            // adding a per-record branch to ordinary hierarchy modes.
            const uint64_t max_records_per_dispatch =
                static_cast<uint64_t>(max_group_count) *
                kGpuPaintPersistentHierarchyWorkingWorkgroupSize;
            uint64_t base = first_record;
            const uint64_t end = base + record_count;
            while (base < end) {
                const uint64_t batch = std::min<uint64_t>(
                    end - base,
                    max_records_per_dispatch);
                const GLuint groups = static_cast<GLuint>(
                    (batch +
                     kGpuPaintPersistentHierarchyWorkingWorkgroupSize - 1u) /
                    kGpuPaintPersistentHierarchyWorkingWorkgroupSize);
                ::Slic3r::GUI::paint_compute::Uniform1ui(indexed_mode_base_location,
                               static_cast<GLuint>(base));
                ::Slic3r::GUI::paint_compute::Uniform1ui(indexed_mode_end_location,
                               static_cast<GLuint>(end));
                ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, mode);
                ::Slic3r::GUI::paint_compute::DispatchCompute(groups, 1u, 1u);
                base += batch;
            }
            if (record_count != 0u)
                ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        };
    dispatch_indexed_range(11u, canonical_seed_root_count);
    if (canonical_seed_root_count != 0u) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_canonical_rebase"
                << " stroke_id=" << runtime.stroke_id
                << " result=seed_dispatched"
                << " update_serial=" << update_serial
                << " root_count=" << canonical_seed_root_count
                << " page_count=" << canonical_seed_page_count
                << " payload_bytes=" << report.hierarchy_seed_copy_bytes
                << " full_root_copy_bytes=0 full_model_scan=0";
        });
    }
    dispatch_indexed_range(9u, runtime.pending_rebase_segment_count);
    dispatch_indexed_range(10u, runtime.pending_rebase_history_node_count);
    const bool append_rebase_relocation_queued =
        runtime.pending_rebase_segment_count != 0u ||
        runtime.pending_rebase_history_node_count != 0u;
    if (append_rebase_relocation_queued) {
        runtime.append_rebase_relocation_in_flight = true;
        // Command ordering makes the relocated prefix visible to the patch and
        // classify modes below. Clear host intent after queueing exactly once;
        // every later GL failure releases the scratch arena conservatively.
        runtime.prepared_rebase_removed_segment_count = 0u;
        runtime.prepared_rebase_removed_root_count = 0u;
        runtime.pending_rebase_removed_segment_count = 0u;
        runtime.pending_rebase_removed_root_count = 0u;
        runtime.pending_rebase_segment_count = 0u;
        runtime.pending_rebase_history_node_count = 0u;
    }
    if (history_patch_count != 0u) {
        // Patch mode temporarily reuses the dispatch-evidence binding as a raw
        // uint[4] record stream. The shared indexed dispatcher also prevents a
        // model-wide sparse repair from exceeding the device's X group limit.
        // Reset/rebase heads run first; the second range can safely overwrite
        // a head recreated by the new stroke or after checkpoint compaction.
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 13u,
                           runtime.history_patch_ssbo);
        dispatch_indexed_range(5u, history_prefix_patch_count);
        const uint32_t remaining_history_patch_count =
            history_patch_count - history_prefix_patch_count;
        dispatch_indexed_range(5u, remaining_history_patch_count,
                               history_prefix_patch_count);
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 13u,
                           runtime.candidate.dispatch_evidence_ssbo);
        report.history_patch_dispatch_count =
            (history_prefix_patch_count != 0u ? 1u : 0u) +
            (remaining_history_patch_count != 0u ? 1u : 0u);
        if (history_sparse_restore_patches_pending) {
            runtime.history_facet_head_sparse_restore_required = false;
            runtime.history_rebase_head_facets.clear();
            runtime.history_cross_stroke_reset_facets.clear();
        }
        if (history_rebase_head_patches_pending)
            runtime.history_rebase_head_facets.clear();
        if (history_cross_stroke_reset_patches_pending)
            runtime.history_cross_stroke_reset_facets.clear();
    }
    if (gpu_timer != nullptr)
        ::glQueryCounter(gpu_timer->ids[1], GL_TIMESTAMP);
    GLuint next = runtime.frontier_b_ssbo;
    begin_working_gpu_levels(gpu_timer, max_lod + 1u);
    for (uint32_t level = 0u; level <= max_lod; ++level) {
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 6u, current);
        ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 7u, next);
        ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 0u);
        ::Slic3r::GUI::paint_compute::DispatchComputeIndirect(
            static_cast<GLintptr>(offsetof(
                GpuPaintPersistentHierarchyWorkingControlGpuRecord,
                indirect_args)));
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        mark_working_gpu_level(gpu_timer, level * 2u + 1u);
        ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 1u);
        ::Slic3r::GUI::paint_compute::DispatchCompute(1u, 1u, 1u);
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                          GL_COMMAND_BARRIER_BIT);
        mark_working_gpu_level(gpu_timer, level * 2u + 2u);
        std::swap(current, next);
    }
    if (gpu_timer != nullptr)
        ::glQueryCounter(gpu_timer->ids[2], GL_TIMESTAMP);
    const uint64_t validation_record_count = std::max<uint64_t>(
        root_override_capacity, page_override_capacity);
    const uint64_t validation_group_count = std::max<uint64_t>(1u,
        (validation_record_count +
         kGpuPaintPersistentHierarchyWorkingWorkgroupSize - 1u) /
            kGpuPaintPersistentHierarchyWorkingWorkgroupSize);
    if (validation_group_count > static_cast<uint64_t>(max_group_count)) {
        clear_dispatch_bindings();
        release_work_set(runtime.candidate);
        release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report);
    }
    // MODE_PREPARE_VALIDATION replaces the completed frontier command with an
    // exact GPU-derived root/page validation size. This avoids launching
    // full-capacity threads for short strokes while retaining the host-side
    // maximum-group admission above.
    ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 2u);
    ::Slic3r::GUI::paint_compute::DispatchCompute(1u, 1u, 1u);
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                      GL_COMMAND_BARRIER_BIT);
    ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 3u);
    ::Slic3r::GUI::paint_compute::DispatchComputeIndirect(
        static_cast<GLintptr>(offsetof(
            GpuPaintPersistentHierarchyWorkingControlGpuRecord,
            indirect_args)));
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    ::Slic3r::GUI::paint_compute::Uniform1ui(mode_location, 4u);
    ::Slic3r::GUI::paint_compute::DispatchCompute(1u, 1u, 1u);
    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                      GL_TEXTURE_FETCH_BARRIER_BIT |
                      GL_BUFFER_UPDATE_BARRIER_BIT);
    if (gpu_timer != nullptr)
        ::glQueryCounter(gpu_timer->ids[3], GL_TIMESTAMP);
    const GLenum dispatch_error = ::Slic3r::GUI::paint_compute::GetError();
    clear_dispatch_bindings();
    if (dispatch_error != GL_NO_ERROR) {
        release_work_set(runtime.candidate);
        release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::DispatchFailed,
                    out_report, dispatch_error);
    }

    if (!queue_completion_receipt(runtime, runtime.candidate, update_serial)) {
        release_work_set(runtime.candidate);
        release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed,
                    out_report, ::Slic3r::GUI::paint_compute::GetError());
    }
    if (gpu_timer) {
        gpu_timer->completion_receipt_serial = runtime.candidate.completion_receipt_serial;
        ::glQueryCounter(gpu_timer->ids[4], GL_TIMESTAMP);
    }
    runtime.candidate.completion_fence =
        ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
    if (runtime.candidate.completion_fence) {
        flush_working_submission(runtime.candidate.submission_timing,
            gpu_timer ? gpu_timer->submitted_at_us : PaintProfiling::timestamp_us());
        runtime.candidate.submission_timing.receipt_serial = runtime.candidate.completion_receipt_serial;
        runtime.candidate.submission_timing.adaptive_batch_token = gpu_timer ? gpu_timer->adaptive_batch_token : 0u;
    }
    const GLenum fence_error = ::Slic3r::GUI::paint_compute::GetError();
    if (runtime.candidate.completion_fence == nullptr ||
        fence_error != GL_NO_ERROR) {
        release_work_set(runtime.candidate);
        release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::FenceFailed,
                    out_report, fence_error);
    }
    report.cpu_gl_command_submit_us =
        PaintProfiling::timestamp_us() - cpu_gl_command_submit_started_us;
    runtime.candidate.hierarchy.working_revision = update_serial;
    runtime.candidate.hierarchy.logical_hash = 0u;
    runtime.candidate.hierarchy.wire_hash = 0u;
    runtime.candidate.hierarchy.publication_dispatched = true;
    runtime.candidate.hierarchy.publication_verified = false;
    runtime.candidate.update_serial = update_serial;
    runtime.candidate.adaptive_batch_token = adaptive_batch_token;
    runtime.candidate.incremental_validation_dispatched =
        options.page_native_fast_path;
    runtime.candidate.target_state = wire.target_state;
    runtime.candidate.applied_segment_count = target_segment_count;
    runtime.candidate.requested_segment_count = requested_segment_count;
    runtime.candidate.slice_base_segment_count = applied_segment_count;
    runtime.candidate.height_single_root_slice = height_single_root_slice;
    runtime.candidate.page_cache_next_unit_required_blocks = next_unit_required_blocks;
    runtime.candidate.page_cache_pin_limit_blocks = next_unit_pin_limit;
    runtime.candidate.page_cache_next_unit_dependency_complete = next_unit_dependency_complete;
    runtime.candidate.continuation_pending =
        continuation_slice.continuation_pending;
    runtime.candidate.applied_wire_prefix_hash = target_wire_hash;
    runtime.candidate.wire_base_segment_count =
        runtime.wire_base_segment_count;
    runtime.candidate.seed_update_serial = report.seed_update_serial;
    runtime.candidate.seeded_from_ready = seed_from_ready;
    runtime.candidate.resumed_inactive_ready = resume_candidate;
    runtime.candidate.cloned_ready_seed = seed_shared_root_metadata;
    runtime.candidate.cow_checkpoint_candidate = false;
    runtime.candidate.work_continuation_pending = false;
    runtime.candidate.continuation_frontier_is_a =
        current == runtime.frontier_a_ssbo;
    runtime.candidate.continuation_frontier_count = 0u;
    runtime.candidate.continuation_fixed_root_count = target_root_count;
    runtime.candidate.continuation_max_lod = max_lod;
    runtime.candidate.continuation_history_mode = options.use_history_index ?
        (options.use_incremental_history_index ? 2u : 1u) : 0u;
    runtime.candidate.checkpoint_admission_reason =
        GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
    runtime.candidate.cow_checkpoint_source_page_count = 0u;
    runtime.candidate.dispatch_pending = true;
    runtime.candidate.publication_verified = false;
    if (next_unit_required_blocks > next_unit_pin_limit && next_unit_archive_id != 0u &&
        wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::HeightRange)) {
        // P and predicted union were sampled together, after admission and before submission.
        // The next unit has not been attempted; its own dependency count is unknown.
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_height_pin_precheck schema=1 observation_only=1"
                << " sampling=next_unit_precheck operation=height_range"
                << " dependency_basis=archive_root_metadata_only prediction_scope=next_single_unit_union"
                << " metadata_sample=dispatch_after_admission receipt_observed=0 result=predicted_pin_pressure"
                << " stroke_id=" << runtime.stroke_id
                << " runtime_id=" << reinterpret_cast<uintptr_t>(&runtime)
                << " runtime_incarnation=" << runtime.observation_incarnation
                << " archive_id=" << next_unit_archive_id << " archive_revision=" << next_unit_archive_revision
                << " generation=" << next_unit_generation << " allocator_epoch=" << runtime.source.allocator_epoch
                << " update_serial=" << update_serial << " wire_hash=" << runtime.latest_requested_wire_hash
                << " wire_base=" << runtime.candidate.wire_base_segment_count
                << " applied=" << runtime.candidate.slice_base_segment_count
                << " target=" << runtime.candidate.applied_segment_count
                << " receipt_serial=" << runtime.candidate.completion_receipt_serial
                << " next_unit_index=" << runtime.candidate.applied_segment_count
                << " retained_blocks=" << next_unit_retained_blocks
                << " predicted_union_blocks=" << next_unit_required_blocks
                << " pin_limit_blocks=" << next_unit_pin_limit
                << " draw_reserve_blocks=" << next_unit_draw_reserve_blocks
                << " unit_blocks=unknown overlap_blocks=unknown retained_outside_unit_blocks=unknown unit_new_blocks=unknown"
                << " closure_complete=unknown safe_unpin_blocks=unknown compute_exact_read_blocks=unknown"
                << " cow_future_blocks=unknown work_future_blocks=unknown draw_future_blocks=unknown rollback_blocks=unknown";
        });
    }
    report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
    report.root_count = runtime.source.root_count;
    report.page_capacity = page_capacity;
    report.cow_root_override_capacity = root_override_capacity;
    report.cow_override_page_capacity = page_override_capacity;
    report.cow_override_bytes = cow_override_bytes;
    populate_working_evidence_report(report, runtime.candidate);
    out_report = report;
    return report.status;
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_poll(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report)
{
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    const ScopedWorkingPollTiming timing(runtime, report, out_report);
    LayeredWorkingState& layers = layered_state(runtime);
    populate_wire_compaction_report(runtime, report);
    report.previous_ready_preserved = runtime.ready.publication_verified;
    populate_working_evidence_report(report, runtime.candidate);
    report.cow_root_override_capacity =
        runtime.candidate.cow_root_override_capacity;
    report.cow_override_page_capacity =
        runtime.candidate.cow_override_page_capacity;
    report.cow_local_page_max_capacity =
        runtime.cow_override_page_max_capacity;
    report.cow_device_page_ceiling =
        runtime.cow_device_page_ceiling;
    if (runtime.candidate.incremental_validation_dispatched) {
        report.validation_dirty_root_word_count = static_cast<uint32_t>(
            (static_cast<uint64_t>(
                 runtime.candidate.cow_root_override_capacity) + 31u) / 32u);
        report.validation_dirty_page_word_count = static_cast<uint32_t>(
            (static_cast<uint64_t>(
                 runtime.candidate.cow_override_page_capacity) + 31u) / 32u);
    }
    report.sealed_private_drain =
        runtime.height_fast_drain_input_frozen || brush_input_seal_is_current(runtime);
    report.cow_override_bytes = runtime.candidate.cow_override_bytes;
    report.root_count = runtime.candidate.hierarchy.root_count;
    report.page_capacity = runtime.candidate.hierarchy.page_capacity;
    report.cow_checkpoint_count = runtime.cow_checkpoint_count;
    report.cow_checkpoint_source_page_count =
        runtime.candidate.cow_checkpoint_source_page_count;
    report.cow_checkpoint_no_progress =
        runtime.cow_checkpoint_no_progress;
    if (!bind_owner(runtime)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::WrongThread,
                    out_report);
    }
    if (layers.height_replay_publication_pending)
        return replay_publication_observed(runtime, layers, out_report);
    if (layers.height_replay_job)
        return replay_poll(runtime, layers, out_report);
    const uint64_t timer_queries_started_us = PaintProfiling::timestamp_us();
    poll_working_gpu_timer_queries(runtime);
    report.cpu_poll_timer_queries_us = PaintProfiling::timestamp_us() - timer_queries_started_us;
    if (layers.archive_checkpoint)
        return poll_archive_checkpoint(runtime, out_report);

    if (!runtime.candidate.dispatch_pending ||
        runtime.candidate.completion_fence == nullptr) {
        populate_working_evidence_report(report, runtime.ready);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::NoCandidate,
                    out_report);
    }
    report.update_serial = runtime.candidate.update_serial;
    report.seeded_from_ready = runtime.candidate.seeded_from_ready;
    report.resumed_inactive_ready =
        runtime.candidate.resumed_inactive_ready;
    report.cloned_ready_seed = runtime.candidate.cloned_ready_seed;
    report.seed_update_serial = runtime.candidate.seed_update_serial;
    report.requested_segment_count =
        runtime.candidate.requested_segment_count;
    report.applied_segment_count =
        runtime.candidate.applied_segment_count;
    report.slice_base_segment_count =
        runtime.candidate.slice_base_segment_count;
    report.slice_segment_count =
        runtime.candidate.applied_segment_count >=
                runtime.candidate.slice_base_segment_count ?
            runtime.candidate.applied_segment_count -
                runtime.candidate.slice_base_segment_count : 0u;
    report.continuation_pending =
        runtime.candidate.continuation_pending;
    report.continuation_pause_count = runtime.continuation_pause_count;
    const bool checkpoint_candidate =
        runtime.candidate.cow_checkpoint_candidate;
    report.admission_reason =
        runtime.candidate.checkpoint_admission_reason;
    report.cow_checkpoint_requested = checkpoint_candidate;
    if (checkpoint_candidate) {
        report.cow_checkpoint_page_capacity =
            runtime.candidate.cow_override_page_capacity;
    }
    const uint64_t fence_poll_started_us = PaintProfiling::timestamp_us();
    const GLenum wait = ::Slic3r::GUI::paint_compute::ClientWaitSync(runtime.candidate.completion_fence,
                                           0u, 0u);
    observe_working_submission(runtime.candidate.submission_timing, wait,
        runtime.stroke_id, "candidate", runtime.candidate.completion_receipt_serial,
        fence_poll_started_us);
    runtime.progress_fences.observe(PaintProfiling::timestamp_us(),
        runtime.candidate.completion_receipt_serial, runtime.candidate.update_serial, "candidate",
        wait == GL_TIMEOUT_EXPIRED ? GpuPaintProgressFenceResult::Pending :
        wait == GL_WAIT_FAILED ? GpuPaintProgressFenceResult::Failed : GpuPaintProgressFenceResult::Ready);
    report.cpu_poll_fence_us = PaintProfiling::timestamp_us() - fence_poll_started_us;
    if (wait == GL_TIMEOUT_EXPIRED) {
        report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Pending;
        out_report = report;
        return report.status;
    }
    if (wait == GL_WAIT_FAILED) {
        const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
        release_work_set(runtime.candidate);
        release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::PublicationRejected,
                    out_report, error);
    }
    ::Slic3r::GUI::paint_compute::DeleteSync(runtime.candidate.completion_fence);
    runtime.candidate.completion_fence = nullptr;

    CopyBirthCompletionReceipt receipt;
    const uint64_t observed_receipt_serial = runtime.candidate.completion_receipt_serial;
    const uint64_t receipt_read_started_us = PaintProfiling::timestamp_us();
    const bool receipt_matches = runtime.candidate.completion_receipt_serial != 0u &&
        runtime.candidate.completion_receipt_serial == runtime.completion_receipt_serial &&
        runtime.completion_receipt_header_ssbo == runtime.candidate.hierarchy.header_ssbo &&
        runtime.completion_receipt_stroke_id == runtime.stroke_id &&
        runtime.completion_receipt_update_serial == runtime.candidate.update_serial &&
        runtime.completion_receipt_diagnostic_variant == runtime.diagnostic_variant &&
        runtime.completion_receipt_capacity_bytes == completion_receipt_bytes(runtime.diagnostic_variant);
    const bool receipt_read = receipt_matches &&
        read_buffer(runtime.completion_receipt_ssbo,
                    completion_receipt_bytes(runtime.diagnostic_variant), &receipt);
    report.cpu_poll_receipt_read_us = PaintProfiling::timestamp_us() - receipt_read_started_us;
    runtime.candidate.completion_receipt_serial = 0u;
    if (!receipt_read) {
        const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
        release_work_set(runtime.candidate);
        if (runtime.append_rebase_relocation_in_flight)
            release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::HeaderReadbackFailed,
                    out_report, error);
    }
    const auto& header = receipt.prefix.header;
    const auto& control = receipt.prefix.control;
    if (runtime.candidate.dispatch_evidence_layout != GpuPaintDispatchEvidenceLayout::PageDirtyBitmap) {
        if (runtime.append_rebase_relocation_in_flight)
            release_scratch_buffers(runtime);
        release_work_set(runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::PublicationRejected,
                    out_report);
    }
    report.observed_publication_state = header.publication_state;
    report.allocation_count = header.allocation_count;
    report.cow_root_override_count = header.reserved2;
    report.cow_override_page_count = header.allocation_count;
    report.validation_ready_page_count =
        header.validation_ready_page_count;
    report.error_flags = control.error_flags;
    report.overflow_flags = control.overflow_flags;
    report.diagnostic_slot = control.reserved0;
    report.visited_cell_count = control.visited_cell_count;
    report.segment_cell_test_count = control.segment_cell_test_count;
    report.level_pass_count = control.level_pass_count;
    report.work_quota_pass = control.work_quota_pass;
    report.carried_frontier_count = control.carried_frontier_count;
    report.work_cursor_suspended = control.work_cursor_suspended;
    report.state_write_count = control.state_write_count;
    report.uniform_override_count = control.uniform_override_count;
    report.boundary_terminal_count = control.boundary_terminal_count;
    if (runtime.append_rebase_relocation_in_flight && control.error_flags == 0u) {
        // The completed fence covers both wire relocation and refinement.
        runtime.append_rebase_relocation_in_flight = false;
    }
    uint32_t expected_base_page_capacity = 0u;
    uint32_t expected_page_capacity = 0u;
    const bool candidate_page_layout_valid =
        candidate_page_layout_is_valid(
            runtime, layers, expected_base_page_capacity,
            expected_page_capacity);
    // free_base is the start of this candidate's private allocator, not
    // necessarily the end of Phase-0. For a layered publication the immutable
    // parent's complete reserved range sits between Phase-0 and this delta, so
    // validating against source.page_capacity would reject every first shared-
    // base publication even though the shader produced a sound global layout.
    const bool ready = candidate_page_layout_valid &&
        header.header_version ==
                           kGpuPaintPersistentHierarchyGpuHeaderVersion &&
        header.image_version == kGpuPaintPersistentHierarchyImageVersion &&
        header.sparse_abi_version == kGpuPaintSparseAbiVersion &&
        header.root_count == runtime.source.root_count &&
        header.page_capacity == expected_page_capacity &&
        combine_u64(header.working_revision_lo,
                    header.working_revision_hi) ==
            runtime.candidate.update_serial &&
        header.publication_state == static_cast<uint32_t>(
            GpuPaintPersistentHierarchyPublicationState::Ready) &&
        header.validation_error_count == 0u && header.exhausted == 0u &&
        header.pending_request_count == 0u &&
        header.reserved2 <= runtime.candidate.cow_root_override_capacity &&
        header.free_base == expected_base_page_capacity &&
        header.free_count ==
            runtime.candidate.cow_override_page_capacity &&
        header.allocation_cursor <=
            runtime.candidate.cow_override_page_capacity &&
        header.allocation_count == header.allocation_cursor &&
        control.error_flags == 0u &&
        control.overflow_flags == 0u && control.exhausted == 0u &&
        control.current_count == 0u && control.next_count == 0u;
    report.diagnostic_variant = runtime.diagnostic_variant;
    if (runtime.diagnostic_variant == GpuPaintWorkingDiagnosticVariant::CopyBirthV1) {
        // This tail was copied before the same physical-dispatch fence as the
        // unchanged header/control prefix. Never read the mutable live tail or
        // derive births from cumulative window allocation/reuse counters.
        const auto& tail = receipt.diagnostic;
        report.copy_birth_diagnostic_observed = true;
        report.copy_birth_diagnostic_reason = checkpoint_candidate ? "checkpoint_not_refinement" :
            tail.schema != 0x43420001u ? "schema" :
            tail.reserved != 0u ? "reserved" :
            tail.wrapped != 0u ? "counter_wrap" :
            tail.inherited_copy_events > control.allocation_count ? "copy_exceeds_allocation" : "valid";
        report.copy_birth_diagnostic_valid = !checkpoint_candidate &&
            tail.schema == 0x43420001u && tail.reserved == 0u && tail.wrapped == 0u &&
            tail.inherited_copy_events <= control.allocation_count;
        if (report.copy_birth_diagnostic_valid) {
            report.accounted_inherited_copy_events = tail.inherited_copy_events;
            report.accounted_uniform_birth_events = control.allocation_count - tail.inherited_copy_events;
        }
        // Completed branch events can be observed on failed GPU attempts. They
        // do not grant readiness, publication success, unique-page identity or
        // permission to unpin any retained checkpoint owner.
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_copy_birth_observation schema=copy_birth_observation_v1"
                << " variant=copy_birth_v1 counter_scope=physical_dispatch"
                << " diagnostic_valid=" << PaintProfiling::bool_flag(report.copy_birth_diagnostic_valid)
                << " reason=" << report.copy_birth_diagnostic_reason
                << " runtime_id=" << reinterpret_cast<uintptr_t>(&runtime)
                << " runtime_incarnation=" << runtime.observation_incarnation
                << " source_header=" << runtime.source.header_ssbo
                << " allocator_epoch_lo=" << header.allocator_epoch_lo
                << " allocator_epoch_hi=" << header.allocator_epoch_hi
                << " stroke_id=" << runtime.stroke_id
                << " update_serial=" << runtime.candidate.update_serial
                << " receipt_serial=" << observed_receipt_serial
                << " work_kind=" << (checkpoint_candidate ? "checkpoint" : "refinement")
                << " header=" << runtime.candidate.hierarchy.header_ssbo
                << " program=" << runtime.completion_receipt_program
                << " root_count=" << runtime.source.root_count
                << " wire_base_segment_count=" << runtime.candidate.wire_base_segment_count
                << " slice_base_segment_count=" << runtime.candidate.slice_base_segment_count
                << " slice_segment_count=" << report.slice_segment_count
                << " dispatch_allocation_count=" << control.allocation_count;
            if (report.copy_birth_diagnostic_valid) {
                log << " accounted_inherited_copy_events=" << report.accounted_inherited_copy_events
                    << " accounted_uniform_birth_events=" << report.accounted_uniform_birth_events;
            } else {
                log << " accounted_inherited_copy_events=unknown accounted_uniform_birth_events=unknown";
            }
            log << " tail_schema=" << tail.schema
                << " tail_wrap=" << tail.wrapped
                << " tail_reserved=" << tail.reserved
                << " raw_copy_events=" << tail.inherited_copy_events
                << " control_bytes=" << control_storage_bytes(runtime.diagnostic_variant)
                << " receipt_bytes=" << completion_receipt_bytes(runtime.diagnostic_variant)
                << " gpu_ready=" << PaintProfiling::bool_flag(ready)
                << " error_flags=" << control.error_flags
                << " overflow_flags=" << control.overflow_flags
                << " publication_success=unknown unique_pages=unknown necessary_splits=unknown safe_unpin_blocks=unknown";
        });
    }
    // Physical dispatch counters come from the already-matched frozen receipt.
    // GPU readiness is not final authority publication or input readiness.
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_work_receipt_observation schema=work_receipt_observation_v2"
            << " receipt_observed=1 counter_scope=physical_dispatch"
            << " runtime_id=" << reinterpret_cast<uintptr_t>(&runtime)
            << " runtime_incarnation=" << runtime.observation_incarnation
            << " stroke_id=" << runtime.stroke_id
            << " update_serial=" << runtime.candidate.update_serial
            << " receipt_serial=" << observed_receipt_serial
            << " work_kind=" << (checkpoint_candidate ? "checkpoint" : "refinement")
            << " source_header=" << runtime.source.header_ssbo
            << " header=" << runtime.candidate.hierarchy.header_ssbo
            << " allocator_epoch_lo=" << header.allocator_epoch_lo
            << " allocator_epoch_hi=" << header.allocator_epoch_hi
            << " root_count=" << runtime.source.root_count
            << " wire_base_segment_count=" << runtime.candidate.wire_base_segment_count
            << " slice_base_segment_count=" << runtime.candidate.slice_base_segment_count
            << " slice_segment_count=" << report.slice_segment_count
            << " dispatch_allocation_count=" << control.allocation_count
            << " level_pass_count=" << control.level_pass_count
            << " work_quota_pass=" << control.work_quota_pass
            << " carried_frontier_count=" << control.carried_frontier_count
            << " work_cursor_suspended=" << control.work_cursor_suspended
            << " reuse_events=" << control.reused_page_count
            << " window_allocation_count=" << header.allocation_count
            << " window_allocation_cursor=" << header.allocation_cursor
            << " gpu_ready=" << PaintProfiling::bool_flag(ready)
            << " error_flags=" << control.error_flags
            << " overflow_flags=" << control.overflow_flags
            << " split_pages=unknown inherited_copy_pages=unknown reused_unique_pages=unknown";
    });
    if (!ready) {
        if (runtime.height_fast_drain_sample_batch_token ==
                runtime.candidate.adaptive_batch_token &&
            runtime.height_fast_drain_sample_update_serial ==
            runtime.candidate.update_serial)
            clear_height_fast_drain_gpu_sample(runtime);
        const bool cow_pages_can_grow =
            !checkpoint_candidate && runtime.candidate.cow_override_page_capacity != 0u &&
            header.allocation_count >= runtime.candidate.cow_override_page_capacity &&
            runtime.candidate.cow_override_page_capacity < runtime.cow_override_page_max_capacity &&
            report.cow_root_override_capacity != 0u &&
            report.cow_root_override_count <= report.cow_root_override_capacity;
        const bool frontier_growth_pause =
            gpu_paint_persistent_hierarchy_frontier_growth_allowed(
                control.error_flags, control.overflow_flags,
                static_cast<uint32_t>(runtime.frontier_capacity), cow_pages_can_grow);
        if (frontier_growth_pause) {
            if ((control.overflow_flags & kGpuPaintPersistentHierarchyWorkingOverflowCowOverride) != 0u) {
                const bool layered_ready = layers.shared_base_valid && layers.ready_uses_shared_base &&
                    layers.ready_generation == layers.generation && runtime.ready.publication_verified &&
                    !runtime.ready.dispatch_pending && runtime.ready.cow_override_page_count != 0u;
                if (layered_ready) {
                    // A new COW size cannot parent both the shared base and its
                    // READY delta. Preserve that entire prefix via checkpoint,
                    // just as the pure-COW overflow path below does.
                    runtime.cow_override_page_capacity_hint =
                        gpu_paint_persistent_hierarchy_checkpoint_growth_preference(
                            runtime.candidate.cow_override_page_capacity, header.allocation_cursor,
                            runtime.cow_override_page_capacity_hint, runtime.cow_override_page_max_capacity);
                    runtime.cow_checkpoint_required = true;
                    runtime.cow_checkpoint_page_capacity_hint = 0u;
                    runtime.checkpoint_admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::CowCapacity;
                    report.cow_checkpoint_requested = true;
                    report.cow_checkpoint_count = runtime.cow_checkpoint_count + 1u;
                    report.cow_checkpoint_page_capacity = runtime.ready.cow_override_page_capacity;
                } else {
                    runtime.cow_override_page_growth_floor = gpu_paint_persistent_hierarchy_cow_retry_floor(
                        runtime.candidate.cow_override_page_capacity, header.allocation_cursor,
                        runtime.cow_override_page_growth_floor, runtime.cow_override_page_max_capacity);
                    runtime.cow_override_page_capacity_hint = std::max(
                        runtime.cow_override_page_capacity_hint, runtime.cow_override_page_growth_floor);
                    ++report.cow_override_capacity_grow_count;
                }
            }
            const uint32_t current_capacity =
                static_cast<uint32_t>(runtime.frontier_capacity);
            const uint32_t growth = std::max<uint32_t>(
                65'536u, current_capacity / 4u);
            runtime.frontier_capacity_hint =
                current_capacity >
                        kGpuPaintPersistentHierarchyWorkingMaxFrontier - growth ?
                    kGpuPaintPersistentHierarchyWorkingMaxFrontier :
                    current_capacity + growth;
            ++runtime.frontier_capacity_grow_count;
            if (report.slice_segment_count != 0u) {
                if (layers.frontier_growth_stroke_id != runtime.stroke_id ||
                    layers.frontier_growth_slice_segment_count == 0u)
                    layers.frontier_growth_slice_segment_count = report.slice_segment_count;
                else
                    layers.frontier_growth_slice_segment_count = std::min(
                        layers.frontier_growth_slice_segment_count, report.slice_segment_count);
                layers.frontier_growth_stroke_id = runtime.stroke_id;
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_capacity_retry stroke_id=" << runtime.stroke_id
                    << " overflow_flags=" << control.overflow_flags
                    << " frontier_capacity=" << current_capacity
                    << " next_frontier_capacity=" << runtime.frontier_capacity_hint
                    << " frontier_growth_slice_segment_count=" << report.slice_segment_count
                    << " frontier_demand_slice_segment_count=" << layers.frontier_growth_slice_segment_count
                    << " cow_page_growth_floor=" << runtime.cow_override_page_growth_floor
                    << " result=paused_capacity_growth";
            });
            ++runtime.continuation_pause_count;
            report.frontier_capacity = runtime.frontier_capacity_hint;
            report.frontier_capacity_grow_count =
                runtime.frontier_capacity_grow_count;
            report.continuation_pause_count =
                runtime.continuation_pause_count;
            report.continuation_pending = true;
            release_work_set(runtime.candidate);
            report.status =
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
            out_report = report;
            return report.status;
        }
        const uint32_t scheduled_levels = runtime.candidate.continuation_max_lod + 1u;
        const bool suspended_schedule_valid = control.work_cursor_suspended == 0u ||
            (control.work_cursor_suspended == 1u && control.level_pass_count > 0u &&
             control.level_pass_count <= scheduled_levels &&
             control.work_quota_pass == control.level_pass_count &&
             control.carried_frontier_count == 0u);
        const bool work_cursor_pause = suspended_schedule_valid &&
            gpu_paint_work_overflow_is_cursor_resumable(
                control.error_flags,
                control.overflow_flags, control.current_count,
                static_cast<uint32_t>(runtime.frontier_capacity)) &&
            runtime.candidate.continuation_fixed_root_count != 0u;
        if (work_cursor_pause) {
            // The host submitted the full ping-pong schedule. A suspended GPU
            // stopped swapping at its quota pass; recover that exact buffer
            // from the already completed receipt, without a hot-path readback.
            if (control.work_cursor_suspended != 0u &&
                ((scheduled_levels - control.level_pass_count) & 1u) != 0u)
                runtime.candidate.continuation_frontier_is_a =
                    !runtime.candidate.continuation_frontier_is_a;
            ++runtime.continuation_pause_count;
            runtime.candidate.dispatch_pending = false;
            runtime.candidate.work_continuation_pending = true;
            runtime.candidate.continuation_frontier_count =
                control.current_count;
            runtime.candidate.continuation_pending = true;
            runtime.candidate.hierarchy.publication_dispatched = false;
            runtime.candidate.hierarchy.publication_verified = false;
            report.continuation_pause_count =
                runtime.continuation_pause_count;
            report.continuation_pending = true;
            report.work_cursor_continuation = true;
            report.status =
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
            out_report = report;
            return report.status;
        }
        const bool cow_only_overflow =
            control.error_flags == 0u &&
            control.overflow_flags ==
                kGpuPaintPersistentHierarchyWorkingOverflowCowOverride;
        const bool cow_roots_available =
            report.cow_root_override_capacity != 0u &&
            report.cow_root_override_count <=
                report.cow_root_override_capacity;
        // Page growth must preserve both the immutable parent and READY's
        // local delta; this qualification is independent of process records.
        const bool ready_has_current_shared_base =
            layers.shared_base_valid && layers.ready_uses_shared_base &&
            layers.ready_generation == layers.generation &&
            ready_page_layout_is_valid(runtime, &layers);
        const uint32_t known_capacity_flags = kGpuPaintPersistentHierarchyWorkingOverflowCowOverride |
            kGpuPaintPersistentHierarchyWorkingOverflowWork | kGpuPaintPersistentHierarchyWorkingOverflowFrontier;
        const bool root_capacity_overflow = control.error_flags == 0u &&
            (control.overflow_flags & kGpuPaintPersistentHierarchyWorkingOverflowCowOverride) != 0u &&
            (control.overflow_flags & ~known_capacity_flags) == 0u;
        const bool root_window_overflow = !checkpoint_candidate && root_capacity_overflow &&
            runtime.candidate.incremental_validation_dispatched &&
            runtime.cow_root_override_max_capacity != 0u &&
            report.cow_root_override_capacity != 0u && !cow_roots_available &&
            !runtime.append_rebase_relocation_in_flight;
        if (root_window_overflow) {
            const uint32_t next_capacity = gpu_paint_persistent_hierarchy_checkpoint_growth_preference(
                report.cow_root_override_capacity, report.cow_root_override_count,
                runtime.cow_root_override_capacity_hint, runtime.cow_root_override_max_capacity);
            const bool ready_delta = runtime.ready.cow_root_override_count != 0u ||
                runtime.ready.cow_override_page_count != 0u;
            const bool checkpoint_ready = ready_has_current_shared_base && ready_delta &&
                runtime.ready.publication_verified && runtime.ready.applied_segment_count != 0u &&
                !runtime.ready.dispatch_pending && !runtime.ready.work_continuation_pending &&
                !runtime.cow_checkpoint_no_progress;
            if (checkpoint_ready || (!ready_delta && next_capacity > report.cow_root_override_capacity)) {
                // A larger allocation alone cannot inherit parent + READY delta.
                // Archive that verified prefix first, including root-only edits;
                // discard only the failed candidate and replay its accepted suffix.
                runtime.cow_root_override_capacity_hint = next_capacity;
                runtime.cow_checkpoint_required = checkpoint_ready;
                runtime.cow_checkpoint_page_capacity_hint = 0u;
                runtime.checkpoint_admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::CowCapacity;
                report.cow_checkpoint_requested = checkpoint_ready;
                report.cow_checkpoint_count = runtime.cow_checkpoint_count + (checkpoint_ready ? 1u : 0u);
                report.continuation_pending = true;
                report.continuation_pause_count = ++runtime.continuation_pause_count;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_cow_root_recovery result=paused"
                        << " stroke_id=" << runtime.stroke_id << " root_count=" << report.cow_root_override_count
                        << " root_capacity=" << report.cow_root_override_capacity
                        << " resume_capacity=" << next_capacity << " checkpoint=" << checkpoint_ready
                        << " ready_applied_segments=" << runtime.ready.applied_segment_count;
                });
                release_work_set(runtime.candidate);
                report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
                out_report = report;
                return report.status;
            }
        }
        const bool layered_growth_would_drop_ready_delta =
            !checkpoint_candidate && cow_only_overflow &&
            report.cow_override_page_capacity != 0u &&
            report.cow_override_page_capacity <
                runtime.cow_override_page_max_capacity &&
            cow_roots_available && ready_has_current_shared_base &&
            runtime.ready.publication_verified &&
            !runtime.ready.dispatch_pending &&
            runtime.ready.cow_override_page_count != 0u;
        if (layered_growth_would_drop_ready_delta) {
            // READY already consists of immutable parent + local delta. A
            // larger ordinary CANDIDATE cannot use that complete READY as its
            // parent without creating a third lookup layer, and seeding from
            // shared_base alone would silently discard the visible local
            // prefix. Flatten the complete READY first. The checkpoint keeps
            // the old READY renderable until its compact replacement is
            // publication-verified, after which wire rebase restores a flat,
            // append-compatible lineage and resets the temporary slice
            // throttle. This one bounded scan is substantially cheaper than
            // replaying a long suffix (twice through ping-pong) after growth.
            runtime.cow_override_page_capacity_hint =
                gpu_paint_persistent_hierarchy_checkpoint_growth_preference(
                    runtime.candidate.cow_override_page_capacity, header.allocation_cursor,
                    runtime.cow_override_page_capacity_hint, runtime.cow_override_page_max_capacity);
            runtime.cow_checkpoint_required = true;
            runtime.cow_checkpoint_page_capacity_hint = 0u;
            runtime.checkpoint_admission_reason =
                GpuPaintPersistentHierarchyWorkingAdmissionReason::CowCapacity;
            ++runtime.continuation_pause_count;
            report.continuation_pause_count =
                runtime.continuation_pause_count;
            report.continuation_pending = true;
            report.cow_checkpoint_requested = true;
            report.cow_checkpoint_count = runtime.cow_checkpoint_count + 1u;
            report.cow_checkpoint_page_capacity =
                runtime.ready.cow_override_page_capacity;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_layered_growth_checkpoint"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=paused_checkpoint_first"
                    << " update_serial=" << report.update_serial
                    << " ready_update_serial="
                    << runtime.ready.update_serial
                    << " ready_applied_segment_count="
                    << runtime.ready.applied_segment_count
                    << " rejected_candidate_applied_segment_count="
                    << runtime.candidate.applied_segment_count
                    << " ready_page_count="
                    << runtime.ready.cow_override_page_count
                    << " ready_page_capacity="
                    << runtime.ready.cow_override_page_capacity
                    << " parent_page_count="
                    << layers.shared_base.cow_override_page_count
                    << " resume_page_capacity_preference="
                    << runtime.cow_override_page_capacity_hint;
            });
            release_work_set(runtime.candidate);
            report.status =
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
            out_report = report;
            return report.status;
        }
        const bool checkpoint_page_capacity_overflow =
            checkpoint_candidate && cow_only_overflow &&
            cow_roots_available &&
            runtime.candidate.cow_override_page_capacity != 0u;
        if (checkpoint_page_capacity_overflow) {
            const uint32_t current =
                runtime.candidate.cow_override_page_capacity;
            // allocation_cursor counts every attempted reservation, including
            // the first failed atomicAdd. It is therefore a stronger retry
            // floor than allocation_count, which stops at successful pages.
            // Keep this checkpoint-specific: feeding a cumulative flattening
            // requirement back into the ordinary suffix hint would destroy the
            // bounded active-window property on every later mouse sample.
            const uint32_t next_after_current =
                current == std::numeric_limits<uint32_t>::max() ?
                    current : current + 1u;
            const uint32_t observed_required = std::max(
                next_after_current, header.allocation_cursor);
            if (observed_required > current) {
                runtime.cow_checkpoint_page_capacity_hint =
                    observed_required;
                runtime.cow_checkpoint_required = true;
                ++runtime.continuation_pause_count;
                report.continuation_pause_count =
                    runtime.continuation_pause_count;
                report.continuation_pending = true;
                report.cow_checkpoint_requested = true;
                report.cow_checkpoint_capacity_growth_requested = true;
                report.cow_checkpoint_retry_floor = observed_required;
                report.cow_checkpoint_exceeds_local_max =
                    observed_required >
                        runtime.cow_override_page_max_capacity;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_persistent_hierarchy_checkpoint_capacity_plan"
                        << " stroke_id=" << runtime.stroke_id
                        << " result=paused_strict_growth"
                        << " update_serial=" << report.update_serial
                        << " current_checkpoint_page_capacity=" << current
                        << " allocation_cursor="
                        << header.allocation_cursor
                        << " allocation_count=" << header.allocation_count
                        << " selected_checkpoint_page_capacity="
                        << observed_required
                        << " local_suffix_page_max_capacity="
                        << runtime.cow_override_page_max_capacity
                        << " exceeds_local_suffix_max="
                        << (report.cow_checkpoint_exceeds_local_max ? 1 : 0);
                });
                release_work_set(runtime.candidate);
                report.status =
                    GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
                out_report = report;
                return report.status;
            }
        }
        const bool cow_pages_at_max =
            report.cow_override_page_capacity != 0u &&
            report.cow_override_page_count >=
                report.cow_override_page_capacity &&
            report.cow_override_page_capacity >=
                runtime.cow_override_page_max_capacity;
        const bool cow_checkpoint_available =
            !checkpoint_candidate && !runtime.cow_checkpoint_no_progress &&
            cow_only_overflow && cow_pages_at_max && cow_roots_available &&
            runtime.ready.publication_verified &&
            runtime.ready.cow_override_page_count != 0u;
        const auto pause_for_full_cow_checkpoint =
            [&](bool before_slice_reduction) {
                runtime.cow_checkpoint_required = true;
                runtime.checkpoint_admission_reason =
                    GpuPaintPersistentHierarchyWorkingAdmissionReason::
                        CowCapacity;
                ++runtime.continuation_pause_count;
                report.continuation_pause_count =
                    runtime.continuation_pause_count;
                report.continuation_pending = true;
                report.cow_checkpoint_requested = true;
                report.cow_checkpoint_count =
                    runtime.cow_checkpoint_count + 1u;
                report.cow_checkpoint_page_capacity =
                    runtime.ready.cow_override_page_capacity;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_persistent_hierarchy_full_page_checkpoint"
                        << " stroke_id=" << runtime.stroke_id
                        << " result="
                        << (before_slice_reduction ?
                                "paused_checkpoint_before_reduce" :
                                "paused_checkpoint_after_min_slice")
                        << " update_serial=" << report.update_serial
                        << " rejected_slice_segment_count="
                        << report.slice_segment_count
                        << " preserved_segment_batch_limit="
                        << (runtime.candidate.height_single_root_slice ?
                            runtime.continuation_height_root_limit : runtime.continuation_segment_batch_limit)
                        << " ready_applied_segment_count="
                        << runtime.ready.applied_segment_count
                        << " ready_page_count="
                        << runtime.ready.cow_override_page_count
                        << " rejected_page_count="
                        << report.cow_override_page_count
                        << " page_capacity="
                        << report.cow_override_page_capacity;
                });
                release_work_set(runtime.candidate);
                report.status =
                    GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
                out_report = report;
                return report.status;
            };
        // Smaller slices cannot enlarge a Page-native window at its hard
        // maximum. Materialize the nonempty exact READY prefix to reclaim its
        // consumed capacity before repeating the rejected suffix. Keep the
        // batch quantum until verified checkpoint publication installs the new
        // immutable base and, for an advancing Brush prefix, rearms batching.
        if ((runtime.height_fast_drain_adaptive_batching && cow_checkpoint_available) ||
            gpu_paint_should_checkpoint_full_cow_window_before_slice_reduction(report,
                runtime.candidate.incremental_validation_dispatched, checkpoint_candidate,
                runtime.cow_checkpoint_no_progress, runtime.ready,
                runtime.cow_override_page_max_capacity))
            return pause_for_full_cow_checkpoint(true);
        const bool retryable_segment_slice =
            gpu_paint_should_reduce_persistent_hierarchy_segment_slice(
                control.error_flags,
                control.overflow_flags, report.slice_segment_count);
        if (retryable_segment_slice) {
            const uint32_t previous_slice_segment_count =
                report.slice_segment_count;
            auto& retry_limit = runtime.candidate.height_single_root_slice ?
                runtime.continuation_height_root_limit : runtime.continuation_segment_batch_limit;
            retry_limit = std::max<uint32_t>(
                1u, report.slice_segment_count / 2u);
            ++runtime.continuation_pause_count;
            report.continuation_pause_count =
                runtime.continuation_pause_count;
            report.continuation_pending = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_segment_slice_plan"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=paused_reduced"
                    << " update_serial=" << report.update_serial
                    << " overflow_flags=" << control.overflow_flags
                    << " previous_slice_segment_count="
                    << previous_slice_segment_count
                    << " selected_segment_batch_limit="
                    << retry_limit
                    << " cow_page_count="
                    << report.cow_override_page_count
                    << " cow_page_capacity="
                    << report.cow_override_page_capacity;
            });
            release_work_set(runtime.candidate);
            report.status =
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
            out_report = report;
            return report.status;
        }
        if (cow_checkpoint_available)
            return pause_for_full_cow_checkpoint(false);
        if ((control.overflow_flags &
             kGpuPaintPersistentHierarchyWorkingOverflowCowOverride) != 0u &&
            runtime.candidate.cow_override_page_capacity <
                runtime.cow_override_page_max_capacity) {
            const uint32_t current =
                runtime.candidate.cow_override_page_capacity;
            const uint32_t grown =
                current > runtime.cow_override_page_max_capacity / 2u ?
                    runtime.cow_override_page_max_capacity : current * 2u;
            runtime.cow_override_page_growth_floor =
                gpu_paint_persistent_hierarchy_cow_retry_floor(
                    current, header.allocation_cursor,
                    runtime.cow_override_page_growth_floor,
                    runtime.cow_override_page_max_capacity);
            runtime.cow_override_page_capacity_hint = std::max(
                runtime.cow_override_page_growth_floor, grown);
            ++report.cow_override_capacity_grow_count;
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_publication_validation"
                << " stroke_id=" << runtime.stroke_id
                << " result=rejected"
                << " update_serial=" << report.update_serial
                << " layered_layout_valid="
                << (candidate_page_layout_valid ? 1 : 0)
                << " uses_shared_base="
                << (layers.candidate_uses_shared_base ? 1 : 0)
                << " parent_is_ready="
                << (layers.candidate_parent_is_ready ? 1 : 0)
                << " observed_free_base=" << header.free_base
                << " expected_free_base=" << expected_base_page_capacity
                << " observed_page_capacity=" << header.page_capacity
                << " expected_page_capacity=" << expected_page_capacity
                << " source_page_capacity=" << runtime.source.page_capacity
                << " local_page_capacity="
                << runtime.candidate.cow_override_page_capacity
                << " error_flags=" << control.error_flags
                << " overflow_flags=" << control.overflow_flags;
        });
        release_work_set(runtime.candidate);
        if (runtime.append_rebase_relocation_in_flight) {
            // A shader error may originate in relocation itself. The GPU copy
            // is not reversible and host pending intent was consumed at queue
            // time, so discard the arena instead of risking a second subtract
            // or a mixed old/new index space on a later retry.
            release_scratch_buffers(runtime);
        }
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::PublicationRejected,
                    out_report);
    }

    runtime.candidate.dispatch_pending = false;
    runtime.candidate.publication_verified = true;
    runtime.candidate.hierarchy.publication_verified = true;
    runtime.candidate.hierarchy.allocation_count = header.allocation_count;
    runtime.candidate.cow_root_override_count = header.reserved2;
    if (runtime.height_fast_drain_input_frozen && report.slice_segment_count != 0u &&
        !runtime.candidate.work_continuation_pending &&
        header.allocation_count >= runtime.candidate.cow_override_page_count) {
        const uint32_t density = static_cast<uint32_t>(
            (uint64_t(header.allocation_count - runtime.candidate.cow_override_page_count) +
                report.slice_segment_count - 1u) / report.slice_segment_count);
        layers.height_pages_per_segment = std::max(density,
            static_cast<uint32_t>(uint64_t(layers.height_pages_per_segment) * 3u / 4u));
    }
    runtime.candidate.cow_override_page_count = header.allocation_count;
    apply_height_fast_drain_gpu_sample(
        runtime, runtime.candidate);
    const bool comparable_ready_prefix = !checkpoint_candidate &&
        runtime.ready.publication_verified &&
        !runtime.ready.dispatch_pending &&
        runtime.ready.wire_base_segment_count ==
            runtime.candidate.wire_base_segment_count &&
        runtime.ready.target_state == runtime.candidate.target_state;
    const bool prefix_regresses = comparable_ready_prefix &&
        runtime.candidate.applied_segment_count <
            runtime.ready.applied_segment_count;
    const bool prefix_repeats_same_revision = comparable_ready_prefix &&
        runtime.candidate.applied_segment_count ==
            runtime.ready.applied_segment_count &&
        runtime.candidate.update_serial == runtime.ready.update_serial;
    const bool sealed_brush_drain = brush_input_seal_is_current(runtime);
    const bool sealed_private_drain =
        ((runtime.height_fast_drain_adaptive_batching && runtime.height_fast_drain_input_frozen) ||
         sealed_brush_drain) && !checkpoint_candidate && runtime.candidate.continuation_pending;
    const uint32_t sealed_checkpoint_page_threshold = sealed_brush_drain ?
        runtime.brush_checkpoint_page_threshold : runtime.height_fast_drain_checkpoint_page_threshold;
    const bool sealed_private_seed_missing = sealed_private_drain &&
        (runtime.ready.applied_segment_count == 0u ||
         ready_is_current_committed_baseline(runtime, layers));
    const bool sealed_private_pin_boundary = sealed_private_drain &&
        !runtime.candidate.work_continuation_pending &&
        !prefix_regresses && !prefix_repeats_same_revision &&
        ((sealed_brush_drain && !runtime.candidate.page_cache_next_unit_dependency_complete) ||
         runtime.candidate.page_cache_next_unit_required_blocks > runtime.candidate.page_cache_pin_limit_blocks);
    const bool sealed_private_page_boundary = sealed_private_drain &&
        sealed_checkpoint_page_threshold != 0u &&
        runtime.candidate.cow_override_page_count >=
            std::min(sealed_checkpoint_page_threshold,
                runtime.candidate.cow_override_page_capacity -
                    std::min(262'144u, runtime.candidate.cow_override_page_capacity / 4u));
    // Preserve a validated private prefix before the next batch can exhaust
    // its cumulative root table. A page-only threshold misses uniform edits.
    const bool sealed_private_root_boundary = sealed_private_drain &&
        (sealed_brush_drain || runtime.candidate.cow_root_override_capacity < runtime.source.root_count) &&
        !runtime.candidate.work_continuation_pending && !prefix_regresses &&
        !prefix_repeats_same_revision && runtime.candidate.cow_root_override_capacity != 0u &&
        runtime.candidate.cow_root_override_count >= runtime.candidate.cow_root_override_capacity -
            std::min(65'536u, runtime.candidate.cow_root_override_capacity / 8u);
    const bool sealed_private_checkpoint_boundary =
        sealed_private_pin_boundary || sealed_private_page_boundary || sealed_private_root_boundary;
    const bool sealed_private_maintenance_publish =
        sealed_private_seed_missing || sealed_private_checkpoint_boundary;
    if (runtime.height_fast_drain_input_frozen && !checkpoint_candidate &&
        !runtime.candidate.work_continuation_pending &&
        !sealed_private_seed_missing)
        queue_archive_prefetch(runtime, layers, runtime.candidate,
            layers.candidate_base_page_capacity,
            layers.candidate_uses_shared_base,
            layers.archive_prefetch_budget);
    if (runtime.candidate.continuation_pending &&
        ((sealed_private_drain && !sealed_private_maintenance_publish) ||
         prefix_regresses ||
         prefix_repeats_same_revision)) {
        // A publication is a renderer-visible state transition, not merely a
        // completed compute slice. Two immutable ping-pong deltas can legally
        // be at different prefixes, but exposing the older one would make the
        // stroke move backwards (or repeat the same frame) even though every
        // individual hierarchy image validates. Keep this candidate private
        // and resume it in place until it overtakes READY. No buffer copy or
        // CPU readback is added; the already validated COW pages
        // remain resident and are appended by the next dispatch.
        report.continuation_pending = true;
        report.sealed_private_drain = sealed_private_drain;
        report.ready_prefix_published = false;
        report.status =
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_publication_deferred"
                << " stroke_id=" << runtime.stroke_id
                << " result=" << (sealed_private_drain ?
                        "sealed_private_drain" :
                        "non_monotonic_prefix")
                << " update_serial=" << runtime.candidate.update_serial
                << " ready_update_serial=" << runtime.ready.update_serial
                << " candidate_applied_segment_count="
                << runtime.candidate.applied_segment_count
                << " ready_applied_segment_count="
                << runtime.ready.applied_segment_count
                << " prefix_regresses=" << (prefix_regresses ? 1 : 0)
                << " prefix_repeats_same_revision="
                << (prefix_repeats_same_revision ? 1 : 0)
                << " sealed_private_drain="
                << (sealed_private_drain ? 1 : 0)
                << " wire_base_segment_count="
                << runtime.candidate.wire_base_segment_count;
        });
        out_report = report;
        return report.status;
    }
    if (sealed_private_maintenance_publish) {
        report.sealed_private_drain = true;
        if (sealed_private_checkpoint_boundary) {
            if (sealed_private_root_boundary)
                runtime.cow_root_override_capacity_hint = gpu_paint_persistent_hierarchy_checkpoint_growth_preference(
                    runtime.candidate.cow_root_override_capacity, runtime.candidate.cow_root_override_count,
                    runtime.cow_root_override_capacity_hint, runtime.cow_root_override_max_capacity);
            runtime.cow_checkpoint_required = true;
            runtime.cow_checkpoint_page_capacity_hint = 0u;
            // Do not overwrite a real admission failure already latched by a
            // preceding producer. Only an ordinary planned boundary is exempt
            // from the pressure-driven wire rebase policy.
            if (runtime.checkpoint_admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::None ||
                runtime.checkpoint_admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::ArchiveWindow)
                runtime.checkpoint_admission_reason = sealed_private_pin_boundary ?
                    GpuPaintPersistentHierarchyWorkingAdmissionReason::PageCachePins : sealed_private_root_boundary ?
                    GpuPaintPersistentHierarchyWorkingAdmissionReason::CowCapacity :
                    GpuPaintPersistentHierarchyWorkingAdmissionReason::ArchiveWindow;
            report.cow_checkpoint_requested = true;
            report.cow_checkpoint_count = runtime.cow_checkpoint_count + 1u;
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_private_seed"
                << " stroke_id=" << runtime.stroke_id
                << " result=" << (sealed_private_root_boundary ? "root_capacity_pressure" :
                        sealed_private_pin_boundary ? "page_cache_pressure" : sealed_private_checkpoint_boundary ?
                        "checkpoint_boundary" : "rollback_seed")
                << " update_serial=" << runtime.candidate.update_serial
                << " applied_segment_count="
                << runtime.candidate.applied_segment_count
                << " page_count="
                << runtime.candidate.cow_override_page_count
                << " checkpoint_page_threshold="
                << sealed_checkpoint_page_threshold
                << " next_unit_required_blocks=" << runtime.candidate.page_cache_next_unit_required_blocks
                << " pin_limit_blocks=" << runtime.candidate.page_cache_pin_limit_blocks
                << " ready_prefix=" << runtime.ready.applied_segment_count
                << " validated_candidate=1"
                << " internal_seed=1 render_refresh_requested=0"
                << " sealed_private_drain=1";
        });
    }
    const bool published_uses_shared_base =
        layers.candidate_uses_shared_base;
    const bool establish_shared_base = !checkpoint_candidate &&
        published_uses_shared_base &&
        layers.candidate_parent_is_ready;
    const bool establish_shared_base_from_committed_baseline =
        establish_shared_base &&
        ready_is_current_committed_baseline(runtime, layers);
    const uint64_t published_generation =
        layers.candidate_generation;
    const uint32_t published_base_page_capacity =
        layers.candidate_base_page_capacity;
    const bool old_ready_uses_shared_base =
        layers.ready_uses_shared_base;
    const uint64_t old_ready_generation = layers.ready_generation;
    const uint32_t old_ready_base_page_capacity =
        layers.ready_base_page_capacity;
    // A checkpoint's input contains stale unreachable pages and must never be
    // resumed as the next candidate. Ordinary updates retain the old READY for
    // suffix-only ping-pong as before.
    GpuPaintPersistentHierarchyWorkingGlSet inactive = runtime.ready;
    runtime.ready = runtime.candidate;
    runtime.candidate = {};
    layers.ready_uses_shared_base = published_uses_shared_base;
    layers.ready_generation = published_generation;
    layers.ready_base_page_capacity = published_uses_shared_base ?
        published_base_page_capacity : runtime.source.page_capacity;
    populate_working_evidence_report(report, runtime.ready);

    {
        // The just-published shape was sufficient for this exact slice. Any
        // later COW overflow establishes a fresh lower bound from newer READY.
        runtime.cow_override_page_growth_floor = 0u;
        // A successfully applied suffix may have made old pages unreachable,
        // so a future max-capacity overflow is eligible for a fresh checkpoint.
        runtime.cow_checkpoint_no_progress = false;
        if (establish_shared_base) {
            // First layered publication: move the old READY object into the
            // immutable base by ownership transfer. No GL buffer is copied.
            // The published delta already contains global handles above this
            // base's reserved page range.
            if (layers.shared_base_valid) {

                release_work_set(layers.shared_base);
            }
            layers.shared_base = inactive;
            layers.shared_base_valid = true;
            layers.shared_base_is_committed_baseline =
                establish_shared_base_from_committed_baseline;

            layers.generation = published_generation;
            layers.ready_uses_shared_base = true;
            layers.ready_generation = layers.generation;
            // The promoted committed baseline has moved from READY into the
            // immutable shared-base owner. Keep promoted_commit_valid for
            // cancellation rollback, but future seed selection must treat the
            // new READY as an ordinary speculative child.
            layers.promoted_ready_is_baseline = false;
            layers.candidate_uses_shared_base = false;
            layers.candidate_parent_is_ready = false;
            layers.candidate_generation = 0u;
            layers.candidate_base_page_capacity = 0u;
        } else {
            runtime.candidate = inactive;

            layers.candidate_uses_shared_base =
                old_ready_uses_shared_base;
            layers.candidate_parent_is_ready = false;
            layers.candidate_generation = old_ready_generation;
            layers.candidate_base_page_capacity =
                old_ready_base_page_capacity;
        }
    }
    ++runtime.publication_serial;

    report.ready_prefix_published =
        runtime.ready.continuation_pending || checkpoint_candidate;
    report.continuation_pending =
        runtime.ready.continuation_pending;
    report.status = runtime.ready.continuation_pending ?
        GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused :
        GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
    report.root_count = runtime.ready.hierarchy.root_count;
    report.page_capacity = runtime.ready.hierarchy.page_capacity;
    out_report = report;
    return report.status;
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_wait_latest(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    uint64_t timeout_nanoseconds,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report)
{
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    populate_wire_compaction_report(runtime, report);
    const auto& observed_set = runtime.candidate.dispatch_pending ? runtime.candidate : runtime.ready;
    populate_working_evidence_report(report, observed_set);
    report.previous_ready_preserved = runtime.ready.publication_verified;

    if (!bind_owner(runtime)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::WrongThread,
                    out_report);
    }
    if (auto* layers = find_layered_state(runtime)) {
        if (layers->height_replay_publication_pending)
            return replay_publication_observed(runtime, *layers, out_report);
        if (layers->height_replay_job)
            return replay_poll(runtime, *layers, out_report, timeout_nanoseconds);
        if (layers->archive_checkpoint) return poll_archive_checkpoint(runtime, out_report);
    }
    if (!runtime.candidate.dispatch_pending ||
        runtime.candidate.completion_fence == nullptr) {
        // No in-flight work is a success only when the newest request is
        // already the exact READY image.  This keeps LeftUp idempotent.
        if (runtime.ready.publication_verified &&
            ready_page_layout_is_valid(runtime, find_layered_state(runtime)) &&
            !runtime.ready.continuation_pending &&
            runtime.ready.update_serial == runtime.latest_requested_update_serial) {
            report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
            report.update_serial = runtime.ready.update_serial;
            report.root_count = runtime.ready.hierarchy.root_count;
            report.page_capacity = runtime.ready.hierarchy.page_capacity;
            report.allocation_count = runtime.ready.hierarchy.allocation_count;
            report.cow_root_override_count = runtime.ready.cow_root_override_count;
            report.cow_root_override_capacity = runtime.ready.cow_root_override_capacity;
            report.cow_override_page_count = runtime.ready.cow_override_page_count;
            report.cow_override_page_capacity = runtime.ready.cow_override_page_capacity;
            report.cow_override_bytes = runtime.ready.cow_override_bytes;
            report.cow_checkpoint_count = runtime.cow_checkpoint_count;
            report.cow_checkpoint_source_page_count =
                runtime.ready.cow_checkpoint_source_page_count;
            report.cow_checkpoint_no_progress =
                runtime.cow_checkpoint_no_progress;
            populate_working_evidence_report(report, runtime.ready);
            report.seeded_from_ready = runtime.ready.seeded_from_ready;
            report.resumed_inactive_ready =
                runtime.ready.resumed_inactive_ready;
            report.cloned_ready_seed = runtime.ready.cloned_ready_seed;
            report.seed_update_serial = runtime.ready.seed_update_serial;
            report.requested_segment_count =
                runtime.ready.requested_segment_count;
            report.applied_segment_count =
                runtime.ready.applied_segment_count;
            report.slice_base_segment_count =
                runtime.ready.slice_base_segment_count;
            out_report = report;
            return report.status;
        }
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::NoCandidate,
                    out_report);
    }
    const uint64_t wait_started_us = PaintProfiling::timestamp_us();
    const GLenum wait = ::Slic3r::GUI::paint_compute::ClientWaitSync(
        runtime.candidate.completion_fence,
        GL_SYNC_FLUSH_COMMANDS_BIT,
        static_cast<GLuint64>(timeout_nanoseconds));
    // A ready wait is followed by the ordinary publication poll, which emits
    // the single completion record. Record pending/failed checks here too.
    if (wait == GL_TIMEOUT_EXPIRED || wait == GL_WAIT_FAILED)
        observe_working_submission(runtime.candidate.submission_timing, wait,
            runtime.stroke_id, "candidate", runtime.candidate.completion_receipt_serial,
            wait_started_us, "wait_latest");
    if (wait == GL_TIMEOUT_EXPIRED) {
        report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Pending;
        report.update_serial = runtime.candidate.update_serial;
        out_report = report;
        return report.status;
    }
    if (wait == GL_WAIT_FAILED) {
        const GLenum error = ::Slic3r::GUI::paint_compute::GetError();
        release_work_set(runtime.candidate);
        release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::PublicationRejected,
                    out_report, error);
    }
    // The signaled fence remains valid.  Reuse the single publication validator
    // so wait and zero-timeout poll cannot drift in their READY contract.
    return gpu_paint_persistent_hierarchy_working_poll(runtime, out_report);
}

bool gpu_paint_persistent_hierarchy_working_begin_page_receipt_candidate(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const SurfacePaintRevision& target_revision,
    uint32_t root_count,
    SurfacePaintState default_state,
    uint64_t expected_working_update_serial,
    GpuPaintCanonicalPageAuthorityOperation authority_operation,
    std::shared_ptr<GpuPaintCanonicalStoreOwner> shadow_owner)
{
    if (!bind_owner(runtime) || shadow_owner == nullptr ||
        !gpu_paint_canonical_page_authority_operation_enabled(
            authority_operation))
        return false;
    LayeredWorkingState* layers = find_layered_state(runtime);
    const bool terminal_archive_ready = layers != nullptr &&
        layers->page_cache != nullptr &&
        layers->page_cache->archive != nullptr &&
        layers->page_cache->archive->canonical_source != nullptr &&
        layers->shared_base_valid && layers->ready_uses_shared_base &&
        layers->ready_generation == layers->generation &&
        runtime.ready.publication_verified &&
        !runtime.ready.continuation_pending &&
        runtime.ready.cow_root_override_count == 0u &&
        runtime.ready.cow_override_page_count == 0u &&
        expected_working_update_serial != 0u &&
        runtime.ready.update_serial == expected_working_update_serial &&
        runtime.ready.hierarchy.root_count == root_count &&
        target_revision.mesh_revision == runtime.mesh_revision &&
        target_revision.domain_revision == runtime.domain_revision &&
        target_revision.stroke_id == runtime.stroke_id &&
        runtime.base_commit_revision != UINT64_MAX &&
        target_revision.commit_revision == runtime.base_commit_revision + 1u;
    if (!terminal_archive_ready) return false;

    const auto archive = layers->page_cache->archive;
    const GpuPaintCanonicalPageBaseline baseline =
        shadow_owner->current_page_baseline();
    const GpuPaintCanonicalPageBaseline runtime_baseline =
        layers->paged_source_owner != nullptr ?
            layers->paged_source_owner->page_baseline() :
            GpuPaintCanonicalPageBaseline {};
    const auto owner_current = shadow_owner->current();
    if (!baseline.valid() || !runtime_baseline.valid() ||
        owner_current == nullptr || !owner_current->valid() ||
        shadow_owner->page_authority_circuit_broken() ||
        baseline.revision.mesh_revision != target_revision.mesh_revision ||
        baseline.revision.domain_revision != target_revision.domain_revision ||
        baseline.revision.commit_revision != runtime.base_commit_revision ||
        baseline.root_count != root_count ||
        baseline.default_state != default_state ||
        runtime_baseline.revision != baseline.revision ||
        runtime_baseline.semantic_identity != baseline.semantic_identity ||
        owner_current->logical_revision() != baseline.revision ||
        owner_current->page_semantic_identity() !=
            baseline.semantic_identity ||
        archive->canonical_source != baseline.canonical_source)
        return false;

    if (layers->page_receipt_shadow) {
        const auto previous = layers->page_receipt_shadow;
        std::lock_guard<std::mutex> lock(previous->mutex);
        if (previous->prepublication_candidate &&
            previous->working_update_serial ==
                expected_working_update_serial &&
            previous->target_commit_revision ==
                target_revision.commit_revision)
            return true;
        return false;
    }

    try {
        const uint64_t base_commit_revision = runtime.base_commit_revision;
        auto task = std::make_shared<CanonicalPageReceiptShadowTask>();
        task->working_update_serial = expected_working_update_serial;
        task->target_commit_revision = target_revision.commit_revision;
        task->prepublication_candidate = true;
        layers->page_receipt_shadow = task;
        std::thread([task, archive, target_revision, root_count,
                     default_state, base_commit_revision,
                     predecessor_semantic_identity =
                         baseline.semantic_identity,
                     expected_working_update_serial,
                     authority_operation,
                     shadow_owner = std::move(shadow_owner)]() mutable {
            const uint64_t started_us = PaintProfiling::timestamp_us();
            GpuPaintCanonicalPageReceipt value;
            const GpuPaintTerminalPageCandidateStatus preparation =
                GpuPaintCanonicalPageReceipt::
                    prepare_terminal_page_semantic_candidate(
                        archive, target_revision, root_count, default_state,
                        base_commit_revision,
                        expected_working_update_serial,
                        predecessor_semantic_identity,
                        authority_operation,
                        value);
            const bool prepared = preparation ==
                GpuPaintTerminalPageCandidateStatus::Prepared;
            const bool no_change = preparation ==
                GpuPaintTerminalPageCandidateStatus::NoChange;
            bool cancelled =
                task->cancel_requested.load(std::memory_order_relaxed);
            std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt;
            if (prepared && !cancelled) {
                try {
                    receipt = std::make_shared<
                        GpuPaintCanonicalPageReceipt>(std::move(value));
                } catch (...) {
                    receipt.reset();
                }
            }

            GpuPaintCanonicalStoreRetentionPreflight retention;
            if (receipt != nullptr) {
                retention = shadow_owner->preflight_page_publication(
                    receipt, target_revision,
                    receipt->page_semantic_identity());
            }
            const bool retention_ready = retention.valid &&
                retention.predecessor_available &&
                retention.predecessor_fits_budget;
            cancelled = cancelled ||
                task->cancel_requested.load(std::memory_order_relaxed);
            const bool candidate_ready =
                receipt != nullptr && !cancelled && retention_ready;
            const bool history_required =
                authority_operation == GpuPaintCanonicalPageAuthorityOperation::Brush &&
                receipt != nullptr && retention.valid && retention.predecessor_available &&
                !retention.predecessor_fits_budget;
            cancelled = cancelled ||
                task->cancel_requested.load(std::memory_order_relaxed);
            const auto status = cancelled ?
                GpuPaintCanonicalPageReceiptShadowStatus::Cancelled :
                (no_change ?
                    GpuPaintCanonicalPageReceiptShadowStatus::NoChange :
                 candidate_ready ?
                    GpuPaintCanonicalPageReceiptShadowStatus::Match :
                 history_required ?
                    GpuPaintCanonicalPageReceiptShadowStatus::HistoryPreparationRequired :
                    GpuPaintCanonicalPageReceiptShadowStatus::Rejected);
            {
                std::lock_guard<std::mutex> lock(task->mutex);
                task->receipt = (status == GpuPaintCanonicalPageReceiptShadowStatus::Match ||
                        status == GpuPaintCanonicalPageReceiptShadowStatus::HistoryPreparationRequired) ?
                    receipt : nullptr;
                task->compatibility_identity_available =
                    task->receipt != nullptr &&
                    task->receipt->compatibility_identity_available();
                task->target_identity = task->compatibility_identity_available ?
                    task->receipt->identity() : SurfacePaintSparseStructuralIdentity {};
                task->target_page_identity = task->receipt != nullptr ?
                    task->receipt->page_semantic_identity() :
                    (status ==
                         GpuPaintCanonicalPageReceiptShadowStatus::NoChange ?
                        predecessor_semantic_identity :
                        GpuPaintPageSemanticIdentityV2 {});
                task->status = status;
            }
            const auto* root_digest = receipt != nullptr ?
                receipt->root_digest_tree().root() : nullptr;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_canonical_page_receipt"
                    << " stroke_id=" << target_revision.stroke_id
                    << " result=" <<
                        (status ==
                             GpuPaintCanonicalPageReceiptShadowStatus::Match ?
                            "prepublication_candidate_ready" :
                         status == GpuPaintCanonicalPageReceiptShadowStatus::HistoryPreparationRequired ?
                            "prepublication_candidate_history_required" :
                         status ==
                             GpuPaintCanonicalPageReceiptShadowStatus::NoChange ?
                            "prepublication_candidate_no_change" :
                         status ==
                             GpuPaintCanonicalPageReceiptShadowStatus::
                                 Cancelled ?
                            "prepublication_candidate_cancelled" :
                            "prepublication_candidate_rejected")
                    << " update_serial="
                    << expected_working_update_serial
                    << " base_commit_revision=" << base_commit_revision
                    << " target_commit_revision="
                    << target_revision.commit_revision
                    << " authority_operation="
                    << gpu_paint_canonical_page_authority_operation_name(authority_operation)
                    << " target_visible_hash="
                    << (receipt ?
                            receipt->page_semantic_identity().visible_hash :
                         no_change ?
                            predecessor_semantic_identity.visible_hash : 0u)
                    << " target_structure_hash="
                    << (receipt ?
                            receipt->page_semantic_identity().structure_hash :
                         no_change ?
                            predecessor_semantic_identity.structure_hash : 0u)
                    << " target_explicit_nodes="
                    << (receipt ?
                            receipt->page_semantic_identity().logical_node_count :
                         no_change ?
                            predecessor_semantic_identity.logical_node_count :
                            0u)
                    << " compatibility_identity_available=" << (receipt && receipt->compatibility_identity_available() ? 1 : 0)
                    << " changed_root_count="
                    << (receipt ? receipt->changed_root_count() : 0u)
                    << " changed_root_manifest_hash="
                    << (receipt ?
                        receipt->changed_root_manifest_hash() : 0u)
                    << " root_digest_visible_hash="
                    << (root_digest ? root_digest->visible_hash : 0u)
                    << " root_digest_structure_hash="
                    << (root_digest ? root_digest->structure_hash : 0u)
                    << " page_graph_validated="
                    << ((prepared || no_change) ? 1 : 0)
                    << " semantic_no_change=" << (no_change ? 1 : 0)
                    << " authority_published=0 owner_publication_deferred=1"
                    << " predecessor_preflight_valid="
                    << (retention.valid ? 1 : 0)
                    << " predecessor_available="
                    << (retention.predecessor_available ? 1 : 0)
                    << " predecessor_fits_budget="
                    << (retention.predecessor_fits_budget ? 1 : 0)
                    << " predecessor_incremental_page_estimate_bytes="
                    << retention.predecessor_incremental_page_estimate_bytes
                    << " candidate_page_estimate_bytes=" << retention.candidate_page_estimate_bytes
                    << " required_page_estimate_bytes=" << retention.required_page_estimate_bytes
                    << " retained_budget_bytes=" << retention.retained_budget_bytes
                    << " cpu_store_projection="
                    << (no_change ? "not_required" : "background_pending")
                    << " undo_history_owner_retained="
                    << (no_change ? 0 : 1)
                    << " queued_strokes_wait_for_compatibility=0"
                    << " elapsed_us="
                    << (PaintProfiling::timestamp_us() - started_us);
            });
        }).detach();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_canonical_page_receipt"
                << " stroke_id=" << runtime.stroke_id
                << " result=prepublication_candidate_queued"
                << " update_serial=" << expected_working_update_serial
                << " base_commit_revision=" << runtime.base_commit_revision
                << " target_commit_revision="
                << target_revision.commit_revision
                << " authority_operation="
                << gpu_paint_canonical_page_authority_operation_name(authority_operation)
                << " changed_root_count="
                << archive->canonical_replaced_roots.size()
                << " ui_yielding=1 background=1";
        });
        return true;
    } catch (...) {
        layers->page_receipt_shadow.reset();
        return false;
    }
}

GpuPaintCanonicalPageReceiptShadowStatus
gpu_paint_persistent_hierarchy_working_page_receipt_shadow_status(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintCanonicalPageReceiptShadowReport& out_report)
{
    GpuPaintCanonicalPageReceiptShadowReport report;
    const LayeredWorkingState* layers = find_layered_state(runtime);
    if (layers == nullptr || !layers->page_receipt_shadow) {
        out_report = report;
        return report.status;
    }
    const auto task = layers->page_receipt_shadow;
    std::lock_guard<std::mutex> lock(task->mutex);
    report.status = task->status;
    report.working_update_serial = task->working_update_serial;
    report.target_commit_revision = task->target_commit_revision;
    report.prepublication_candidate = task->prepublication_candidate;
    report.compatibility_identity_available = task->compatibility_identity_available;
    report.target_identity = task->target_identity;
    report.target_page_identity = task->target_page_identity;
    report.target_page_receipt = task->receipt;
    if (task->receipt) {
        report.changed_root_count = task->receipt->changed_root_count();
        report.changed_root_manifest_hash =
            task->receipt->changed_root_manifest_hash();
        report.first_mismatch_facet =
            task->receipt->first_mismatch_facet();
    }
    out_report = report;
    return report.status;
}

bool gpu_paint_persistent_hierarchy_working_freeze_brush_input(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire)
{
    if (!bind_owner(runtime) || !source_tuple_matches(runtime) ||
        !runtime.brush_private_drain_supported || runtime.height_fast_drain_input_frozen ||
        runtime.latest_requested_update_serial == 0u || runtime.latest_requested_wire_hash == 0u ||
        wire.segments.empty() || wire.segments.size() > UINT32_MAX)
        return false;
    if (runtime.brush_frozen_wire_owner.lock().get() == &wire)
        return brush_wire_matches_seal(runtime, wire, runtime.brush_frozen_wire_hash);
    uint64_t complete_wire_hash = 0u;
    ++runtime.brush_input_full_hash_count;
    if (!gpu_paint_persistent_hierarchy_working_wire_prefix_hash(
            wire, static_cast<uint32_t>(wire.segments.size()), complete_wire_hash) ||
        complete_wire_hash != runtime.latest_requested_wire_hash)
        return false;
    for (const auto& descriptor : wire.segments) {
        if (descriptor.operation != uint32_t(GpuPaintWorkingOperation::Brush) ||
            descriptor.root_count == 0u ||
            !visit_working_facet_roots(wire, descriptor, [&](uint32_t root, uint32_t) {
                return wire.roots[root].facet_id < runtime.source.root_count;
            }))
            return false;
    }
    if (runtime.brush_input_frozen)
        return brush_wire_matches_seal(runtime, wire, complete_wire_hash);
    // A Busy final append may register the full wire while an older slice is
    // still in flight. Seal only if that physical slice is its exact prefix.
    const auto& candidate = runtime.candidate;
    if (candidate.applied_segment_count != 0u) {
        uint64_t prefix_hash = 0u;
        if (candidate.update_serial > runtime.latest_requested_update_serial ||
            candidate.target_state != wire.target_state ||
            candidate.wire_base_segment_count != runtime.wire_base_segment_count ||
            candidate.applied_segment_count > wire.segments.size() ||
            !runtime_wire_prefix_hash(wire, candidate.applied_segment_count, prefix_hash) ||
            prefix_hash != candidate.applied_wire_prefix_hash)
            return false;
    }
    runtime.brush_frozen_update_serial = runtime.latest_requested_update_serial;
    runtime.brush_frozen_wire_hash = complete_wire_hash;
    runtime.brush_frozen_wire_base_segment_count = runtime.wire_base_segment_count;
    runtime.brush_frozen_segment_count = static_cast<uint32_t>(wire.segments.size());
    runtime.brush_frozen_target_state = wire.target_state;
    runtime.brush_input_frozen = true;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_brush_input_seal"
            << " stroke_id=" << runtime.stroke_id << " result=page_native_wire_sealed"
            << " update_serial=" << runtime.brush_frozen_update_serial
            << " wire_hash=" << complete_wire_hash
            << " wire_base_segment_count=" << runtime.wire_base_segment_count
            << " retained_segment_count=" << wire.segments.size()
            << " brush_input_full_hash_count=" << runtime.brush_input_full_hash_count
            << " sealed_private_drain=1";
    });
    return true;
}

bool gpu_paint_persistent_hierarchy_working_freeze_brush_input(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintPersistentHierarchyWorkingWire& wire,
    std::shared_ptr<const GpuPaintPersistentHierarchyWorkingWire>& out_owner)
{
    if (out_owner || !runtime.brush_frozen_wire_owner.expired() ||
        !gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, wire))
        return false;
    try {
        // Allocate the small counted owner before moving any vector. Payloads
        // keep their existing allocations and remain in the stroke's inventory.
        auto owner = surface_paint_host_shared<const GpuPaintPersistentHierarchyWorkingWire>(std::move(wire));
        runtime.brush_frozen_wire_owner = owner;
        out_owner = std::move(owner);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_brush_input_owner result=transferred"
                << " stroke_id=" << runtime.stroke_id
                << " retained_segments=" << out_owner->segments.size()
                << " retained_roots=" << out_owner->roots.size()
                << " payload_copy_bytes=0";
        });
    } catch (const std::bad_alloc&) {
        // An optional CPU optimization must not discard accepted stroke input.
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_brush_input_owner result=allocation_deferred"
                << " stroke_id=" << runtime.stroke_id;
        });
    }
    return true;
}

bool gpu_paint_persistent_hierarchy_working_freeze_height_input(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire)
{
    if (runtime.height_fast_drain_adaptive_batching) {
        uint64_t complete_wire_hash = 0u;
        if (!runtime.source_valid || runtime.latest_requested_update_serial == 0u ||
            runtime.latest_requested_wire_hash == 0u || wire.segments.empty() ||
            wire.segments.size() > std::numeric_limits<uint32_t>::max() ||
            !runtime_wire_prefix_hash(
                wire, static_cast<uint32_t>(wire.segments.size()),
                complete_wire_hash) ||
            complete_wire_hash != runtime.latest_requested_wire_hash)
            return false;
        for (const auto& descriptor : wire.segments) {
            if (descriptor.operation !=
                    static_cast<uint32_t>(
                        GpuPaintWorkingOperation::HeightRange) ||
                uint64_t(descriptor.root_offset) + descriptor.root_count >
                    wire.roots.size())
                return false;
        }

        // Page-native finalization consumes compact dirty/root evidence and
        // deliberately has no CPU private-next Store worker. The accepted wire
        // hash is sufficient to seal input: keeping the old worker precondition
        // here disabled private continuation drain and also tempted callers to
        // allocate a model-sized FrozenHeightRootInput for no consumer.
        auto& sealed_layers = layered_state(runtime);
        if (!height_proof_matches(runtime, sealed_layers, wire, complete_wire_hash) ||
            sealed_layers.height_replay_required)
            return false;
        if (runtime.height_fast_drain_input_frozen) return true;
        runtime.height_fast_drain_input_frozen = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_height_input_seal"
                << " stroke_id=" << runtime.stroke_id
                << " result=page_native_wire_sealed"
                << " update_serial="
                << runtime.latest_requested_update_serial
                << " wire_base_segment_count="
                << runtime.wire_base_segment_count
                << " retained_segment_count=" << wire.segments.size()
                << " wire_hash=" << complete_wire_hash
                << " private_next_store_worker=0"
                << " independent_roots=" << (sealed_layers.height_roots_independent ? 1 : 0)
                << " frozen_root_use_copy_bytes=0"
                << " sealed_private_drain=1";
        });
        return true;
    }
    return false;
}

GpuPaintPersistentHierarchyGlView gpu_paint_persistent_hierarchy_working_view(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    GpuPaintPersistentHierarchyGlView view;
    const LayeredWorkingState* layers = find_layered_state(runtime);
    if (!source_tuple_matches(runtime) ||
        !runtime.ready.publication_verified ||
        !ready_page_layout_is_valid(runtime, layers) ||
        runtime.ready.continuation_pending ||
        runtime.latest_requested_update_serial == 0u ||
        runtime.ready.update_serial != runtime.latest_requested_update_serial)
        return view;
    const auto& set = runtime.ready.hierarchy;
    view.header_ssbo = set.header_ssbo;
    view.root_ssbo = runtime.source.root_ssbo;
    view.child_block_ssbo = runtime.source.child_block_ssbo;
    view.pool_slot_ssbo = runtime.source.pool_slot_ssbo;
    view.root_tbo = runtime.source.root_tbo;
    view.child_block_tbo = runtime.source.child_block_tbo;
    view.pool_slot_tbo = runtime.source.pool_slot_tbo;
    view.cow_override_ssbo = runtime.ready.cow_override_ssbo;
    view.cow_override_tbo = runtime.ready.cow_override_tbo;
    view.cow_root_override_capacity =
        runtime.ready.cow_root_override_capacity;
    view.cow_root_override_count = runtime.ready.cow_root_override_count;
    const bool uses_shared_base = layers != nullptr &&
        layers->shared_base_valid && layers->ready_uses_shared_base &&
        layers->ready_generation == layers->generation;
    view.cow_base_page_capacity = uses_shared_base ?
        layers->ready_base_page_capacity : runtime.source.page_capacity;
    view.cow_override_page_capacity =
        runtime.ready.cow_override_page_capacity;
    view.cow_override_page_count = runtime.ready.cow_override_page_count;
    if (uses_shared_base) {
        const auto& parent = layers->shared_base;
        view.cow_parent_page_cache = layers->page_cache.get();
        view.cow_parent_override_ssbo = parent.cow_override_ssbo;
        view.cow_parent_override_tbo = parent.cow_override_tbo;
        view.cow_parent_root_override_capacity =
            parent.cow_root_override_capacity;
        view.cow_parent_root_override_count =
            parent.cow_root_override_count;
        view.cow_parent_base_page_capacity = runtime.source.page_capacity;
        view.cow_parent_override_page_capacity =
            parent.cow_override_page_capacity;
        view.cow_parent_override_page_count =
            parent.cow_override_page_count;
    }
    view.root_count = set.root_count;
    view.page_capacity = set.page_capacity;
    view.allocator_epoch = set.allocator_epoch;
    view.working_revision = runtime.ready.update_serial;
    view.logical_hash = set.logical_hash;
    view.wire_hash = set.wire_hash;
    view.publication_serial = runtime.publication_serial;
    const uint64_t parent_resident_bytes = uses_shared_base ?
        layers->shared_base.hierarchy.resident_bytes : 0u;
    const uint64_t page_cache_resident_bytes =
        uses_shared_base && layers->page_cache != nullptr ?
            layers->page_cache->resident_bytes : 0u;
    view.resident_bytes = runtime.source.resident_bytes + set.resident_bytes +
                          parent_resident_bytes + page_cache_resident_bytes;
    view.owner_resident_bytes = runtime.source.owner_resident_bytes +
                                set.resident_bytes + parent_resident_bytes +
                                (layers->page_cache_borrowed ? 0u :
                                    page_cache_resident_bytes);
    view.implicit_default_roots = runtime.source.implicit_default_roots;
    view.resident = true;
    view.publication_verified = true;
    view.cow_override = true;
    return view;
}

GpuPaintPersistentHierarchyGlView
gpu_paint_persistent_hierarchy_working_last_ready_view(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    GpuPaintPersistentHierarchyGlView view;
    const LayeredWorkingState* layers = find_layered_state(runtime);
    if (!source_tuple_matches(runtime) ||
        !runtime.ready.publication_verified ||
        !ready_page_layout_is_valid(runtime, layers) ||
        runtime.ready.update_serial == 0u)
        return view;
    const auto& set = runtime.ready.hierarchy;
    view.header_ssbo = set.header_ssbo;
    view.root_ssbo = runtime.source.root_ssbo;
    view.child_block_ssbo = runtime.source.child_block_ssbo;
    view.pool_slot_ssbo = runtime.source.pool_slot_ssbo;
    view.root_tbo = runtime.source.root_tbo;
    view.child_block_tbo = runtime.source.child_block_tbo;
    view.pool_slot_tbo = runtime.source.pool_slot_tbo;
    view.cow_override_ssbo = runtime.ready.cow_override_ssbo;
    view.cow_override_tbo = runtime.ready.cow_override_tbo;
    view.cow_root_override_capacity =
        runtime.ready.cow_root_override_capacity;
    view.cow_root_override_count = runtime.ready.cow_root_override_count;
    const bool uses_shared_base = layers != nullptr &&
        layers->shared_base_valid && layers->ready_uses_shared_base &&
        layers->ready_generation == layers->generation;
    view.cow_base_page_capacity = uses_shared_base ?
        layers->ready_base_page_capacity : runtime.source.page_capacity;
    view.cow_override_page_capacity =
        runtime.ready.cow_override_page_capacity;
    view.cow_override_page_count = runtime.ready.cow_override_page_count;
    if (uses_shared_base) {
        const auto& parent = layers->shared_base;
        view.cow_parent_page_cache = layers->page_cache.get();
        view.cow_parent_override_ssbo = parent.cow_override_ssbo;
        view.cow_parent_override_tbo = parent.cow_override_tbo;
        view.cow_parent_root_override_capacity =
            parent.cow_root_override_capacity;
        view.cow_parent_root_override_count =
            parent.cow_root_override_count;
        view.cow_parent_base_page_capacity = runtime.source.page_capacity;
        view.cow_parent_override_page_capacity =
            parent.cow_override_page_capacity;
        view.cow_parent_override_page_count =
            parent.cow_override_page_count;
    }
    view.root_count = set.root_count;
    view.page_capacity = set.page_capacity;
    view.allocator_epoch = set.allocator_epoch;
    view.working_revision = runtime.ready.update_serial;
    view.logical_hash = set.logical_hash;
    view.wire_hash = set.wire_hash;
    view.publication_serial = runtime.publication_serial;
    const uint64_t parent_resident_bytes = uses_shared_base ?
        layers->shared_base.hierarchy.resident_bytes : 0u;
    const uint64_t page_cache_resident_bytes =
        uses_shared_base && layers->page_cache != nullptr ?
            layers->page_cache->resident_bytes : 0u;
    view.resident_bytes = runtime.source.resident_bytes + set.resident_bytes +
                          parent_resident_bytes + page_cache_resident_bytes;
    view.owner_resident_bytes = runtime.source.owner_resident_bytes +
                                set.resident_bytes + parent_resident_bytes +
                                (layers->page_cache_borrowed ? 0u :
                                    page_cache_resident_bytes);
    view.implicit_default_roots = runtime.source.implicit_default_roots;
    view.resident = true;
    view.publication_verified = true;
    view.cow_override = true;
    return view;
}

void gpu_paint_collect_working_memory(const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintMemoryInventory& inventory) noexcept
{
    inventory.working_set("working.ready", runtime.ready);
    inventory.working_set("working.candidate", runtime.candidate);
    inventory.buffer("working.source_view.header", runtime.source.header_ssbo);
    inventory.buffer("working.source_view.roots", runtime.source.root_ssbo);
    inventory.buffer("working.source_view.children", runtime.source.child_block_ssbo);
    inventory.buffer("working.source_view.slots", runtime.source.pool_slot_ssbo);
    inventory.buffer("working.source_view.cow", runtime.source.cow_override_ssbo);
    inventory.buffer("working.source_view.parent", runtime.source.cow_parent_override_ssbo);
    inventory.buffer("working.source_header_ssbo", runtime.source_header_ssbo);
    inventory.buffer("working.source_root_ssbo", runtime.source_root_ssbo);
    inventory.buffer("working.source_child_block_ssbo", runtime.source_child_block_ssbo);
    inventory.buffer("working.source_pool_slot_ssbo", runtime.source_pool_slot_ssbo);
    inventory.buffer("working.segment_ssbo", runtime.segment_ssbo);
    inventory.buffer("working.fixed_root_ssbo", runtime.fixed_root_ssbo);
    inventory.buffer("working.frontier_a_ssbo", runtime.frontier_a_ssbo);
    inventory.buffer("working.frontier_b_ssbo", runtime.frontier_b_ssbo);
    inventory.buffer("working.control_ssbo", runtime.control_ssbo);
    inventory.buffer("working.completion_receipt_ssbo", runtime.completion_receipt_ssbo);
    inventory.buffer("working.completion_receipt_header_ssbo", runtime.completion_receipt_header_ssbo);
    inventory.buffer("working.history_facet_head_ssbo", runtime.history_facet_head_ssbo);
    inventory.buffer("working.history_node_ssbo", runtime.history_node_ssbo);
    inventory.buffer("working.history_patch_ssbo", runtime.history_patch_ssbo);
    inventory.host("working.history_rebase_head_facets", uint64_t(runtime.history_rebase_head_facets.capacity()) * sizeof(uint32_t));
    inventory.host("working.history_cross_stroke_reset_facets", uint64_t(runtime.history_cross_stroke_reset_facets.capacity()) * sizeof(uint32_t));
    inventory.host("working.history_active_facets", uint64_t(runtime.history_active_facets.capacity()) * sizeof(uint32_t));
    inventory.host("working.history_facet_head", runtime.history_facet_head.allocated_bytes());
    inventory.host("working.history_facet_tail", runtime.history_facet_tail.allocated_bytes());
    inventory.host("working.history_node_segment", uint64_t(runtime.history_node_segment.capacity()) * sizeof(uint32_t));
    inventory.host("working.history_node_next", uint64_t(runtime.history_node_next.capacity()) * sizeof(uint32_t));
    inventory.host("working.history_node_root", uint64_t(runtime.history_node_root.capacity()) * sizeof(uint32_t));
    if (const auto* layers = find_layered_state(runtime)) {
        inventory.working_set("working.shared_base", layers->shared_base);
        inventory.host("working.height_facet_multiplicity", uint64_t(layers->height_facet_multiplicity.capacity()) * sizeof(uint64_t));
        if (layers->height_accepted_journal) {
            const auto& journal = *layers->height_accepted_journal;
            inventory.host("working.height_journal.directory", sizeof(HeightAcceptedJournal) +
                uint64_t(journal.chunks.capacity()) * sizeof(std::shared_ptr<const HeightAcceptedJournalChunk>));
            if (!layers->height_private_replay_worker) for (const auto& chunk : journal.chunks) {
                inventory.host("working.height_journal.chunk", sizeof(HeightAcceptedJournalChunk));
                inventory.host("working.height_journal.segments", uint64_t(chunk->segments.capacity()) *
                    sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord));
                inventory.host("working.height_journal.roots", uint64_t(chunk->roots.capacity()) *
                    sizeof(GpuPaintSparseFixedPointRootGpuRecord));
            }
        }
        if (layers->paged_source_owner) layers->paged_source_owner->collect_memory(inventory);
        if (layers->page_cache) {
            inventory.buffer("working.page_cache", layers->page_cache->buffer);
            inventory.host("working.upload_staging", layers->page_cache->upload_staging_bytes());
        }
        if (layers->archive_prefetch) inventory.buffer("working.prefetch", layers->archive_prefetch->readback);
        if (layers->archive_checkpoint) {
            const auto& checkpoint = *layers->archive_checkpoint;
            inventory.buffer("working.checkpoint.readback", checkpoint.readback);
            inventory.working_set("working.checkpoint.parent", checkpoint.parent);
            inventory.working_set("working.checkpoint.ready", checkpoint.ready);
            if (checkpoint.cache) {
                inventory.buffer("working.checkpoint.cache", checkpoint.cache->buffer);
                inventory.host("working.checkpoint.upload_staging", checkpoint.cache->upload_staging_bytes());
            }
        }

        if (layers->height_replay_job) {
            const auto& job = *layers->height_replay_job;
            inventory.host("working.height_replay.wires", job.complete.charged_bytes + job.retained.charged_bytes);
            inventory.host("working.height_replay.journal_directory", sizeof(HeightAcceptedJournal) +
                uint64_t(job.journal->chunks.capacity()) * sizeof(std::shared_ptr<const HeightAcceptedJournalChunk>));
            if (job.worker) gpu_paint_collect_working_memory(*job.worker, inventory);
        }
        if (layers->pending_paged_source) {
            if (layers->pending_paged_source->source)
                layers->pending_paged_source->source->collect_memory(inventory);
            if (layers->pending_paged_source->staged)
                gpu_paint_collect_working_memory(*layers->pending_paged_source->staged, inventory);
        }
    }
}

uint64_t gpu_paint_persistent_hierarchy_working_owned_resident_bytes(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    uint64_t bytes = retained_scratch_resident_bytes(runtime);
    const auto add = [&](const GpuPaintPersistentHierarchyWorkingGlSet& set) {
        uint64_t evidence = 0u;
        return working_evidence_bytes(set.dispatch_evidence_word_capacity, evidence) &&
            checked_add_u64(set.hierarchy.resident_bytes, bytes) && checked_add_u64(evidence, bytes);
    };
    if (!add(runtime.ready) || !add(runtime.candidate)) return UINT64_MAX;
    if (const auto* layers = find_layered_state(runtime)) {
        if (layers->archive_checkpoint || layers->pending_paged_source || layers->height_replay_job) return UINT64_MAX; // incomplete ownership transition
        if (layers->shared_base_valid && !add(layers->shared_base)) return UINT64_MAX;
        if (layers->page_cache != nullptr && !layers->page_cache_borrowed &&
            !checked_add_u64(layers->page_cache->resident_bytes, bytes))
            return UINT64_MAX;
    }
    return bytes;
}

std::shared_ptr<GpuPaintWorkingPageCache>
gpu_paint_persistent_hierarchy_working_share_terminal_page_cache(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    uint64_t expected_update_serial,
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& expected_archive)
    noexcept
{
    const LayeredWorkingState* layers = find_layered_state(runtime);
    if (!runtime.owner_thread_bound ||
        runtime.owner_thread != std::this_thread::get_id() ||
        expected_update_serial == 0u || expected_archive == nullptr ||
        layers == nullptr || layers->archive_checkpoint != nullptr ||
        layers->pending_paged_source != nullptr ||
        !layers->shared_base_valid || !layers->ready_uses_shared_base ||
        layers->ready_generation != layers->generation ||
        layers->page_cache == nullptr || layers->page_cache->failed ||
        layers->page_cache->buffer == 0u ||
        layers->page_cache->texture == 0u ||
        layers->page_cache->archive != expected_archive ||
        !runtime.ready.publication_verified ||
        runtime.ready.dispatch_pending || runtime.ready.continuation_pending ||
        runtime.ready.update_serial != expected_update_serial ||
        runtime.latest_requested_update_serial != expected_update_serial)
        return {};
    return layers->page_cache;
}

bool gpu_paint_persistent_hierarchy_working_release(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    if (!bind_owner(runtime))
        return false;
    release_work_set(runtime.ready);
    release_work_set(runtime.candidate);
    release_layered_state(runtime);
    release_scratch_buffers(runtime);
    release_working_gpu_timer_queries(runtime);
    runtime.source = GpuPaintPersistentHierarchyGlView {};
    runtime.source_valid = false;
    runtime.diagnostic_variant = GpuPaintWorkingDiagnosticVariant::None;
    runtime.diagnostic_variant_latched = false;
    runtime.diagnostic_program = 0u;
    runtime.observation_incarnation = 0u;
    runtime.stroke_id = 0u;
    runtime.base_commit_revision = 0u;
    runtime.source_commit_revision = 0u;
    runtime.mesh_revision = 0u;
    runtime.domain_revision = 0u;
    runtime.source_allocator_epoch = 0u;
    runtime.latest_requested_update_serial = 0u;
    runtime.latest_requested_wire_hash = 0u;
    runtime.continuation_segment_batch_limit = 0u;
    runtime.continuation_height_root_limit = 0u;
    runtime.height_fast_drain_adaptive_batching = false;
    runtime.height_fast_drain_input_frozen = false;
    runtime.height_fast_drain_checkpoint_page_threshold = 0u;
    clear_brush_input_seal(runtime);
    clear_height_fast_drain_gpu_sample(runtime);
    runtime.continuation_pause_count = 0u;
    runtime.frontier_capacity_hint = 0u;
    runtime.frontier_capacity_grow_count = 0u;
    runtime.cow_root_override_capacity_hint = 0u;
    runtime.cow_root_override_max_capacity = 0u;
    runtime.cow_root_override_admitted_capacity = 0u;
    runtime.cow_root_override_growth_ceiling = 0u;
    runtime.cow_override_page_capacity_hint = 0u;
    runtime.cow_checkpoint_page_capacity_hint = 0u;
    runtime.cow_override_page_growth_floor = 0u;
    runtime.cow_override_page_max_capacity = 0u;
    runtime.cow_device_page_ceiling = 0u;
    runtime.cow_checkpoint_required = false;
    runtime.checkpoint_wire_compaction_required = false;
    runtime.checkpoint_admission_reason =
        GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
    runtime.cow_checkpoint_no_progress = false;
    runtime.cow_checkpoint_count = 0u;
    runtime.wire_base_segment_count = 0u;
    runtime.wire_compaction_count = 0u;
    runtime.scratch_exact_fit_count = 0u;
    runtime.scratch_compaction_reclaimed_bytes = 0u;
    runtime.source_header_ssbo = 0u;
    runtime.source_root_ssbo = 0u;
    runtime.source_child_block_ssbo = 0u;
    runtime.source_pool_slot_ssbo = 0u;
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

bool gpu_paint_persistent_hierarchy_working_observe_continuation(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintPersistentHierarchyWorkingContinuationObservation& out_observation) noexcept
{
    out_observation = {};
    if (!runtime.owner_thread_bound || runtime.owner_thread != std::this_thread::get_id() ||
        !source_tuple_matches(runtime)) return false;
    const auto* main_layers = find_layered_state(runtime);
    const auto* physical = &runtime;
    bool private_replay = false;
    uint64_t complete_hash = runtime.latest_requested_wire_hash;
    if (main_layers && main_layers->height_replay_job) {
        const auto& job = *main_layers->height_replay_job;
        if (!replay_job_matches(runtime, *main_layers, job) || !job.worker ||
            job.phase != HeightReplayJob::Phase::Run || job.full_hash == 0u) return false;
        physical = job.worker.get();
        if (physical->latest_requested_update_serial != job.serial ||
            physical->latest_requested_wire_hash != job.full_hash ||
            physical->wire_base_segment_count != 0u) return false;
        complete_hash = job.full_hash;
        private_replay = true;
    }
    const auto* physical_layers = find_layered_state(*physical);
    const auto& candidate = physical->candidate;
    if (!physical->owner_thread_bound || physical->owner_thread != std::this_thread::get_id() ||
        !source_tuple_matches(*physical) ||
        (physical_layers && (physical_layers->archive_checkpoint || physical_layers->pending_paged_source)) ||
        candidate.dispatch_pending || candidate.completion_fence != nullptr ||
        !candidate.work_continuation_pending || candidate.continuation_frontier_count == 0u ||
        candidate.continuation_frontier_count > physical->frontier_capacity ||
        candidate.update_serial == 0u || candidate.update_serial != physical->latest_requested_update_serial ||
        candidate.wire_base_segment_count != physical->wire_base_segment_count ||
        candidate.submission_timing.receipt_serial == 0u ||
        candidate.submission_timing.receipt_serial != physical->completion_receipt_serial ||
        complete_hash == 0u) return false;
    const GLuint frontier = candidate.continuation_frontier_is_a ?
        physical->frontier_a_ssbo : physical->frontier_b_ssbo;
    if (frontier == 0u) return false;
    out_observation.frontier_ssbo = frontier;
    out_observation.frontier_count = candidate.continuation_frontier_count;
    out_observation.frontier_capacity = physical->frontier_capacity;
    out_observation.physical_runtime_incarnation = physical->observation_incarnation;
    out_observation.physical_receipt_serial = candidate.submission_timing.receipt_serial;
    out_observation.physical_update_serial = candidate.update_serial;
    out_observation.physical_complete_wire_hash = complete_hash;
    out_observation.physical_wire_base_segment_count = physical->wire_base_segment_count;
    out_observation.stroke_id = physical->stroke_id;
    out_observation.main_update_serial = runtime.latest_requested_update_serial;
    out_observation.main_complete_wire_hash = runtime.latest_requested_wire_hash;
    out_observation.main_wire_base_segment_count = runtime.wire_base_segment_count;
    out_observation.private_replay = private_replay;
    return true;
}

GpuPaintProgressWait gpu_paint_persistent_hierarchy_working_wait_kind(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    if (const auto* layers = find_layered_state(runtime)) {
        if (layers->height_replay_job && layers->height_replay_job->worker)
            return gpu_paint_persistent_hierarchy_working_wait_kind(*layers->height_replay_job->worker);
        if (layers->archive_checkpoint) {
            const auto& checkpoint = *layers->archive_checkpoint;
            if (checkpoint.host_pressure.waiting) return GpuPaintProgressWait::CpuWorker;
            if (checkpoint.fence) return GpuPaintProgressWait::GpuFence;
            if (checkpoint.prefetched_pages != 0u && layers->archive_prefetch) {
                const auto& prefix = *layers->archive_prefetch;
                if (prefix.prepared.valid()) return GpuPaintProgressWait::CpuWorker;
                if (prefix.fence) return GpuPaintProgressWait::GpuFence;
            }
            if (checkpoint.phase == ArchiveCheckpoint::Phase::Prepare)
                return GpuPaintProgressWait::CpuWorker;
        }
        if (layers->pending_paged_source && layers->pending_paged_source->fence)
            return GpuPaintProgressWait::GpuFence;
    }
    return runtime.candidate.dispatch_pending && runtime.candidate.completion_fence ?
        GpuPaintProgressWait::GpuFence : GpuPaintProgressWait::Owner;
}

} // namespace Slic3r::GUI
