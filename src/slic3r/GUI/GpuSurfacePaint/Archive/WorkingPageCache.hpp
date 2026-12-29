#ifndef slic3r_GUI_WorkingPageCache_hpp_
#define slic3r_GUI_WorkingPageCache_hpp_

// Render-thread-only bounded GL cache of immutable host archive blocks.
// Eviction drops GPU copies only. A block is uploaded before any draw/compute
// command referencing it, on the same GL command stream. Replacement never
// waits for a fence; optional diagnostics poll once with timeout zero.
// release() requires the owning GL context.
// The backing archive owns exact physical pages; Store identity never sees this
// cache. Views borrow this object only until the next runtime publication.

#include "WorkingPageArchive.hpp"
#include "WorkingPageDrawPolicy.hpp"
#include <glad/gl.h>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_set>

namespace Slic3r::GUI {
class GpuPaintMemoryInventory;
// Sampled once per process; disabling diagnostics never changes rendering.
bool gpu_paint_page_draw_trace_enabled();

struct GpuPaintPageCacheTiming {
    uint64_t ensure_us = 0, plan_cpu_us = 0, block_load_us = 0, payload_call_us = 0;
    uint64_t directory_call_us = 0, gl_setup_finish_us = 0;
    uint64_t ensure_calls = 0, resident_hits = 0, loaded_blocks = 0;
    uint64_t payload_calls = 0, directory_calls = 0;
    uint64_t grow_allocation_us = 0, grow_copy_us = 0;
    uint64_t upload_staging_us = 0, staged_bytes = 0, upload_batch_fallbacks = 0;
    uint64_t consumer_pending_on_upload = 0, consumer_ready_on_upload = 0, consumer_poll_failed = 0;
    uint64_t parent_only_draw_batches = 0, active_restore_calls = 0, active_restore_blocks = 0;
};

class GpuPaintWorkingPageCache {
public:
    ~GpuPaintWorkingPageCache() { if (!abandoned) release(); }
    GpuPaintWorkingPageCache() = default;
    GpuPaintWorkingPageCache(const GpuPaintWorkingPageCache&) = delete;
    GpuPaintWorkingPageCache& operator=(const GpuPaintWorkingPageCache&) = delete;

    // Default interactive working-window capacity (60 MiB of page payload).
    // Committed display caches may request a larger budgeted capacity.
    static constexpr uint32_t capacity_blocks = kGpuPaintArchiveWorkingCacheBlocks;
    // Incremental directory construction owns this temporary SSBO only until
    // its patch commands are submitted. Callers admit it beside both caches.
    static constexpr uint32_t incremental_patch_root_capacity = 65'536u;
    static constexpr uint32_t incremental_patch_record_words = 6u;
    static constexpr uint64_t incremental_patch_buffer_bytes =
        uint64_t(incremental_patch_root_capacity) * incremental_patch_record_words * sizeof(uint32_t);
    static uint64_t incremental_scratch_bytes(const GpuPaintWorkingPageArchive& value) noexcept
    {
        return value.checkpoint_changed_root_indices.empty() ? 0u : incremental_patch_buffer_bytes;
    }
    std::shared_ptr<const GpuPaintWorkingPageArchive> archive;
    GLuint buffer = 0, texture = 0;
    uint64_t resident_bytes = 0, uploaded_bytes = 0, eviction_count = 0;
    uint64_t draw_plan_hits = 0, draw_plan_misses = 0;
    GpuPaintPageCacheTiming timing; // Cumulative CPU wall time, never GPU duration.
    uint32_t root_capacity = 0, block_directory_capacity = 0;
    uint32_t cached_block_capacity = 0;
    bool failed = false;
    size_t last_pin_required_blocks = 0; // Includes the retained active window.
    // Preserve enough room for the largest actual archive root to be drawn
    // alongside compute dependencies, rather than reserving half unconditionally.
    uint32_t draw_reserve_blocks = 0;
    uint32_t pin_limit_blocks() const { return cached_block_capacity > draw_reserve_blocks ? cached_block_capacity - draw_reserve_blocks : 0u; }

    // Committed display-only pages may be split across several independent
    // TBOs when one GL buffer cannot hold the archive. The primary buffer and
    // texture remain the bounded working/compute-compatible segment; display
    // segments may use a larger capacity to avoid duplicating archive metadata
    // for every 192-block working window. Display draws select the active
    // segment after prepare_draw().
    bool build_display_segments(uint32_t segment_capacity,
                                uint64_t allocation_budget,
                                const GpuPaintWorkingPageCache* previous = nullptr);
    size_t display_segment_count() const noexcept
    {
        return display_segments.empty() ? 1u : display_segments.size() + 1u;
    }
    bool display_is_segmented() const noexcept
    {
        return !display_segments.empty();
    }
    // Frozen from this cache's immutable archive, never inferred from a
    // semantic-equal predecessor. Render policy can inspect this without
    // rescanning the archive on every frame.
    bool has_cold_page_backing() const noexcept { return cold_page_backing; }
    // True after every display range has either reused its predecessor pages
    // or no predecessor was supplied. The residency owner may then release
    // its temporary predecessor reference.
    bool display_reuse_complete() const noexcept;
    // Owner thread only. An exact compact display can make predecessor seeds
    // unnecessary; future cold Page ranges then read the current archive.
    bool retire_display_seed_source() noexcept;
    // Verified physical-only migration preserves every resident address and GL
    // name. Preflight includes all display segments; publication allocates none.
    bool can_rebind_cold_archive(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& value) const noexcept;
    bool rebind_cold_archive(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& value) noexcept;
    GLuint active_display_texture() const noexcept;
    void collect_display_memory(GpuPaintMemoryInventory& inventory) const noexcept;

    // block_capacity is an optional display-cache hint. The interactive
    // working window keeps the historical bounded default; a committed
    // paged Store may request a larger (budgeted) cache so camera changes do
    // not continuously evict and re-upload the same archive blocks.
    bool create(std::shared_ptr<const GpuPaintWorkingPageArchive> value,
                GLuint program, GLuint header_buffer,
                uint32_t block_capacity = 0u);
    bool create_incremental(
        std::shared_ptr<const GpuPaintWorkingPageArchive> value,
        const GpuPaintWorkingPageCache& previous, GLuint program,
        GLuint header_buffer, uint32_t block_capacity = 0u);
    static uint64_t estimate_resident_bytes(
        const GpuPaintWorkingPageArchive& value,
        uint32_t block_capacity = 0u) noexcept;
    void release();
    // All roots read by the active COW window remain pinned. A false result is
    // backpressure: seal that window before admitting additional roots.
    // Host allocation failure throws std::bad_alloc without changing pins.
    bool pin_roots(const std::vector<uint32_t>& facets);
    // Read-only admission probe; optionally isolate the new unit's demand from
    // retained pins. Neither variant uploads, evicts or changes pin ownership.
    // Host allocation failure throws std::bad_alloc; no demand count is returned.
    size_t required_pin_blocks(const std::vector<uint32_t>& facets, bool include_retained = true) const;
    size_t pinned_block_count() const noexcept { return pinned ? pinned->size() : 0u; }
    // Reload pinned dependencies into the primary working cache and select it
    // for active_display_texture()/note_draw_submitted(). Does not bind GL;
    // a renderer must bind the returned selection after this succeeds, even
    // when a previous probe/display pass already bound a parent texture.
    bool prepare_active();
    // ParentOnly requires the source-facet current-owner exclusion in the
    // vertex shader. It borrows residency, never pin ownership. Consumers must
    // call prepare_active() before any subsequent current-layer draw/compute.
    uint32_t prepare_draw(uint32_t first_root, uint32_t end_root = UINT32_MAX,
        GpuPaintPageDrawAccess access = GpuPaintPageDrawAccess::PreserveComputePins);
    // Plan without uploading. Bounded memoization is invalidated by pins,
    // archive identity/revision or capacity changes, never by the camera.
    uint32_t plan_draw(uint32_t first_root, uint32_t end_root = UINT32_MAX,
        GpuPaintPageDrawAccess access = GpuPaintPageDrawAccess::PreserveComputePins);
    // Includes active pins for the working cache. Returns zero if the complete
    // sweep cannot fit within max_batches; never uploads or changes pin ownership.
    uint32_t plan_batch_count(uint32_t max_batches,
        GpuPaintPageDrawAccess access = GpuPaintPageDrawAccess::PreserveComputePins);
    void clear_pins();
    // Optional display-only growth. Caller admits old + new allocation at peak
    // and refreshes borrowed GL views after success. Failure preserves this cache.
    bool grow_display(uint32_t block_capacity, uint64_t allocation_budget);
    void note_draw_submitted(); // Optional zero-wait observation of overwrite hazards.
    uint64_t upload_staging_bytes() const noexcept { return upload_staging.capacity() * sizeof(GpuPaintArchivePage); }
    // Owner thread only. Drop CPU staging/plans, preserving archive, pins,
    // resident slots, GL names and in-flight commands. No allocation or wait.
    uint64_t release_optional_host_memory() noexcept;
    // The owning GL context has already been destroyed. Forget all GL names
    // and fences without issuing GL calls; recurse into display segments and
    // account every buffer through the deferred retirement tracker.
    void abandon_context() noexcept;
private:
    SurfacePaintHostVector<GpuPaintArchivePage, SurfacePaintHostMemoryKind::Scratch> upload_staging;
    GLsync last_draw_fence = nullptr;
    using BlockList = SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Archive>;
    using SlotList = SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Directory>;
    using BlockSet = std::unordered_set<uint32_t, std::hash<uint32_t>, std::equal_to<uint32_t>,
        SurfacePaintHostAllocator<uint32_t, SurfacePaintHostMemoryKind::Directory>>;
    struct DrawBatch {
        uint32_t first = 0, limit = 0, count = 0;
        GpuPaintPageDrawAccess access = GpuPaintPageDrawAccess::PreserveComputePins;
        BlockList blocks;
    };
    SurfacePaintHostVector<DrawBatch, SurfacePaintHostMemoryKind::Directory> draw_plan;
    struct DisplayRange {
        uint32_t first = 0, end = 0;
        bool seeded = true;
        BlockList blocks;
    };
    SurfacePaintHostVector<DisplayRange, SurfacePaintHostMemoryKind::Directory> display_ranges;
    SurfacePaintHostVector<std::unique_ptr<GpuPaintWorkingPageCache>, SurfacePaintHostMemoryKind::Directory> display_segments;
    uint32_t active_display_segment = 0u;
    // Borrowed only while the successor lazily seeds display ranges. The
    // residency owner keeps the actual shared_ptr alive until all ranges have
    // been touched or exact compact display explicitly retires the seed.
    // This raw pointer never escapes that owner lifetime.
    const GpuPaintWorkingPageCache* deferred_seed_source = nullptr;
    const GpuPaintWorkingPageArchive* plan_archive = nullptr;
    uint64_t plan_revision = 0, plan_bytes = 0;
    uint32_t plan_capacity = 0;
    void invalidate_draw_plan();
    const DrawBatch* find_draw_batch(uint32_t first, uint32_t limit,
        GpuPaintPageDrawAccess access) const;
    SlotList slots;
    SlotList block_slots;
    // MSVC's empty unordered_set allocates. Resetting optional storage makes
    // release/abandon allocation-free even when the hard quota is exhausted.
    std::optional<BlockSet> pinned;
    std::thread::id owner_thread;
    bool owner_thread_bound = false;
    bool display_segment = false;
    bool cold_page_backing = false;
    bool abandoned = false;
    void publish_cold_archive(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& value) noexcept;
    bool create_display_segment_from(
        const GpuPaintWorkingPageCache& source, uint32_t block_capacity);
    bool seed_resident_payloads_from(
        const GpuPaintWorkingPageCache& previous,
        const BlockList& needed);
    bool find_resident_payload(uint32_t block,
                               const GpuPaintWorkingPageCache*& owner,
                               uint32_t& slot) const noexcept;
    bool ensure(const BlockSet& needed);
    bool ensure_sorted(const BlockList& needed);
};
} // namespace Slic3r::GUI
#endif
