// Private implementation included by WorkingRuntime.cpp inside its anonymous
// namespace. All GL ownership stays in that runtime; CPU preparation captures
// immutable bytes only. No Store or compatibility semantic is changed here.

void log_archive_prepare_failure(uint64_t stroke, const char* stage,
    const GpuPaintArchivePrepareReport& report)
{
    if (report.failure == GpuPaintArchivePrepareFailure::None) return;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_archive_prepare_failure stroke_id=" << stroke
            << " stage=" << stage << " prepare_stage=" << report.stage
            << " reason=" << gpu_paint_archive_prepare_failure_name(report.failure)
            << " addressing=" << gpu_paint_archive_addressing_name(report.plan.addressing)
            << " virtual_pages=" << report.plan.virtual_page_capacity
            << " page_limit=" << report.plan.page_limit
            << " virtual_words=" << report.plan.word_count
            << " word_limit=" << report.plan.word_limit
            << " root_records=" << report.root_count
            << " archive_blocks=" << report.block_count
            << " previous_ready_preserved=1 budget_override=0";
    });
}

void release_archive_checkpoint(LayeredWorkingState& layers)
{
    layers.archive_prefetch.reset();
    if (!layers.archive_checkpoint) return;
    auto& p = *layers.archive_checkpoint;
    if (p.fence) ::Slic3r::GUI::paint_compute::DeleteSync(p.fence);
    delete_buffer(p.readback);
    // The cache and parent view may alias the same GL names. The helper drops
    // the immutable host owner and retires each name exactly once, including
    // partially constructed checkpoints.
    release_page_cache_and_alias_owner(p.cache, p.parent);
    release_work_set(p.ready);
    layers.archive_checkpoint.reset(); // promise futures never join a worker
}

uint64_t archive_existing_residency(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const LayeredWorkingState& layers)
{
    uint64_t bytes = runtime.source.owner_resident_bytes;
    if (!checked_add_u64(retained_scratch_resident_bytes(runtime), bytes)) return UINT64_MAX;
    const auto add = [&](const GpuPaintPersistentHierarchyWorkingGlSet& s) {
        uint64_t evidence = 0;
        if (!working_evidence_bytes(s.dispatch_evidence_word_capacity, evidence))
            return false;
        return checked_add_u64(s.hierarchy.resident_bytes, bytes) && checked_add_u64(evidence, bytes);
    };
    if (!add(runtime.ready) || (layers.shared_base_valid && !add(layers.shared_base))) return UINT64_MAX;
    if (layers.page_cache != nullptr && !layers.page_cache_borrowed &&
        !checked_add_u64(layers.page_cache->resident_bytes, bytes))
        return UINT64_MAX;
    return bytes;
}

// Cover a bounded window of already accepted packets, without retaining wire aliases.
// The planner still clamps actual distinct-block demand to both overlapping peaks.
void capture_archive_cache_lookahead(ArchiveCheckpoint& checkpoint,
    const GpuPaintPersistentHierarchyWorkingWire& wire, uint32_t source_roots)
{
    const auto& options = checkpoint.options;
    const uint32_t ordinary_limit = std::max(options.max_segments_per_continuation_slice,
        options.max_segments_per_catch_up_slice);
    const uint32_t single_root_limit = std::max(options.max_single_root_segments_per_slice,
        options.max_single_root_segments_per_catch_up_slice);
    if (checkpoint.operation != GpuPaintWorkingOperation::Brush ||
        !options.use_history_index || !options.use_incremental_history_index ||
        std::max(ordinary_limit, single_root_limit) <= 1u ||
        checkpoint.source_applied >= wire.segments.size()) return;
    const auto old_rejections = surface_paint_host_memory_thread_rejections();
    try {
        SurfacePaintHostVector<uint32_t> facets;
        const size_t packet_limit = std::min(kGpuPaintOrderedBrushBatchMaxSegments,
            std::max(ordinary_limit, single_root_limit));
        const size_t end = checkpoint.source_applied + std::min<size_t>(packet_limit * 4u,
            wire.segments.size() - checkpoint.source_applied);
        for (size_t i = checkpoint.source_applied; i < end; ++i) {
            const auto& descriptor = wire.segments[i];
            if (descriptor.operation != static_cast<uint32_t>(GpuPaintWorkingOperation::Brush) ||
                descriptor.root_offset > wire.roots.size() ||
                descriptor.root_count > wire.roots.size() - descriptor.root_offset ||
                facets.size() > kGpuPaintPersistentHierarchyWorkingMaxRoots ||
                descriptor.root_count > kGpuPaintPersistentHierarchyWorkingMaxRoots - facets.size()) return;
            for (uint32_t r = 0u; r < descriptor.root_count; ++r) {
                const uint32_t facet = wire.roots[size_t(descriptor.root_offset) + r].facet_id;
                if (facet >= source_roots) return;
                facets.push_back(facet);
            }
        }
        std::sort(facets.begin(), facets.end());
        facets.erase(std::unique(facets.begin(), facets.end()), facets.end());
        checkpoint.cache_lookahead_facets = std::move(facets);
        checkpoint.cache_lookahead_segments = static_cast<uint32_t>(end - checkpoint.source_applied);
        checkpoint.cache_lookahead_packets = static_cast<uint32_t>((end - checkpoint.source_applied + packet_limit - 1u) / packet_limit);
        checkpoint.cache_growth_qualified = true;
    } catch (const std::bad_alloc&) {
        // Optional proof failure keeps the historical default available.
        surface_paint_host_memory_thread_rejections() = old_rejections;
    }
}

struct ArchiveCacheDeviceLimits {
    uint64_t buffer_bytes = 0u, ssbo_bytes = 0u, validation_records = 0u;
};

ArchiveCacheDeviceLimits archive_cache_device_limits()
{
    GLint64 ssbo_bytes = 0;
    GLint tbo_texels = 0, groups = 0;
    ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &ssbo_bytes);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &tbo_texels);
    ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0u, &groups);
    ArchiveCacheDeviceLimits limits;
    if (ssbo_bytes > 0) limits.ssbo_bytes = static_cast<uint64_t>(ssbo_bytes);
    if (ssbo_bytes > 0 && tbo_texels > 0)
        limits.buffer_bytes = std::min({static_cast<uint64_t>(ssbo_bytes),
            uint64_t(tbo_texels) * sizeof(uint32_t),
            static_cast<uint64_t>(std::numeric_limits<GLsizeiptr>::max())});
    if (groups > 0)
        limits.validation_records = uint64_t(groups) * kGpuPaintPersistentHierarchyWorkingWorkgroupSize;
    return limits;
}

// Reserve the next COW pair, evidence and scratch without charging the new
// cache twice. Its driver ceiling uses the prospective root directory; later
// capacity growth must still pass ordinary exact dispatch admission.
bool archive_cache_next_dispatch_bytes(const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const ArchiveCheckpoint& checkpoint, const ArchiveCacheDeviceLimits& limits, uint64_t& out)
{
    out = 0u;
    const uint32_t roots = std::min(runtime.source.root_count,
        kGpuPaintPersistentHierarchyWorkingMaxFrontier);
    const uint64_t fixed_words = uint64_t(runtime.source.root_count) +
        uint64_t(roots) * (1u + kCowNodeWords);
    const uint64_t word_limit = std::min<uint64_t>(limits.buffer_bytes / sizeof(uint32_t), UINT32_MAX);
    if (roots == 0u || word_limit <= fixed_words || limits.validation_records == 0u) return false;
    const uint64_t driver_pages = std::min((word_limit - fixed_words) / kCowPageWords,
        limits.validation_records);
    const uint32_t pages = static_cast<uint32_t>(std::min({driver_pages,
        uint64_t(checkpoint.resume_page_capacity),
        uint64_t(checkpoint.options.cow_override_page_max_capacity)}));
    uint64_t cow_bytes = 0u, evidence = 0u, owner = runtime.source.owner_resident_bytes;
    const uint64_t evidence_words = gpu_paint_persistent_hierarchy_page_dirty_bitmap_word_capacity(roots, pages);
    if (pages == 0u || evidence_words > UINT32_MAX ||
        !cow_override_layout_bytes(runtime.source.root_count, roots, pages, cow_bytes) ||
        !checked_add_u64(sizeof(GpuPaintPersistentHierarchyGpuHeader), cow_bytes) ||
        !working_evidence_bytes(static_cast<uint32_t>(evidence_words), evidence) ||
        !checked_add_u64(sizeof(GpuPaintPersistentHierarchyGpuHeader), owner) ||
        !checked_add_u64(kMinimumBufferBytes, owner)) return false;
    const uint64_t scratch = std::max(checkpoint.options.scratch_budget_bytes,
        retained_scratch_resident_bytes(runtime));
    return gpu_paint_persistent_hierarchy_working_admit_peak_residency(owner,
        cow_bytes, evidence, evidence, scratch, UINT64_MAX, out);
}

GpuPaintWorkingCacheGrowthRequest archive_cache_growth_request(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime, const ArchiveCheckpoint& checkpoint,
    const GpuPaintWorkingPageArchive& archive, uint64_t existing, uint64_t destination_fixed,
    const ArchiveCacheDeviceLimits& limits)
{
    GpuPaintWorkingCacheGrowthRequest request;
    if (archive.blocks.size() > UINT32_MAX) return request;
    // A fully folded successor can retain empty directory slots from its
    // predecessor. They need metadata, but no payload-cache slots. Match
    // WorkingPageCache::estimate_resident_bytes/create rather than subtracting
    // a nonexistent payload block from a metadata-only estimate.
    request.archive_blocks = archive.has_page_payload() ? static_cast<uint32_t>(archive.blocks.size()) : 0u;
    request.default_blocks = GpuPaintWorkingPageCache::capacity_blocks;
    request.block_payload_bytes = uint64_t(kGpuPaintArchiveBlockWords) * sizeof(uint32_t);
    const uint32_t base = std::min(request.archive_blocks, request.default_blocks);
    const uint64_t base_bytes = GpuPaintWorkingPageCache::estimate_resident_bytes(archive, base);
    const uint64_t base_payload = uint64_t(base) * request.block_payload_bytes;
    if (base_bytes == 0u || base_bytes < base_payload) return request;
    request.metadata_bytes = base_bytes - base_payload;
    request.checkpoint_existing_bytes = existing;
    request.checkpoint_destination_fixed_bytes = destination_fixed;
    request.configured_budget_bytes = checkpoint.budget;
    request.device_buffer_limit_bytes = limits.buffer_bytes;
    request.draw_reserve_blocks = archive.max_root_block_references;
    // A packed root may itself exceed the default cache contract. This is
    // mandatory demand even for a singleton/final checkpoint without lookahead.
    const bool root_growth_required = request.minimum_blocks() > base;
    request.growth_qualified = (checkpoint.cache_growth_qualified || root_growth_required) &&
        archive_cache_next_dispatch_bytes(runtime, checkpoint, limits, request.next_dispatch_fixed_bytes);
    if (!request.growth_qualified) return request;
    const auto memory = gpu_paint_query_memory_budget(existing);
    request.device_budget_bytes = memory.budget_bytes;
    request.device_telemetry_valid = memory.telemetry.source != GpuPaintMemorySource::Unavailable &&
        memory.telemetry.gpu_available_valid && (memory.telemetry.gpu_total_bytes == 0u ||
            memory.telemetry.gpu_available_bytes <= memory.telemetry.gpu_total_bytes);
    if (!request.device_telemetry_valid || request.device_budget_bytes == 0u ||
        !checkpoint.cache_growth_qualified || checkpoint.cache_lookahead_facets.empty()) return request;
    const auto old_rejections = surface_paint_host_memory_thread_rejections();
    try {
        // Bounded, tracked bitmap deduplicates transitive block references.
        SurfacePaintHostVector<uint32_t> seen((uint64_t(request.archive_blocks) + 31u) / 32u, 0u);
        for (uint32_t facet : checkpoint.cache_lookahead_facets) {
            const auto* root = archive.root(facet);
            if (!root || !root->blocks) continue;
            for (const auto& reference : *root->blocks) {
                const uint32_t block = reference.block;
                if (block >= request.archive_blocks) { request.growth_qualified = false; return request; }
                auto& word = seen[block / 32u];
                const uint32_t bit = 1u << (block % 32u);
                if ((word & bit) == 0u) { word |= bit; ++request.packet_blocks; }
            }
        }
    } catch (const std::bad_alloc&) {
        surface_paint_host_memory_thread_rejections() = old_rejections;
        // Optional packet counting may fail under host pressure. A mandatory
        // root still has its independent byte/device proof; discard the partial
        // packet count, not that proof.
        request.packet_blocks = 0u;
        request.growth_qualified = root_growth_required;
    }
    return request;
}


// Copy straight into budgeted typed inputs after the transfer fence. Avoid a
// second, window-sized byte vector overlapping the archive construction.
template<class Ranges>
bool read_archive_inputs(GLuint buffer, const Ranges& ranges,
    std::vector<GpuPaintArchiveInput>& inputs)
{
    inputs.reserve(ranges.size());
    for (const auto& range : ranges) {
        GpuPaintArchiveInput input;
        input.base_page_capacity = range.base;
        input.facets.resize(range.roots);
        input.roots.resize(range.roots);
        input.pages.resize(range.pages);
        inputs.emplace_back(std::move(input));
    }
    GLint saved = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_READ_BUFFER_BINDING, &saved);
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, buffer);
    for (size_t i = 0u; i < ranges.size(); ++i) {
        size_t offset = ranges[i].offset;
        const auto read = [&](auto& values) {
            const size_t bytes = values.size() * sizeof(values[0]);
            if (bytes) ::Slic3r::GUI::paint_compute::GetBufferSubData(GL_COPY_READ_BUFFER,
                GLintptr(offset), GLsizeiptr(bytes), values.data());
            gpu_paint_track_buffer_transfer(buffer, 0u, bytes);
            offset += bytes;
        };
        read(inputs[i].facets); read(inputs[i].roots); read(inputs[i].pages);
    }
    ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, GLuint(saved));
    return ::Slic3r::GUI::paint_compute::GetError() == GL_NO_ERROR;
}

// At most one CPU task and one GPU readback packet per runtime. The GPU keeps
// its original window/parent; this private archive is joined at checkpoint.
static void poll_archive_prefetch(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime, LayeredWorkingState& layers)
{
    if (!layers.archive_prefetch || layers.archive_prefetch->failed) return;
    auto& p = *layers.archive_prefetch;
    const auto old_rejections = surface_paint_host_memory_thread_rejections();
    try {
        if (p.prepared.valid()) {
            if (p.prepared.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            p.value = p.prepared.get();
            p.prepared = {};
            if (p.prepare_timing) {
                const auto& t = *p.prepare_timing;
                PaintProfiling::log_timing([&](auto& log) {
                    log << "phase=gpu_paint_archive_worker stroke_id=" << runtime.stroke_id
                        << " stage=prefetch result=consumed captured_pages=" << t.captured_pages
                        << " queued_us=" << t.queued_us << " started_us=" << t.started_us
                        << " finished_us=" << t.finished_us
                        << " worker_cpu_us=" << t.finished_us - t.started_us
                        << " owner_delivery_us=" << PaintProfiling::timestamp_us() - t.finished_us;
                });
                log_archive_prepare_failure(runtime.stroke_id, "prefetch", t.report);
                p.prepare_timing.reset();
            }
            if (!p.value) { p.failed = true; return; }
            ++p.chunks;
        }
        if (!p.fence) return;
        const uint64_t poll_started_us = PaintProfiling::timestamp_us();
        const GLenum wait = ::Slic3r::GUI::paint_compute::ClientWaitSync(p.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
        observe_working_submission(p.submission_timing, wait, runtime.stroke_id,
            "prefetch_copy", p.captured_pages, poll_started_us);
        if (wait == GL_TIMEOUT_EXPIRED) return;
        if (wait == GL_WAIT_FAILED) { p.failed = true; return; }
        ::Slic3r::GUI::paint_compute::DeleteSync(p.fence); p.fence = nullptr;
        p.gpu_timing.log(runtime.stroke_id, "prefetch_copy", p.captured_pages);
        const uint64_t read_started = PaintProfiling::timestamp_us();
        std::vector<GpuPaintArchiveInput> inputs;
        if (!read_archive_inputs(p.readback, p.ranges, inputs)) { p.failed = true; return; }
        PaintProfiling::log_timing([&](auto& log) {
            log << "phase=gpu_paint_archive_host_read stroke_id=" << runtime.stroke_id
                << " stage=prefetch bytes=" << p.bytes
                << " host_readback_us=" << PaintProfiling::timestamp_us() - read_started;
        });
        delete_buffer(p.readback); p.bytes = 0u; p.ranges.clear();
        std::promise<std::shared_ptr<const GpuPaintWorkingPageArchive>> promise;
        p.prepared = promise.get_future();
        auto previous = p.value;
        const auto cancel = p.cancel;
        const bool accumulating = p.chunks != 0u;
        const auto roots = runtime.source.root_count, pages = runtime.source.page_capacity;
        const auto stroke = runtime.stroke_id;
        const auto captured_pages = p.captured_pages;
        p.prepare_timing = std::make_shared<ArchivePrepareTiming>();
        const auto timing = p.prepare_timing;
        timing->queued_us = PaintProfiling::timestamp_us();
        timing->captured_pages = captured_pages;
        std::thread([promise = std::move(promise), previous, roots, pages,
                     accumulating, cancel, stroke, captured_pages, timing, inputs = std::move(inputs)]() mutable {
            try {
                const uint64_t started = PaintProfiling::timestamp_us();
                timing->started_us = started;
                GpuPaintArchivePrepareOptions options;
                options.addressing = GpuPaintArchiveAddressing::BlockPaged;
                options.stable_page_addresses = true;
                options.accumulate_changed_roots = accumulating;
                options.cancel = cancel;
                auto value = GpuPaintWorkingPageArchive::prepare(
                    previous, roots, pages, std::move(inputs), options, &timing->report);
                timing->finished_us = PaintProfiling::timestamp_us();
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_archive_overlap result=prepared stroke_id=" << stroke
                        << " captured_pages=" << captured_pages
                        << " cpu_prepare_us=" << (timing->finished_us - started)
                        << " archive_workers=" << (value ? value->prepare_worker_count : 0u)
                        << " valid=" << (value ? 1 : 0)
                        << " cancelled=" << (cancel->load(std::memory_order_relaxed) ? 1 : 0);
                });
                promise.set_value(std::move(value));
            } catch (...) { promise.set_exception(std::current_exception()); }
        }).detach();
    } catch (...) {
        surface_paint_host_memory_thread_rejections() = old_rejections;
        p.failed = true; // checkpoint may reread the complete verified window
    }
}

static void queue_archive_prefetch(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime, LayeredWorkingState& layers,
    const GpuPaintPersistentHierarchyWorkingGlSet& set, uint32_t base,
    bool uses_parent, uint64_t budget)
{
    if (!layers.height_roots_independent ||
        !layers.committed_canonical_rebase.root_facets.empty() ||
        !layers.committed_canonical_rebase.pages.empty() ||
        set.work_continuation_pending ||
        !set.publication_verified || !set.continuation_pending || budget == 0u)
        return;
    poll_archive_prefetch(runtime, layers);
    if (layers.archive_prefetch && (layers.archive_prefetch->failed ||
        layers.archive_prefetch->readback != 0u)) return;
    const uint32_t captured = layers.archive_prefetch ? layers.archive_prefetch->captured_pages : 0u;
    // About 40 MiB per normal packet. If CPU preparation falls behind, retain
    // only one waiting packet and let checkpoint capture the remaining suffix.
    constexpr uint32_t chunk_pages = 524'288u;
    if (set.cow_override_page_count < captured ||
        set.cow_override_page_count - captured < chunk_pages) return;
    const auto old_rejections = surface_paint_host_memory_thread_rejections();
    try {
        if (!layers.archive_prefetch) {
            // Stable windows do not recycle old virtual holes. Under address
            // pressure let the established compacting checkpoint reuse them;
            // repeated strokes must not grow an unbounded sparse address space.
            if (!cow_virtual_page_capacity_fits(
                    uint64_t(base) + set.cow_override_page_capacity))
                return;
            if (layers.page_cache) {
                const auto& archive = *layers.page_cache->archive;
                size_t holes = 0u;
                for (uint32_t b = 0u; b < archive.blocks.size(); ++b)
                    if (!archive.has_block(b)) ++holes;
                // The initial READY parent may reserve one mostly empty
                // window. A few KiB of directory holes is cheaper than
                // repacking it immediately; reclaim after two whole windows
                // of holes, or earlier when approaching the address limit.
                const size_t window_blocks = (size_t(set.cow_override_page_capacity) +
                    kGpuPaintArchivePagesPerBlock - 1u) / kGpuPaintArchivePagesPerBlock;
                if (holes > std::max<size_t>(2u * window_blocks, archive.blocks.size() / 4u)) return;
            }
            auto p = std::make_unique<ArchivePrefetch>();
            p->owner_buffer = set.cow_override_ssbo; p->base = base;
            p->wire_base = set.wire_base_segment_count;
            p->value = layers.page_cache ? layers.page_cache->archive : nullptr;
            layers.archive_prefetch = std::move(p);
        }
        auto& p = *layers.archive_prefetch;
        if (p.owner_buffer != set.cow_override_ssbo || p.base != base ||
            p.wire_base != set.wire_base_segment_count ||
            p.captured_roots > set.cow_root_override_count) { p.failed = true; return; }
        p.ranges.clear();
        uint64_t bytes = 0u;
        const auto range = [&](const auto& source, uint32_t source_base,
                               uint32_t root_begin, uint32_t page_begin) {
            const uint32_t roots = source.cow_root_override_count - root_begin;
            const uint32_t pages = source.cow_override_page_count - page_begin;
            p.ranges.push_back({source_base + page_begin, root_begin, page_begin,
                roots, pages, size_t(bytes)});
            bytes += uint64_t(roots) * 20u + uint64_t(pages) * 80u;
        };
        const bool old_parent = uses_parent && !layers.page_cache && p.captured_pages == 0u;
        const auto& parent = layers.candidate_parent_is_ready ? runtime.ready : layers.shared_base;
        if (old_parent) range(parent, runtime.source.page_capacity, 0u, 0u);
        range(set, base, p.captured_roots, p.captured_pages);
        if (bytes > (128ull << 20)) return;
        uint64_t existing = archive_existing_residency(runtime, layers);
        uint64_t candidate_evidence = 0u;
        if (!working_evidence_bytes(set.dispatch_evidence_word_capacity, candidate_evidence) ||
            !checked_add_u64(set.hierarchy.resident_bytes, existing) ||
            !checked_add_u64(candidate_evidence, existing) || existing > budget || bytes > budget - existing)
            return;
        // Optional staging cannot consume the host headroom required by the
        // mandatory terminal join. The ledger remains the allocation arbiter.
        const auto host = surface_paint_host_memory().stats();
        if (host.used_bytes > host.limit_bytes || bytes > (host.limit_bytes - host.used_bytes) / 3u)
            return;
        if (!create_buffer(p.readback, size_t(bytes), GL_STREAM_READ)) { p.failed = true; return; }
        p.bytes = bytes;
        const uint64_t copy_started = PaintProfiling::timestamp_us();
        p.gpu_timing.begin();
        size_t index = 0u;
        const auto copy = [&](const auto& source) {
            const auto& r = p.ranges[index++];
            const size_t facet_bytes = size_t(r.roots) * 4u, node_bytes = size_t(r.roots) * 16u;
            const auto transfer = [&](size_t src, size_t dst, size_t count) {
                return count == 0u || copy_buffer_range(source.cow_override_ssbo, p.readback, src, dst, count);
            };
            return transfer((size_t(runtime.source.root_count) + r.root_begin) * 4u, r.offset, facet_bytes) &&
                transfer((size_t(runtime.source.root_count) + source.cow_root_override_capacity) * 4u + size_t(r.root_begin) * 16u,
                    r.offset + facet_bytes, node_bytes) &&
                transfer((size_t(runtime.source.root_count) + size_t(source.cow_root_override_capacity) * 5u) * 4u + size_t(r.page_begin) * 80u,
                    r.offset + facet_bytes + node_bytes, size_t(r.pages) * 80u);
        };
        if ((old_parent && !copy(parent)) || !copy(set)) { p.failed = true; return; }
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        p.gpu_timing.end();
        p.fence = ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!p.fence) { p.failed = true; return; }
        flush_working_submission(p.submission_timing, copy_started);
        p.captured_roots = set.cow_root_override_count;
        p.captured_pages = set.cow_override_page_count;
        p.total_bytes += bytes;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_archive_overlap result=queued stroke_id=" << runtime.stroke_id
                << " captured_pages=" << p.captured_pages << " captured_roots=" << p.captured_roots
                << " packet_bytes=" << bytes << " cpu_in_flight=" << (p.prepared.valid() ? 1 : 0)
                << " completed_chunks=" << p.chunks << " max_cpu_tasks=1 max_readbacks=1";
        });
    } catch (...) {
        surface_paint_host_memory_thread_rejections() = old_rejections;
        if (layers.archive_prefetch) layers.archive_prefetch->failed = true;
    }
}

static GpuPaintPersistentHierarchyWorkingRuntimeStatus start_archive_checkpoint(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire, GLuint program,
    uint64_t update, const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report, uint64_t complete_wire_hash = 0u)
{
    using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
    auto& layers = layered_state(runtime);
    populate_working_evidence_report(report, runtime.ready);
    if (layers.archive_checkpoint) return report.status = Status::Busy;
    const auto reject = [&](Status status) {
        return fail(status, report);
    };
    if (!options.page_native_fast_path || wire.segments.empty() ||
        !ready_page_layout_is_valid(runtime, &layers) || !runtime.ready.applied_segment_count)
        return reject(Status::SourceNotReady);
    // Qualify the original entry before optional-prefix discard can widen it.
    const auto sealed_brush_bounds = capture_sealed_brush_layout_bounds(
        runtime, layers, wire, update, complete_wire_hash, options);
    poll_archive_prefetch(runtime, layers);
    if (layers.archive_prefetch &&
        (layers.archive_prefetch->failed || layers.archive_prefetch->captured_pages == 0u ||
         layers.archive_prefetch->owner_buffer != runtime.ready.cow_override_ssbo ||
         layers.archive_prefetch->base != (layers.ready_uses_shared_base ?
             layers.ready_base_page_capacity : runtime.source.page_capacity) ||
         layers.archive_prefetch->wire_base != runtime.ready.wire_base_segment_count ||
         layers.archive_prefetch->captured_roots > runtime.ready.cow_root_override_count ||
         layers.archive_prefetch->captured_pages > runtime.ready.cow_override_page_count))
    {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_archive_overlap result=discarded stroke_id=" << runtime.stroke_id
                << " fallback=verified_full_window"
                << " reason=" << (layers.archive_prefetch->failed ? "prefix_failed" :
                    layers.archive_prefetch->wire_base != runtime.ready.wire_base_segment_count ? "wire_rebased" :
                    layers.archive_prefetch->owner_buffer != runtime.ready.cow_override_ssbo ? "owner_changed" : "range_or_base_mismatch")
                << " captured_pages=" << layers.archive_prefetch->captured_pages
                << " old_wire_base=" << layers.archive_prefetch->wire_base
                << " ready_wire_base=" << runtime.ready.wire_base_segment_count;
        });
        layers.archive_prefetch.reset();
    }
    try {
        gpu_paint_refresh_host_memory_budget("archive_checkpoint", runtime.stroke_id);
        auto pending = std::make_unique<ArchiveCheckpoint>();
        pending->start_us = PaintProfiling::timestamp_us();
        pending->program = program; pending->update = update;
        pending->source_update = runtime.ready.update_serial;
        pending->source_wire_base = runtime.ready.wire_base_segment_count;
        pending->source_applied = runtime.ready.applied_segment_count;
        pending->requested = static_cast<uint32_t>(wire.segments.size());
        pending->operation = static_cast<GpuPaintWorkingOperation>(wire.segments.front().operation);
        pending->trigger_reason = runtime.checkpoint_admission_reason;
        const auto absolute_prefix = [](uint64_t base, uint32_t applied, uint64_t& out) {
            if (base > std::numeric_limits<uint64_t>::max() - applied) return false;
            out = base + applied;
            return true;
        };
        const bool source_prefix_valid = absolute_prefix(pending->source_wire_base,
            pending->source_applied, pending->source_absolute_prefix);
        // A committed parent belongs to the preceding stroke. Its old wire
        // counters cannot bound this transaction's first materialized prefix.
        const bool parent_prefix_valid = !layers.shared_base_valid ||
            layers.shared_base_is_committed_baseline ||
            absolute_prefix(layers.shared_base.wire_base_segment_count,
                layers.shared_base.applied_segment_count, pending->parent_absolute_prefix);
        pending->brush_prefix_advanced = pending->operation == GpuPaintWorkingOperation::Brush &&
            source_prefix_valid && parent_prefix_valid &&
            pending->source_absolute_prefix > pending->parent_absolute_prefix;
        pending->budget = options.total_residency_budget_bytes;
        pending->options = options;
        pending->sealed_brush_bounds = sealed_brush_bounds;
        pending->sealed_wire_hash = sealed_brush_bounds.complete ? complete_wire_hash : 0u;
        capture_archive_cache_lookahead(*pending, wire, runtime.source.root_count);
        pending->page_native_fast_path = options.page_native_fast_path;
        pending->page_native_height_fast_path = options.page_native_height_fast_path;
        pending->stable_page_addresses = layers.archive_prefetch != nullptr;
        pending->prefetched_pages = layers.archive_prefetch ?
            layers.archive_prefetch->captured_pages : 0u;
        // archive_checkpoint_pages is the post-checkpoint working-window
        // target.  Clamping it back to the ordinary initial capacity silently
        // defeated the HeightRange fast-drain policy and forced the same large
        // terminal operation through dozens of 256K-page checkpoints.  The
        // selected value is a scheduling preference, not an allocation grant.
        // Preserve growth learned before this flatten; resetting dense Brush
        // work to 64K here repeated the same overflow/archive cycle hundreds
        // of times. The next dispatch still admits the complete allocation peak.
        pending->resume_page_capacity = gpu_paint_persistent_hierarchy_checkpoint_resume_preference(
            options.archive_checkpoint_pages, runtime.cow_override_page_capacity_hint,
            options.cow_override_page_minimum_capacity,
            options.cow_override_page_max_capacity);
        const bool old_parent = layers.shared_base_valid && !layers.page_cache &&
            pending->prefetched_pages == 0u;
        const auto add_input = [&](const GpuPaintPersistentHierarchyWorkingGlSet& set,
                                   uint32_t base, uint32_t roots_begin, uint32_t pages_begin) {
            const uint32_t roots = set.cow_root_override_count - roots_begin;
            const uint32_t pages = set.cow_override_page_count - pages_begin;
            pending->inputs.push_back({base + pages_begin, roots, pages,
                pending->readback_bytes, roots_begin, pages_begin});
            pending->readback_bytes += size_t(roots) * 20u + size_t(pages) * 80u;
        };
        if (old_parent) add_input(layers.shared_base, runtime.source.page_capacity, 0u, 0u);
        add_input(runtime.ready, layers.ready_uses_shared_base ? layers.ready_base_page_capacity : runtime.source.page_capacity,
            layers.archive_prefetch ? layers.archive_prefetch->captured_roots : 0u,
            pending->prefetched_pages);
        pending->readback_bytes += sizeof(GpuPaintPersistentHierarchyGpuHeader);
        // The inactive sibling is reproducible from READY; it is neither the
        // renderer nor the checkpoint source and need not overlap readback.
        release_work_set(runtime.candidate);
#ifdef __APPLE__
        // No traversal is consumed by the archive transfer. Drop only idle
        // scratch before the two mirrored directories overlap. The next slice
        // recreates it without losing any append data or history chains.
        if (!runtime.ready.dispatch_pending && !runtime.ready.work_continuation_pending &&
            !runtime.append_rebase_relocation_in_flight)
            report.checkpoint_retired_scratch_bytes = release_idle_frontier_and_patch(runtime);
#endif
        uint64_t existing = archive_existing_residency(runtime, layers);
        // A retained prefix may still own its one admitted GPU readback packet.
        // Include it in the join peak; do not silently enlarge the budget.
        if (layers.archive_prefetch &&
            !checked_add_u64(layers.archive_prefetch->bytes, existing))
            existing = UINT64_MAX;
        if (existing > pending->budget || pending->readback_bytes > pending->budget - existing) {
            if (layers.archive_prefetch) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_archive_overlap result=discarded stroke_id=" << runtime.stroke_id
                        << " reason=join_budget fallback=verified_full_window previous_ready_preserved=1";
                });
                layers.archive_prefetch.reset();
                // Exactly one retry: the recursive call has no optional prefix.
                return start_archive_checkpoint(runtime, wire, program, update, options, report);
            }
            report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget;
            return reject(Status::AdmissionRejected);
        }
        pending->peak_bytes = existing + pending->readback_bytes;
        layers.archive_checkpoint = std::move(pending);
        auto& p = *layers.archive_checkpoint;
        if (!create_buffer(p.readback, p.readback_bytes, GL_STREAM_READ)) {
            release_archive_checkpoint(layers); return reject(Status::BufferCreateFailed);
        }
        size_t input = 0;
        p.readback_gpu_timing.begin();
        const auto copy_input = [&](const GpuPaintPersistentHierarchyWorkingGlSet& set) {
            const auto& range = p.inputs[input++];
            const size_t facet_bytes = size_t(range.roots) * 4u;
            const size_t node_bytes = size_t(range.roots) * 16u;
            const size_t page_bytes = size_t(range.pages) * 80u;
            const auto copy = [&](size_t source_offset, size_t dest_offset, size_t count) {
                return count == 0 || copy_buffer_range(set.cow_override_ssbo, p.readback, source_offset, dest_offset, count);
            };
            return copy((size_t(runtime.source.root_count) + range.root_begin) * 4u, range.offset, facet_bytes) &&
                copy((size_t(runtime.source.root_count) + set.cow_root_override_capacity) * 4u + size_t(range.root_begin) * 16u, range.offset + facet_bytes, node_bytes) &&
                copy((size_t(runtime.source.root_count) + size_t(set.cow_root_override_capacity) * 5u) * 4u + size_t(range.page_begin) * 80u,
                     range.offset + facet_bytes + node_bytes, page_bytes);
        };
        if ((old_parent && !copy_input(layers.shared_base)) || !copy_input(runtime.ready) ||
            !copy_buffer_range(runtime.ready.hierarchy.header_ssbo, p.readback, 0,
                p.readback_bytes - sizeof(p.source_header), sizeof(p.source_header))) {
            release_archive_checkpoint(layers); return reject(Status::BufferCopyFailed);
        }
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        p.readback_gpu_timing.end();
        p.fence = ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!p.fence) { release_archive_checkpoint(layers); return reject(Status::FenceFailed); }
        flush_working_submission(p.readback_timing, p.start_us);
        report.cow_checkpoint_requested = true;
        report.update_serial = update;
        report.continuation_pending = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_archive result=readback_queued stroke_id=" << runtime.stroke_id
                << " checkpoint_reason=" << gpu_paint_persistent_hierarchy_working_admission_reason_name(runtime.checkpoint_admission_reason)
                << " prefetched_pages=" << p.prefetched_pages
                << " delta_bytes=" << p.readback_bytes << " old_blocks_reused="
                << (layers.page_cache ? layers.page_cache->archive->blocks.size() : 0u);
        });
        return report.status = Status::Success;
    } catch (const SurfacePaintHostMemoryExceeded&) {
        gpu_paint_log_host_memory_rejection("archive_checkpoint_start", runtime.stroke_id);
        report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
        release_archive_checkpoint(layers); return reject(Status::AdmissionRejected);
    } catch (...) {
        release_archive_checkpoint(layers); return reject(Status::BufferCreateFailed);
    }
}

static GpuPaintPersistentHierarchyWorkingRuntimeStatus poll_archive_checkpoint(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report)
{
    using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
    auto& layers = layered_state(runtime);
    auto& p = *layers.archive_checkpoint;
    populate_working_evidence_report(report, runtime.ready);
    populate_wire_compaction_report(runtime, report);
    report.previous_ready_preserved = true;
    report.update_serial = p.update;
    report.requested_segment_count = p.requested;
    report.applied_segment_count = p.source_applied;
    report.wire_base_segment_count = p.source_wire_base;
    const auto reject = [&](Status status) {
        release_archive_checkpoint(layers);
        return fail(status, report);
    };
    const auto retry_compact = [&](const char* reason) {
        // No GPU parent/directory has been installed yet. READY still owns
        // every original page, so packing its complete window is lossless.
        release_archive_checkpoint(layers);
        runtime.cow_checkpoint_required = true;
        report.cow_checkpoint_requested = true;
        report.continuation_pending = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_archive_overlap result=join_retry_full_window stroke_id="
                << runtime.stroke_id << " reason=" << reason << " previous_ready_preserved=1";
        });
        return report.status = Status::Paused;
    };
    if (!source_tuple_matches(runtime) || runtime.ready.update_serial != p.source_update ||
        runtime.ready.wire_base_segment_count != p.source_wire_base || runtime.ready.applied_segment_count != p.source_applied)
        return reject(Status::SourceStale);
    if (p.sealed_brush_bounds.complete && (!brush_input_seal_is_current(runtime) ||
        runtime.brush_frozen_wire_hash != p.sealed_wire_hash ||
        runtime.brush_frozen_update_serial != p.update ||
        runtime.brush_frozen_wire_base_segment_count != p.source_wire_base ||
        runtime.brush_frozen_segment_count != p.requested)) {
        // Losing only optional selection eligibility must not reject an input
        // the original CPU repair can still prepare from this exact packet.
        if (p.phase == ArchiveCheckpoint::Phase::Upload) return reject(Status::SourceStale);
        p.sealed_brush_bounds.complete = false;
        if (p.phase == ArchiveCheckpoint::Phase::Readback) p.layout_repair_fallback = true;
    }
    const auto pending_host = [&] {
        report.cow_checkpoint_requested = true;
        report.continuation_pending = true;
        return report.status = Status::Pending;
    };
    const auto log_host_pressure = [&](const char* result) {
        const auto memory = surface_paint_host_memory().stats();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_host_pressure stage=archive_checkpoint result=" << result
                << " stroke_id=" << runtime.stroke_id
                << " checkpoint=" << runtime.cow_checkpoint_count + 1u
                << " retries=" << p.host_pressure.retries
                << " retry_limit=" << GpuPaintHostPressureRecovery::max_retries
                << " wait_us=" << p.host_pressure.total_wait_us(PaintProfiling::timestamp_us())
                << " timeout_us=" << GpuPaintHostPressureRecovery::timeout_us
                << " probe_required_bytes=" << p.host_pressure.required_bytes
                << " reclaimed_optional_payload_bytes=" << p.host_pressure_reclaimed_bytes
                << " retained_readback_bytes=" << (p.readback ? p.readback_bytes : 0u)
                << " host_used_bytes=" << memory.used_bytes
                << " host_limit_bytes=" << memory.limit_bytes
                << " previous_ready_preserved=1 budget_override=0";
        });
    };
    const auto previous_rejections = surface_paint_host_memory_thread_rejections();
    const ScopedWorkingDispatchCallerState caller_gl_state;
    try {
        if (p.host_pressure.waiting) {
            const uint64_t now = PaintProfiling::timestamp_us();
            if (!p.host_pressure.probe_due(now)) return pending_host();
            if (!p.host_pressure.exhausted(now))
                gpu_paint_refresh_host_memory_budget("archive_checkpoint_retry", runtime.stroke_id);
            const auto memory = surface_paint_host_memory().stats();
            const auto action = p.host_pressure.poll(now, memory.used_bytes, memory.limit_bytes);
            if (action == GpuPaintHostPressureAction::Wait) return pending_host();
            if (action == GpuPaintHostPressureAction::Exhausted) {
                log_host_pressure("exhausted");
                report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
                return reject(Status::AdmissionRejected);
            }
            log_host_pressure("retry");
        }
        if (p.fence) {
            const uint64_t poll_started_us = PaintProfiling::timestamp_us();
            const GLenum wait = ::Slic3r::GUI::paint_compute::ClientWaitSync(p.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
            const bool uploading = p.phase == ArchiveCheckpoint::Phase::Upload;
            observe_working_submission(uploading ? p.upload_timing : p.readback_timing,
                wait, runtime.stroke_id, uploading ? "archive_metadata" : "archive_copy", runtime.cow_checkpoint_count + 1u,
                poll_started_us);
            runtime.progress_fences.observe(PaintProfiling::timestamp_us(), 0u, p.update, "archive",
                wait == GL_TIMEOUT_EXPIRED ? GpuPaintProgressFenceResult::Pending :
                wait == GL_WAIT_FAILED ? GpuPaintProgressFenceResult::Failed : GpuPaintProgressFenceResult::Ready);
            if (wait == GL_TIMEOUT_EXPIRED) return report.status = Status::Pending;
            if (wait == GL_WAIT_FAILED) return reject(Status::FenceFailed);
            ::Slic3r::GUI::paint_compute::DeleteSync(p.fence); p.fence = nullptr;
            (uploading ? p.upload_gpu_timing : p.readback_gpu_timing).log(runtime.stroke_id,
                uploading ? "archive_metadata" : "archive_copy", runtime.cow_checkpoint_count + 1u);
        }
        if (p.phase == ArchiveCheckpoint::Phase::Readback) {
            if (p.prefetched_pages != 0u) {
                poll_archive_prefetch(runtime, layers);
                const auto& prefix = layers.archive_prefetch;
                if (!prefix || prefix->failed) {
                    // The READY window is still intact. Discard only optional
                    // staging and retry its full readback on the next dispatch.
                    return retry_compact("prefix_prepare_failed");
                }
                if (prefix->prepared.valid() || prefix->readback != 0u)
                    return report.status = Status::Pending;
            }
            // Read only AFTER the copy fence signaled. No live page is evicted
            // until the immutable CPU value AND GPU root directory are ready.
            p.readback_wait_us = PaintProfiling::timestamp_us() - p.start_us;
            const uint64_t host_read_started = PaintProfiling::timestamp_us();
            GLint saved = 0;
            ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_READ_BUFFER_BINDING, &saved);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, p.readback);
            ::Slic3r::GUI::paint_compute::GetBufferSubData(GL_COPY_READ_BUFFER,
                GLintptr(p.readback_bytes - sizeof(p.source_header)),
                sizeof(p.source_header), &p.source_header);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, GLuint(saved));
            if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return reject(Status::HeaderReadbackFailed);
            if (p.source_header.header_version != kGpuPaintPersistentHierarchyGpuHeaderVersion ||
                p.source_header.root_count != runtime.source.root_count ||
                p.source_header.page_capacity != runtime.ready.hierarchy.page_capacity ||
                p.source_header.publication_state != static_cast<uint32_t>(GpuPaintPersistentHierarchyPublicationState::Ready) ||
                p.source_header.validation_error_count != 0u ||
                p.source_header.reserved2 != runtime.ready.cow_root_override_count ||
                p.source_header.allocation_count != runtime.ready.cow_override_page_count)
                return reject(Status::PublicationRejected);
            std::vector<GpuPaintArchiveInput> inputs;
            if (!read_archive_inputs(p.readback, p.inputs, inputs)) return reject(Status::HeaderReadbackFailed);
            p.host_readback_us = PaintProfiling::timestamp_us() - host_read_started;
            // Page-native retries reread this immutable, already fenced packet.
            // Retain it through CPU prepare only; no second GPU copy or worker.
            // Its bytes were admitted at checkpoint start and remain accounted.
            if (!p.page_native_fast_path) delete_buffer(p.readback);
            p.prepare_begin_us = PaintProfiling::timestamp_us();
            const auto previous = p.prefetched_pages != 0u ? layers.archive_prefetch->value :
                (layers.page_cache ? layers.page_cache->archive : nullptr);
            GpuPaintArchivePrepareOptions prepare_options;
            prepare_options.addressing = GpuPaintArchiveAddressing::BlockPaged;
            prepare_options.stable_page_addresses = p.stable_page_addresses;
            prepare_options.compact_inherited_pages = !p.stable_page_addresses;
            static const bool sparse_repack = [] {
                const char* flag = std::getenv("CREALITY_GPU_PAINT_SPARSE_PAGE_REPACK");
                return !flag || std::strcmp(flag, "0") != 0;
            }();
            prepare_options.compact_sparse_pages = sparse_repack;
            prepare_options.accumulate_changed_roots = p.prefetched_pages != 0u;
            prepare_options.cancel = p.cancel;
            std::promise<std::unique_ptr<std::shared_ptr<const GpuPaintWorkingPageArchive>>> promise;
            p.prepared = promise.get_future().share();
            const auto worker_notification = runtime.archive_worker_notification;
            const auto worker_result = p.prepared;
            const auto roots = runtime.source.root_count, pages = runtime.source.page_capacity;
            p.prepare_timing = std::make_shared<ArchivePrepareTiming>();
            const auto timing = p.prepare_timing;
            timing->queued_us = PaintProfiling::timestamp_us();
            const bool empty_tail = p.prefetched_pages != 0u && previous &&
                std::all_of(inputs.begin(), inputs.end(), [](const auto& input) {
                    return input.roots.empty() && input.pages.empty();
                });
            const auto sealed_brush_bounds = p.layout_repair_fallback ?
                GpuPaintArchiveSealedBrushBounds{} : p.sealed_brush_bounds;
            // Even an empty tail may need root-local layout repair. Perform it
            // on this worker using already captured bytes, not on the GUI
            // thread and not by rereading the entire READY window from GL.
            std::thread([promise = std::move(promise), previous, roots, pages, prepare_options, timing, empty_tail, sealed_brush_bounds, worker_notification, worker_result, inputs = std::move(inputs)]() mutable {
                try {
                    timing->started_us = PaintProfiling::timestamp_us();
                    static const bool host_repair = [] {
                        const char* flag = std::getenv("CREALITY_GPU_PAINT_PREFETCH_HOST_REPAIR");
                        return !flag || std::strcmp(flag, "0") != 0;
                    }();
                    auto primary_options = prepare_options;
                    primary_options.compact_sparse_pages = false;
                    // Let the host repair inspect the completed delta first.
                    // Eager inherited compaction would already have copied the
                    // entire old subtree before selective repair can reuse it.
                    if (host_repair) primary_options.compact_inherited_pages = false;
                    auto value = empty_tail ? previous : GpuPaintWorkingPageArchive::prepare(
                        previous, roots, pages, std::move(inputs), primary_options, &timing->report);
                    if (value && (host_repair ||
                        (!prepare_options.stable_page_addresses && prepare_options.compact_sparse_pages))) {
                        if (sealed_brush_bounds.complete) {
                            const auto primary_id = reinterpret_cast<uintptr_t>(value.get());
                            const auto primary_revision = value->revision;
                            const auto primary_blocks = value->blocks.size();
                            const auto primary_max_root_blocks = value->max_root_block_references;
                            auto layout = GpuPaintWorkingPageArchive::prepare_sealed_brush_layout(
                                value, prepare_options, sealed_brush_bounds);
                            timing->sealed_brush_progress = layout.progress;
                            PaintProfiling::log_info([&](auto& log) {
                                log << "phase=gpu_paint_sealed_brush_layout_selection result="
                                    << (layout.progress.qualified ? "qualified" : "legacy")
                                    << " worker_queued_us=" << timing->queued_us
                                    << " primary_archive_id=" << primary_id
                                    << " primary_archive_revision=" << primary_revision
                                    << " primary_archive_blocks=" << primary_blocks
                                    << " primary_max_root_blocks=" << primary_max_root_blocks
                                    << " unit_count=" << sealed_brush_bounds.unit_count
                                    << " maximum_unit_roots=" << sealed_brush_bounds.maximum_unit_roots
                                    << " selected_available=" << (layout.archive ? 1 : 0)
                                    << " physical_admission_proof=0";
                            });
                            if (layout.archive) value = std::move(layout.archive);
                        } else {
                            auto repaired = GpuPaintWorkingPageArchive::repair_prefetched_layout(value, prepare_options);
                            // Failure keeps the existing root-locality/full-window
                            // fallback below; neither candidate has been published.
                            if (repaired) value = std::move(repaired);
                        }
                    }
                    timing->finished_us = PaintProfiling::timestamp_us();
                    if (!value && surface_paint_host_memory_thread_rejections() != 0u)
                        throw SurfacePaintHostMemoryExceeded();
                    auto result = std::make_unique<std::shared_ptr<const GpuPaintWorkingPageArchive>>(std::move(value));
                    if (timing->sealed_brush_progress.qualified)
                        promise.set_value_at_thread_exit(std::move(result));
                    else
                        promise.set_value(std::move(result));
                } catch (...) {
                    // A retry must not overlap this failed worker's remaining
                    // captured input owners or thread-local archive scratch.
                    promise.set_exception_at_thread_exit(std::current_exception());
                }
                if (worker_notification) {
                    try {
                        worker_notification([worker_result] {
                            return worker_result.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
                        });
                    } catch (...) {} // Optional wake admission keeps deadline polling.
                }
            }).detach();
            p.phase = ArchiveCheckpoint::Phase::Prepare;
            return report.status = Status::Pending;
        }
        if (p.phase == ArchiveCheckpoint::Phase::Prepare) {
            if (p.prepared.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return report.status = Status::Pending;
            p.prepare_wall_us = PaintProfiling::timestamp_us() - p.prepare_begin_us;
            auto archive = gpu_paint_take_archive_worker_result(p.prepared);
            GpuPaintArchivePrepareReport prepare_report;
            GpuPaintArchiveSealedBrushProgress layout_progress;
            if (p.prepare_timing) {
                const auto& t = *p.prepare_timing;
                p.prepare_cpu_us = t.finished_us - t.started_us;
                p.prepare_delivery_us = PaintProfiling::timestamp_us() - t.finished_us;
                PaintProfiling::log_timing([&](auto& log) {
                    log << "phase=gpu_paint_archive_worker stroke_id=" << runtime.stroke_id
                        << " stage=checkpoint result=consumed checkpoint=" << runtime.cow_checkpoint_count + 1u
                        << " queued_us=" << t.queued_us << " started_us=" << t.started_us
                        << " finished_us=" << t.finished_us
                        << " worker_cpu_us=" << p.prepare_cpu_us
                        << " owner_delivery_us=" << p.prepare_delivery_us;
                });
                prepare_report = t.report;
                layout_progress = t.sealed_brush_progress;
                log_archive_prepare_failure(runtime.stroke_id, "checkpoint", prepare_report);
                p.prepare_timing.reset();
            }
            if (!archive) {
                if (p.stable_page_addresses) return retry_compact("stable_prepare_failed");
                using Failure = GpuPaintArchivePrepareFailure;
                if (prepare_report.failure == Failure::VirtualPageCapacity ||
                    prepare_report.failure == Failure::FlatWordCapacity ||
                    prepare_report.failure == Failure::VirtualWordCapacity) {
                    report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::CowLayout;
                    return reject(Status::AdmissionRejected);
                }
                return reject(Status::PublicationRejected);
            }
            const bool retained_layout = layout_progress.qualified && !p.layout_repair_fallback;
            // Original results end retry eligibility at the original boundary.
            // The new retained result keeps only its already-fenced packet until
            // read-only preflight; it is deleted before any private GL creation.
            if (!retained_layout) delete_buffer(p.readback);
            if (layers.archive_prefetch) layers.archive_prefetch->value.reset();
            const auto log_layout = [&](const char* result, const char* reason) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_sealed_brush_layout result=" << result << " reason=" << reason
                        << " stroke_id=" << runtime.stroke_id << " checkpoint=" << runtime.cow_checkpoint_count + 1u
                        << " source_update=" << p.source_update << " source_applied=" << p.source_applied
                        << " wire_hash=" << p.sealed_wire_hash << " wire_base=" << p.source_wire_base
                        << " requested=" << p.requested << " unit_count=" << p.sealed_brush_bounds.unit_count
                        << " maximum_unit_roots=" << p.sealed_brush_bounds.maximum_unit_roots
                        << " archive_id=" << reinterpret_cast<uintptr_t>(archive.get())
                        << " archive_revision=" << archive->revision << " readback_id=" << p.readback
                        << " default_capacity_blocks=" << layout_progress.default_capacity_blocks
                        << " draw_reserve_blocks=" << layout_progress.draw_reserve_blocks
                        << " required_pin_blocks=" << layout_progress.required_pin_blocks
                        << " physical_admission_proof=0 budget_override=0 previous_ready_preserved=1";
                });
            };
            const auto retry_original_layout = [&](const char* reason) {
                if (!retained_layout || p.readback == 0u || p.prepared.valid() ||
                    p.ready.hierarchy.header_ssbo != 0u || p.ready.cow_override_ssbo != 0u || p.cache)
                    return reject(Status::PublicationRejected);
                log_layout("preflight_replay", reason);
                archive.reset(); // No candidate owner overlaps the original CPU replay.
                p.layout_repair_fallback = true;
                p.phase = ArchiveCheckpoint::Phase::Readback;
                report.cow_checkpoint_requested = report.continuation_pending = true;
                return report.status = Status::Pending; // Never fall through to publication.
            };
            if (retained_layout && !p.sealed_brush_bounds.complete)
                return retry_original_layout("seal_changed");
            // Raw GPU page order can scatter one root over many blocks. Do
            // not install a parent that the bounded cache cannot pin later.
            if (p.stable_page_addresses &&
                ((archive->blocks.size() > GpuPaintWorkingPageCache::capacity_blocks &&
                  archive->max_root_block_references > kGpuPaintArchiveWorkingPinGuarantee) ||
                 std::any_of(archive->checkpoint_changed_root_indices.begin(),
                     archive->checkpoint_changed_root_indices.end(), [&](uint32_t index) {
                         const auto& root = archive->roots[index];
                         return root.blocks && root.blocks->size() > kGpuPaintArchiveRootLocalityTarget;
                     }))) {
                archive.reset();
                return retry_compact("root_locality");
            }
            if (retained_layout && uint64_t(archive->blocks.size()) * kGpuPaintArchivePagesPerBlock > UINT32_MAX)
                return retry_original_layout("archive_virtual_capacity");
            const uint32_t parent_pages = std::max(1u, archive->page_capacity());
            const uint64_t base_64 = uint64_t(runtime.source.page_capacity) + parent_pages;
            if (!cow_virtual_page_capacity_fits(base_64 + 1u)) {
                if (retained_layout) return retry_original_layout("virtual_capacity");
                report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::CowLayout;
                return reject(Status::AdmissionRejected);
            }
            const uint32_t base = static_cast<uint32_t>(base_64);
            const uint64_t root_bytes = uint64_t(runtime.source.root_count) * 4u;
            const uint64_t existing = archive_existing_residency(runtime, layers);
            const uint64_t destination_fixed = sizeof(p.source_header) + root_bytes + 1024u;
            const auto device_limits = archive_cache_device_limits();
            auto cache_request = archive_cache_growth_request(runtime, p, *archive,
                existing, destination_fixed, device_limits);
#ifdef __APPLE__
            // Admission must cover both the logical checkpoint and the actual
            // remaining space, including copies still owned by the command queue.
            const auto metal = paint_compute::metal_memory_snapshot();
            cache_request.configured_budget_bytes = std::min(cache_request.configured_budget_bytes,
                gpu_paint_memory_add(existing, metal_logical_growth(metal.limit, metal.used)));
            // A full cache is optional. Keep the pinned root and separate draw
            // reserve required by the normal planner. A retained layout has its
            // own proof for the original capacity and must never be shrunk.
            if (!retained_layout && cache_request.block_payload_bytes && cache_request.archive_blocks) {
                const uint64_t fixed = gpu_paint_memory_add(gpu_paint_memory_add(existing,
                    destination_fixed), cache_request.metadata_bytes);
                const uint64_t budget = cache_request.configured_budget_bytes;
                const uint64_t slots = budget > fixed ? (budget - fixed) / cache_request.block_payload_bytes : 0;
                if (slots >= std::max(1u, cache_request.minimum_blocks()) &&
                    slots < std::min(cache_request.archive_blocks, cache_request.default_blocks))
                    cache_request.default_blocks = uint32_t(slots);
            }
#endif
            auto cache_plan = gpu_paint_plan_working_cache_growth(cache_request);
            if (!cache_plan.valid) {
                if (retained_layout) return retry_original_layout("cache_plan");
                report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget;
                if (p.stable_page_addresses) {
                    archive.reset();
                    return retry_compact("stable_directory_budget");
                }
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_archive result=rejected stroke_id=" << runtime.stroke_id
                        << " reason=cache_capacity_not_admitted"
                        << " archive_revision=" << archive->revision
                        << " max_root_blocks=" << archive->max_root_block_references
                        << " minimum_cache_blocks=" << cache_request.minimum_blocks()
                        << " default_blocks=" << cache_request.default_blocks
                        << " growth_qualified=" << cache_request.growth_qualified
                        << " device_telemetry_valid=" << cache_request.device_telemetry_valid
                        << " old_owner_bytes=" << existing
                        << " configured_budget_bytes=" << cache_request.configured_budget_bytes
                        << " device_budget_bytes=" << cache_request.device_budget_bytes
                        << " device_buffer_limit_bytes=" << cache_request.device_buffer_limit_bytes
                        << " previous_ready_preserved=1";
                });
                return reject(Status::AdmissionRejected);
            }
            if (retained_layout) {
                const uint32_t actual_capacity = archive->has_page_payload() ?
                    std::min(cache_plan.selected_blocks, cache_request.archive_blocks) : 0u;
                const uint32_t actual_reserve = archive->blocks.size() <= actual_capacity ?
                    0u : archive->max_root_block_references;
                if (actual_capacity < layout_progress.default_capacity_blocks ||
                    actual_reserve > actual_capacity ||
                    layout_progress.required_pin_blocks > actual_capacity - actual_reserve)
                    return retry_original_layout("cache_progress");
            }
            p.cache_default_blocks = std::min(cache_request.default_blocks, cache_request.archive_blocks);
            p.cache_selected_blocks = cache_plan.selected_blocks;
            p.peak_bytes = std::max(p.peak_bytes, cache_plan.checkpoint_peak_bytes);
            if (retained_layout) {
                log_layout("retained", "preflight_passed");
                delete_buffer(p.readback);
            }
            p.upload_begin_us = PaintProfiling::timestamp_us();
            p.upload_gpu_timing.begin();
            // Copy scalar prefix metadata, then substitute fresh owned buffers.
            p.ready = runtime.ready;
            p.ready.hierarchy = {};
            p.ready.cow_override_ssbo = p.ready.cow_override_tbo = 0;
            p.ready.dispatch_evidence_ssbo = 0;
            p.ready.completion_fence = nullptr;
            p.ready.cow_initialized = false;
            p.ready.adaptive_batch_token = 0u;
            p.ready.dispatch_evidence_word_capacity = 0;
            bool created = false;
            if (!ensure_cow_set(p.ready, runtime.source, base, 1u, 1u, created) ||
                !ensure_working_evidence_set(p.ready, 1u,
                    GpuPaintDispatchEvidenceLayout::PageDirtyBitmap)) return reject(Status::BufferCreateFailed);
            auto header = p.source_header;
            header.page_capacity = base + 1u;
            split_u64(p.update, header.working_revision_lo, header.working_revision_hi);
            header.allocation_count = header.allocation_cursor = header.reserved2 = 0;
            header.validation_ready_page_count = header.validation_error_count = 0;
            header.pending_request_count = header.exhausted = header.allocation_failure_count = 0;
            header.free_base = base; header.free_count = 1u;
            if (!upload_buffer(p.ready.hierarchy.header_ssbo, &header, sizeof(header)) ||
                !clear_u32_buffer(p.ready.dispatch_evidence_ssbo,
                    0u)) return reject(Status::ScratchUploadFailed);
            const auto create_cache = [&](const GpuPaintWorkingCacheGrowthPlan& plan) {
                // Derive the exact fresh directory floor from the same estimate
                // used by admission. Incremental creation may retain larger
                // previous capacities, so permit it only when it cannot exceed
                // either this metadata shape or the selected payload slots.
                const uint64_t metadata_words = cache_request.metadata_bytes / sizeof(uint32_t);
                const uint64_t directory_words = std::max<uint64_t>(1u, archive->blocks.size());
                const uint64_t fixed_words = uint64_t(archive->source_root_count) + directory_words;
                const uint64_t fresh_root_capacity = metadata_words >= fixed_words ?
                    (metadata_words - fixed_words) / 5u : 0u;
                if (!p.cache_growth_fallback && p.page_native_fast_path &&
                    layers.page_cache && !layers.page_cache_borrowed &&
                    layers.page_cache->cached_block_capacity <= plan.selected_blocks &&
                    layers.page_cache->root_capacity <= fresh_root_capacity) {
                    const uint64_t patch_bytes = GpuPaintWorkingPageCache::incremental_scratch_bytes(*archive);
                    const uint64_t patch_budget = cache_request.device_telemetry_valid ?
                        std::min(p.budget, cache_request.device_budget_bytes) : p.budget;
                    uint64_t incremental_peak = 0u;
                    const bool incremental_admitted = gpu_paint_working_cache_incremental_peak_fits(
                        plan.checkpoint_peak_bytes, patch_bytes, patch_budget,
                        device_limits.ssbo_bytes, incremental_peak);
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_cache_incremental_admission scope=working_checkpoint"
                            << " stroke_id=" << runtime.stroke_id
                            << " persistent_peak_bytes=" << plan.checkpoint_peak_bytes
                            << " scratch_bytes=" << patch_bytes << " peak_bytes=" << incremental_peak
                            << " budget_bytes=" << patch_budget
                            << " patch_buffer_limit_bytes=" << device_limits.ssbo_bytes
                            << " admitted=" << incremental_admitted;
                    });
                    if (incremental_admitted) {
                        p.peak_bytes = std::max(p.peak_bytes, incremental_peak);
                        auto incremental = std::make_shared<GpuPaintWorkingPageCache>();
                        if (incremental->create_incremental(archive, *layers.page_cache, p.program,
                                p.ready.hierarchy.header_ssbo, plan.selected_blocks) &&
                            incremental->resident_bytes == plan.cache_bytes) {
                            p.cache = std::move(incremental);
                            p.incremental_page_cache = true;
                            return true;
                        }
                    }
                }
                auto fresh = std::make_shared<GpuPaintWorkingPageCache>();
                // Keep the prepared owner for a possible bounded fallback.
                if (!fresh->create(archive, p.program, p.ready.hierarchy.header_ssbo,
                        plan.selected_blocks) || fresh->resident_bytes != plan.cache_bytes) return false;
                p.cache = std::move(fresh);
                p.incremental_page_cache = false;
                return true;
            };
            bool cache_created = false;
            const auto old_rejections = surface_paint_host_memory_thread_rejections();
            if (cache_plan.expanded) {
                try { cache_created = create_cache(cache_plan); }
                catch (const std::bad_alloc&) {
                    surface_paint_host_memory_thread_rejections() = old_rejections;
                }
                if (!cache_created) {
                    // One finite attempt at the admitted historical default.
                    // READY, old cache/pins and prepared archive remain intact.
                    p.cache.reset();
                    p.cache_growth_fallback = true;
                    cache_request.growth_qualified = false;
                    cache_plan = gpu_paint_plan_working_cache_growth(cache_request);
                    if (!cache_plan.valid) {
                        report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::PageCachePins;
                        PaintProfiling::log_info([&](auto& log) {
                            log << "phase=gpu_paint_working_cache_growth stroke_id=" << runtime.stroke_id
                                << " result=rejected reason=allocation_failed_no_usable_default"
                                << " minimum_cache_blocks=" << cache_request.minimum_blocks()
                                << " previous_ready_preserved=1";
                        });
                        return reject(Status::AdmissionRejected);
                    }
                    p.cache_selected_blocks = cache_plan.selected_blocks;
                }
            }
            if (!cache_created && !create_cache(cache_plan))
                return p.stable_page_addresses ? retry_compact("stable_cache_create_failed") :
                    reject(Status::BufferCreateFailed);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_working_cache_growth stroke_id=" << runtime.stroke_id
                    << " archive_blocks=" << cache_request.archive_blocks
                    << " default_blocks=" << p.cache_default_blocks
                    << " selected_blocks=" << p.cache_selected_blocks
                    << " packet_blocks=" << cache_request.packet_blocks
                    << " lookahead_segments=" << p.cache_lookahead_segments
                    << " lookahead_packets=" << p.cache_lookahead_packets
                    << " lookahead_roots=" << p.cache_lookahead_facets.size()
                    << " draw_reserve_blocks=" << cache_request.draw_reserve_blocks
                    << " minimum_cache_blocks=" << cache_request.minimum_blocks()
                    << " pin_limit_blocks=" << p.cache->pin_limit_blocks()
                    << " qualified=" << cache_request.growth_qualified
                    << " packet_qualified=" << p.cache_growth_qualified
                    << " device_telemetry_valid=" << cache_request.device_telemetry_valid
                    << " expanded=" << cache_plan.expanded << " fallback=" << p.cache_growth_fallback
                    << " old_owner_bytes=" << existing
                    << " new_cache_bytes=" << cache_plan.cache_bytes
                    << " checkpoint_peak_bytes=" << cache_plan.checkpoint_peak_bytes
                    << " next_dispatch_fixed_bytes=" << cache_request.next_dispatch_fixed_bytes
                    << " next_dispatch_peak_bytes=" << cache_plan.next_dispatch_peak_bytes
                    << " configured_budget_bytes=" << cache_request.configured_budget_bytes
                    << " device_budget_bytes=" << cache_request.device_budget_bytes
                    << " device_buffer_limit_bytes=" << cache_request.device_buffer_limit_bytes;
            });
            if (retained_layout && (!p.cache || p.cache->failed ||
                p.cache->archive != archive || !p.cache->buffer || !p.cache->texture ||
                p.cache->cached_block_capacity < layout_progress.default_capacity_blocks ||
                p.cache->draw_reserve_blocks > p.cache->cached_block_capacity ||
                layout_progress.required_pin_blocks > p.cache->pin_limit_blocks() ||
                p.cache->pinned_block_count() != 0u)) {
                // Creation has already submitted private GL work. Reject only;
                // never restart CPU preparation or release the original pins.
                log_layout("postcreate_contract_rejected", "actual_cache_progress");
                return reject(Status::PublicationRejected);
            }
            p.parent = p.ready;
            p.parent.hierarchy.header_ssbo = 0;
            p.parent.dispatch_evidence_ssbo = 0;
            p.parent.dispatch_evidence_word_capacity = 0;
            p.parent.cow_override_ssbo = p.cache->buffer; p.parent.cow_override_tbo = p.cache->texture;
            p.parent.cow_override_bytes = p.cache->resident_bytes;
            p.parent.cow_directory_empty = false;
            p.parent.cow_root_override_capacity = p.cache->root_capacity;
            p.parent.cow_root_override_count = static_cast<uint32_t>(p.cache->archive->roots.size());
            p.parent.cow_override_page_capacity = p.parent.cow_override_page_count = parent_pages;
            p.parent.hierarchy.page_capacity = base;
            // The Page cache has an independent shared owner and is accounted
            // explicitly. The aliasing parent owns only this scalar header.
            p.parent.hierarchy.resident_bytes = sizeof(header);
            if (!create_buffer(p.parent.hierarchy.header_ssbo, sizeof(header), GL_DYNAMIC_COPY) ||
                !ensure_working_evidence_set(p.parent, 1u,
                    GpuPaintDispatchEvidenceLayout::PageDirtyBitmap)) return reject(Status::BufferCreateFailed);
            header.page_capacity = base; header.reserved2 = p.parent.cow_root_override_count;
            header.allocation_count = parent_pages; header.free_count = 0;
            if (!upload_buffer(p.parent.hierarchy.header_ssbo, &header, sizeof(header)) ||
                !clear_u32_buffer(p.parent.dispatch_evidence_ssbo,
                    0u)) return reject(Status::ScratchUploadFailed);
            p.ready.hierarchy.logical_hash = p.parent.hierarchy.logical_hash = runtime.ready.hierarchy.logical_hash;
            p.ready.hierarchy.wire_hash = p.parent.hierarchy.wire_hash = runtime.ready.hierarchy.wire_hash;
            p.ready.hierarchy.allocation_count = 0;
            p.parent.hierarchy.allocation_count = parent_pages;
            p.ready.hierarchy.publication_dispatched = p.parent.hierarchy.publication_dispatched = true;
            p.ready.cow_override_page_count = p.ready.cow_root_override_count = 0;
            p.ready.update_serial = p.parent.update_serial = p.update;
            p.ready.requested_segment_count = p.parent.requested_segment_count = p.requested;
            p.ready.continuation_pending = p.parent.continuation_pending = p.source_applied < p.requested;
            p.ready.hierarchy.working_revision = p.parent.hierarchy.working_revision = p.update;
            ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
            p.upload_gpu_timing.end();
            p.fence = ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            if (!p.fence) return reject(Status::FenceFailed);
            flush_working_submission(p.upload_timing, p.upload_begin_us);
            p.metadata_build_submit_us = PaintProfiling::timestamp_us() - p.upload_begin_us;
            p.phase = ArchiveCheckpoint::Phase::Upload;
            clear_dispatch_bindings();
            return report.status = Status::Pending;
        }
        // Publish only after private validation, upload, and the completion fence.
        release_work_set(runtime.ready);
        release_page_cache_and_alias_owner(
            layers.page_cache, layers.shared_base);
        runtime.ready = p.ready; p.ready = {};
        layers.shared_base = p.parent; p.parent = {};
        layers.page_cache = std::move(p.cache);
        layers.page_cache_borrowed = false;

        runtime.ready.publication_verified = runtime.ready.hierarchy.publication_verified = true;
        layers.shared_base.publication_verified = layers.shared_base.hierarchy.publication_verified = true;
        layers.shared_base_valid = layers.ready_uses_shared_base = true;
        layers.shared_base_is_committed_baseline = false;
        layers.ready_generation = ++layers.generation;
        layers.ready_base_page_capacity = layers.shared_base.hierarchy.page_capacity;
        layers.candidate_uses_shared_base = layers.candidate_parent_is_ready = false;
        layers.candidate_generation = layers.candidate_base_page_capacity = 0;
        layers.promoted_commit_valid = layers.promoted_ready_is_baseline = false;
        // The archive now owns the exact materialized prefix. These previous-
        // stroke physical patches are no longer a seed or cancellation owner.
        layers.committed_canonical_rebase = {};
        layers.prepared_canonical_rebase = {};
        layers.qualified_ready_structural_valid = false;
        runtime.cow_checkpoint_required = false;
        runtime.cow_checkpoint_no_progress = false;
        runtime.cow_checkpoint_page_capacity_hint = runtime.cow_override_page_growth_floor = 0;
        // Preserve the selected window as a preference, not a growth floor.
        // Next dispatch still admits the full retained + new allocation peak
        // and may select a smaller exact-fit shape under real pressure.
        runtime.cow_override_page_capacity_hint = p.resume_page_capacity;
        runtime.checkpoint_admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
        // A private Height replay owns a complete, immutable wire. Flatten
        // physical pages only: a finer revisit can still need predicates
        // before this archive prefix. Align to the caller's suffix at Adopt.
        const bool retire_history = !layers.height_private_replay_worker &&
            gpu_paint_working_history_may_retire(p.operation);
        runtime.checkpoint_wire_compaction_required = retire_history &&
            gpu_paint_checkpoint_requires_wire_compaction(runtime.ready.applied_segment_count);
        const uint32_t previous_segment_batch_limit = runtime.continuation_segment_batch_limit;
        const bool brush_slice_rearmed = p.operation == GpuPaintWorkingOperation::Brush &&
            p.brush_prefix_advanced &&
            p.trigger_reason != GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget;
        if (brush_slice_rearmed) {
            // This verified archive advanced the prefix and retired its local
            // allocation pressure. Reprobe the configured quantum while keeping
            // the complete geometry history and the observed frontier demand.
            runtime.continuation_segment_batch_limit = 0u;
        }
        ++runtime.publication_serial; ++runtime.cow_checkpoint_count;
        report.cow_checkpoint_published = report.ready_prefix_published = true;
        report.cow_checkpoint_count = runtime.cow_checkpoint_count;
        report.checkpoint_wire_compaction_required = runtime.checkpoint_wire_compaction_required;
        report.continuation_pending = runtime.ready.continuation_pending;
        report.root_count = runtime.source.root_count;
        report.page_capacity = runtime.ready.hierarchy.page_capacity;
        populate_working_evidence_report(report, runtime.ready);
        PaintProfiling::log_info([&](auto& log) {
            const auto& growth = layers.page_cache->archive->growth;
            const auto& reads = growth.reads;
            log << "phase=gpu_paint_page_archive result=published stroke_id=" << runtime.stroke_id
                << " archive_id=" << reinterpret_cast<uintptr_t>(layers.page_cache->archive.get())
                << " archive_revision=" << layers.page_cache->archive->revision
                << " checkpoint=" << runtime.cow_checkpoint_count << " archive_blocks=" << layers.page_cache->archive->blocks.size()
                << " history_retirement_allowed=" << (retire_history ? 1 : 0)
                << " height_private_replay=" << (layers.height_private_replay_worker ? 1 : 0)
                << " working_operation=" << uint32_t(p.operation)
                << " source_absolute_prefix=" << p.source_absolute_prefix
                << " parent_absolute_prefix=" << p.parent_absolute_prefix
                << " brush_prefix_advanced=" << (p.brush_prefix_advanced ? 1 : 0)
                << " brush_slice_rearmed=" << (brush_slice_rearmed ? 1 : 0)
                << " checkpoint_trigger="
                << gpu_paint_persistent_hierarchy_working_admission_reason_name(p.trigger_reason)
                << " previous_segment_batch_limit=" << previous_segment_batch_limit
                << " selected_segment_batch_limit=" << runtime.continuation_segment_batch_limit
                << " new_pages=" << layers.page_cache->archive->appended_page_count
                << " inherited_pages_repacked=" << layers.page_cache->archive->compacted_inherited_pages
                << " cold_reuse_policy=complete_root_backing_and_exact_subtree_v1"
                << " cold_reused_subtrees=" << growth.cold_reused_subtrees
                << " cold_reuse_proof_blocks=" << growth.cold_reuse_proof_blocks
                << " cold_reuse_proof_us=" << growth.cold_reuse_proof_us
                << " reader_policy=private_bounded_checkpoint_window_v1"
                << " reader_stats_scope=published_prepare"
                << " reader_cache_limit_bytes=" << reads.cache_limit_bytes
                << " reader_cache_peak_upper_bytes=" << reads.cache_peak_upper_bytes
                << " reader_cache_admission_fallbacks=" << reads.cache_admission_fallbacks
                << " reader_cold_blocks=" << reads.cold_blocks
                << " reader_cold_read_bytes=" << reads.cold_read_bytes
                << " reader_cold_read_us=" << reads.cold_read_us
                << " reader_cold_unique_blocks=" << reads.cold_unique_blocks
                << " reader_cold_reload_blocks=" << reads.cold_reload_blocks
                << " reader_cold_cached_pages=" << reads.cold_cached_pages
                << " reader_cold_diagnostics_complete=" << reads.cold_read_diagnostics_complete
                << " reader_failed_blocks=" << reads.failed_blocks
                << " max_root_blocks=" << layers.page_cache->archive->max_root_block_references
                << " pin_limit_blocks=" << layers.page_cache->pin_limit_blocks()
                << " resume_page_capacity=" << p.resume_page_capacity
                << " archive_window_policy=budget_scaled_v1"
                << " page_native_fast_path="
                << (p.page_native_fast_path ? 1 : 0)
                << " page_native_height_fast_path="
                << (p.page_native_height_fast_path ? 1 : 0)
                << " incremental_root_directory="
                << (p.incremental_page_cache ? 1 : 0)
                << " stable_page_addresses=" << (p.stable_page_addresses ? 1 : 0)
                << " host_layout_repaired=" << (p.stable_page_addresses &&
                    layers.page_cache->archive->stable_page_end == 0u ? 1 : 0)
                << " prefetched_pages=" << p.prefetched_pages
                << " overlap_chunks=" << (layers.archive_prefetch ? layers.archive_prefetch->chunks : 0u)
                << " overlap_readback_bytes=" << (layers.archive_prefetch ? layers.archive_prefetch->total_bytes : 0u)
                << " archive_workers=" << layers.page_cache->archive->prepare_worker_count
                << " root_patch_count="
                << layers.page_cache->archive->checkpoint_changed_root_indices.size()
                << " host_page_bytes=" << layers.page_cache->archive->host_bytes
                << " gpu_parent_bytes=" << layers.page_cache->resident_bytes
                << " archived_payload_recopy_bytes=0 gpu_old_pages_retired=1"
                << " delta_readback_bytes=" << p.readback_bytes
                << " root_count=" << layers.page_cache->archive->roots.size()
                << " peak_residency_bytes=" << p.peak_bytes
                << " residency_budget_bytes=" << p.budget
                << " readback_phase_us=" << p.readback_wait_us
                << " host_prepare_wall_us=" << p.prepare_wall_us
                << " host_readback_us=" << p.host_readback_us
                << " prepare_cpu_us=" << p.prepare_cpu_us
                << " prepare_delivery_us=" << p.prepare_delivery_us
                << " host_pressure_retries=" << p.host_pressure.retries
                << " host_pressure_wait_us=" << p.host_pressure.total_wait_us(PaintProfiling::timestamp_us())
                << " reclaimed_optional_payload_bytes=" << p.host_pressure_reclaimed_bytes
                << " metadata_build_submit_us=" << p.metadata_build_submit_us
                << " metadata_upload_phase_us=" << (PaintProfiling::timestamp_us() - p.upload_begin_us)
                << " checkpoint_wall_us=" << (PaintProfiling::timestamp_us() - p.start_us);
        });
        layers.archive_prefetch.reset();
        layers.archive_checkpoint.reset();
        return report.status = runtime.ready.continuation_pending ? Status::Paused : Status::Success;
    } catch (const SurfacePaintHostMemoryExceeded&) {
        gpu_paint_log_host_memory_rejection("archive_checkpoint_poll", runtime.stroke_id);
        // Readback allocations unwind before here. A failed prepare future has
        // already been consumed; never reset a live worker or retry after GL
        // metadata creation. READY/source identity is rechecked on every poll.
        if (p.page_native_fast_path && p.readback != 0u &&
            !p.prepared.valid() &&
            (p.phase == ArchiveCheckpoint::Phase::Readback || p.phase == ArchiveCheckpoint::Phase::Prepare)) {
            p.prepare_timing.reset();
            p.phase = ArchiveCheckpoint::Phase::Readback;
            if (layers.page_cache)
                p.host_pressure_reclaimed_bytes = gpu_paint_memory_add(p.host_pressure_reclaimed_bytes,
                    layers.page_cache->release_optional_host_memory());
            if (layers.paged_source_owner) {
                const auto source_view = layers.paged_source_owner->view();
                if (source_view.cow_parent_page_cache && source_view.cow_parent_page_cache != layers.page_cache.get())
                    p.host_pressure_reclaimed_bytes = gpu_paint_memory_add(p.host_pressure_reclaimed_bytes,
                        source_view.cow_parent_page_cache->release_optional_host_memory());
            }
            // A retry probe is a conservative headroom estimate, not a lease.
            // Include input/output workspace, not just the first tiny refused
            // allocation. The allocator still enforces every actual request.
            const auto rejected = surface_paint_host_memory().stats().rejected_bytes;
            const auto twice_packet = gpu_paint_memory_add(p.readback_bytes, p.readback_bytes);
            const uint64_t required = std::max(uint64_t(16u) << 20u,
                std::max(gpu_paint_memory_add(twice_packet, twice_packet), gpu_paint_memory_add(rejected, rejected)));
            if (p.host_pressure.begin(PaintProfiling::timestamp_us(), required)) {
                // This refusal is handled locally; do not poison later optional
                // fallback checks on the GUI thread with its TLS marker.
                surface_paint_host_memory_thread_rejections() = previous_rejections;
                log_host_pressure("waiting");
                return pending_host();
            }
            log_host_pressure("exhausted");
        }
        report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget;
        return reject(Status::AdmissionRejected);
    } catch (...) { return reject(Status::PublicationRejected); }
}
