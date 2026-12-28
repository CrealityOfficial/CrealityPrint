#include "PageGapSession.hpp"
#include "../Rendering/GapPreviewFormat.hpp"
#include "PageRegionSource.hpp"
#include "CpuPageGap.hpp"
#include "CpuSparsePageSource.hpp"
#include "PageGapTopology.hpp"
#include "PageQueryCheckpoint.hpp"
#include "PageFillMemory.hpp"
#include "../Integration/StrokeQueue.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include <atomic>
#include <chrono>
#include <future>

namespace Slic3r::GUI::PageFill {
namespace {
using Clock = std::chrono::steady_clock;
using Neighbors = std::shared_ptr<const std::vector<Vec3i32>>;
constexpr uint64_t TaskBytes = 128ull << 20;
constexpr GLuint PreviewUnit = 22u;
constexpr uint64_t ControlBytes = 256u << 10;

void copy_error(std::array<char, 512>& out, const char* text) noexcept
{
    size_t i = 0;
    for (; i + 1 < out.size() && text[i]; ++i) out[i] = text[i];
    out[i] = '\0';
}

class GapSource final : public cpu_sparse::Source {
public:
    GapSource(const PageRegionSource& source, Neighbors neighbors,
        cpu_sparse::PageSource::Progress progress, void* context, cpu_sparse::PageSource::Costs* costs,
        uint64_t& neighbor_calls, uint64_t& neighbor_ns, Clock::time_point deadline)
        : input(source), links(std::move(neighbors)), neighbor_calls(neighbor_calls), neighbor_ns(neighbor_ns),
          cancel(progress), cancel_context(context), timed(costs != nullptr && costs->timing),
          page(*source.owner, *source.topology, progress, context, costs, 32u, 256u, true, 1u, false, deadline)
    {
        cpu_sparse::detail::require(links && links->size() == source.geometry->its.indices.size(),
            "Gap immutable source neighbors unavailable");
    }
    uint32_t facets() const override { return page.facets(); }
    uint32_t group_count() const override { return page.group_count(); }
    uint32_t root_token(uint32_t root) override { return page.root_token(root); }
    std::array<uint32_t, 4> children(uint32_t group) override { return page.children(group); }
    cpu_sparse::Link neighbor(uint32_t root, uint32_t edge) override
    {
        ++neighbor_calls;
        const auto began = timed ? Clock::now() : Clock::time_point{};
        page.step();
        const auto result = cpu_sparse::gap_legacy_neighbor(*input.geometry, *links, root, edge);
        if (timed) neighbor_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - began).count());
        return result;
    }
    void check() override { page.check(); }
    void step() override
    {
        geometry_checks.step([&] { if (cancel) cancel(cancel_context); }, [&] { page.check(); });
    }
    void reset_tokens() override { page.reset_tokens(); }
    cpu_sparse::SourceCacheIdentity cache_identity() const noexcept override
    { return {input.owner.get(), input.baseline.archive.get(), links.get()}; }
    const PageRegionSource& input;
    Neighbors links;
    uint64_t& neighbor_calls;
    uint64_t& neighbor_ns;
    cpu_sparse::PageSource::Progress cancel;
    void* cancel_context;
    cpu_sparse::GeometryCheckpoint geometry_checks;
    bool timed = false;
    cpu_sparse::PageSource page;
};

// Two RGBA32UI texels per sorted member. The second texel binds its ordinal
// prefix to the descriptors of the exact Page revision used by the worker.
struct PreviewRows {
    std::vector<GpuPaintGapPreviewRow> rows;
    cpu_sparse::gap_detail::Charge charge;
    ~PreviewRows() { std::vector<GpuPaintGapPreviewRow>().swap(rows); }
};

struct GapWork {
    std::atomic<bool> cancelled{false};
    std::shared_ptr<PageRegionSource> source;
    Neighbors neighbors;
    Matrix3d area_transform = Matrix3d::Identity();
    std::shared_ptr<cpu_sparse::GapAnalysis> analysis;
    std::shared_ptr<GpuPaintRegionEdit> region;
    std::shared_ptr<PreviewRows> preview;
    float threshold = 0.f;
    uint64_t request = 0;
    Clock::time_point began = Clock::now();
    uint64_t host_peak = 0, page_reads = 0;
    uint64_t neighbor_calls = 0, neighbor_ns = 0, outer_checks = 0, outer_check_ns = 0;
    uint64_t memo_hits = 0, memo_entries = 0;
    cpu_sparse::PageSource::Costs costs;
    cpu_sparse::GranularPageReader::Stats granular;
    cpu_sparse::GapStats gap_stats;
    double analysis_ms = 0, plan_ms = 0;
    bool complete = false, built = false, receipt_logged = false;
    std::array<char, 512> error{};

    static void check_cancelled(void* context)
    {
        if (static_cast<GapWork*>(context)->cancelled.load(std::memory_order_relaxed))
            throw std::runtime_error("Gap analysis cancelled");
    }
    static void progress(void* context)
    {
        check_cancelled(context);
        const auto& work = *static_cast<GapWork*>(context);
        if (Clock::now() - work.began >= std::chrono::seconds(30)) throw std::runtime_error("Gap analysis deadline");
    }

    void run() noexcept
    {
        costs.timing = false; // Keep real call counts; elapsed phase timing is sufficient in production.
        uint64_t retained = analysis ? analysis->accounted_bytes() : 0u;
        SurfacePaintHostMemoryScope scope(retained < TaskBytes ? TaskBytes - retained : 0u);
        bool controls = false;
        try {
            surface_paint_host_memory().acquire(ControlBytes, SurfacePaintHostMemoryKind::Scratch);
            controls = true;
            uint32_t since_check = 0;
            auto last_check = Clock::now();
            const auto force_check = [&] {
                const auto began = Clock::now(); ++outer_checks;
                progress(this); PageRegionSource::check(source.get()); page_host_memory_checkpoint();
                const auto stats = surface_paint_host_memory().stats();
                cpu_sparse::PageSource::admit_host_budget(
                    surface_paint_select_host_memory_budget(surface_paint_query_host_memory(), stats.used_bytes), stats);
                since_check = 0; last_check = Clock::now();
                outer_check_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(last_check - began).count());
            };
            const auto check = [&] {
                progress(this);
                if (++since_check >= 256u || Clock::now() - last_check >= std::chrono::milliseconds(10)) force_check();
            };
            force_check();
            if (!analysis && threshold > 0.f) {
                GapSource pages(*source, neighbors, check_cancelled, this,
                    PaintProfiling::enabled() ? &costs : nullptr, neighbor_calls, neighbor_ns,
                    began + std::chrono::seconds(30));
                const auto start = Clock::now();
                const auto capture = [&] {
                    analysis_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
                    page_reads = pages.page.page_reads(); granular = pages.page.granular_stats();
                    memo_hits = pages.page.children_memo_hits(); memo_entries = pages.page.children_memo_entries();
                };
                cpu_sparse::GapOptions options; options.progress = &gap_stats;
                options.area_transform = area_transform;
                force_check(); // PageSource and the frozen request must start on the same cohort.
                const auto analysis_check = [&] {
                    check_cancelled(this);
                };
                // Geometry checkpoints retain per-step cancellation and force the
                // source guards every 256 steps; data reads keep PageSource's
                // 256-operation/10 ms checks and the same absolute deadline.
                // Do not repeat those guards in a second callback for every geometry frame.
                try {
                    auto candidate = cpu_sparse::analyze_gaps(pages, *source->geometry, analysis_check, options);
                    force_check(); analysis = std::move(candidate);
                } catch (...) { capture(); throw; }
                capture(); built = true;
            }
            // Each published payload retains its global charge. Subsequent
            // phases subtract those retained bytes from the same joint quota.
            host_peak = scope.peak_bytes + retained;
            retained = analysis ? analysis->accounted_bytes() : 0u;
            if (retained >= TaskBytes) throw SurfacePaintHostMemoryScopeExceeded();
            scope.limit_bytes = TaskBytes - retained;
            scope.peak_bytes = scope.used_bytes;
            force_check();
            const auto start = Clock::now();
            if (analysis)
                region = cpu_sparse::make_gap_region(*analysis, threshold, source->baseline.revision, check);
            else {
                // Areas are nonnegative. A zero threshold has an exact empty
                // answer without a model scan or a new historical paint value.
                auto empty = std::make_shared<cpu_sparse::gap_detail::Region>();
                empty->charge.acquire(sizeof(cpu_sparse::gap_detail::Region) + 256u + 32u);
                empty->base_revision = source->baseline.revision;
                empty->charge.publish(); region = std::move(empty);
            }
            host_peak = std::max(host_peak, scope.peak_bytes + retained);
            const uint64_t region_bytes = sizeof(cpu_sparse::gap_detail::Region) + 256u + 32u +
                uint64_t(region->cells.capacity()) * sizeof(GpuPaintRegionCell);
            if (region_bytes > TaskBytes - retained) throw SurfacePaintHostMemoryScopeExceeded();
            retained += region_bytes;
            scope.limit_bytes = TaskBytes - retained;
            scope.peak_bytes = scope.used_bytes;
            force_check();
            preview = std::make_shared<PreviewRows>();
            const size_t count = region->cells.size();
            if (!gpu_paint_gap_preview_fits(count, UINT64_MAX))
                throw std::runtime_error("Gap preview table capacity");
            preview->charge.acquire(sizeof(PreviewRows) + 256u + uint64_t(count) * sizeof(GpuPaintGapPreviewRow) + 32u);
            preview->rows.reserve(count);
            if (preview->rows.capacity() > count) throw std::runtime_error("Gap preview allocation capacity");
            if (count != 0) {
                GapSource pages(*source, neighbors, check_cancelled, this, nullptr,
                    neighbor_calls, neighbor_ns, began + std::chrono::seconds(30));
                for (const auto& cell : region->cells) {
                    check();
                    GpuPaintRegionInterval interval;
                    if (!gpu_paint_region_key_interval(cell.key, interval))
                        throw std::runtime_error("Gap preview logical interval");
                    const cpu_sparse::Key key{cell.key.facet_id, uint32_t(cell.key.child_path),
                                              uint32_t(cell.key.child_path >> 32), cell.key.level};
                    const auto trail = cpu_sparse::detail::trail(pages, key);
                    preview->rows.push_back({cell.key.facet_id, interval.lo, interval.hi, cell.target,
                                             trail.bits[0], trail.bits[1], trail.bits[2], cell.key.level});
                }
                page_reads += pages.page.page_reads();
            }
            force_check();
            host_peak = std::max(host_peak, scope.peak_bytes + retained);
            preview->charge.publish();
            plan_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            complete = true;
        } catch (const std::exception& failure) { copy_error(error, failure.what()); }
        catch (...) { copy_error(error, "Gap worker failure"); }
        host_peak = std::max(host_peak, scope.peak_bytes + retained);
        if (!complete) { preview.reset(); region.reset(); }
        if (controls) surface_paint_host_memory().release(ControlBytes, SurfacePaintHostMemoryKind::Scratch);
        if (!scope.valid || scope.used_bytes != 0u || host_peak > TaskBytes) {
            complete = false; copy_error(error, "Gap joint Host ownership/cap");
        }
        scope.close();
    }
};

// Upload only changes these bindings. The renderer borrows the resulting
// texture separately and restores its own unit around every body draw.
struct UploadBindings {
    GLint active = 0, texture = 0, storage = 0;
    UploadBindings()
    {
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &storage);
        glActiveTexture(GL_TEXTURE0 + PreviewUnit);
        glGetIntegerv(GL_TEXTURE_BINDING_BUFFER, &texture);
    }
    ~UploadBindings()
    {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, GLuint(storage));
        glActiveTexture(GL_TEXTURE0 + PreviewUnit);
        glBindTexture(GL_TEXTURE_BUFFER, GLuint(texture));
        glActiveTexture(GLenum(active));
    }
};
} // namespace

struct PageGapSession::Impl {
    GapObservation observed;
    GpuPaintMeshResources* resource = nullptr; // Owner tears this session down first.
    std::shared_ptr<PageRegionSource> source;
    Neighbors neighbors;
    Matrix3d area_transform = Matrix3d::Identity();
    std::shared_ptr<cpu_sparse::GapAnalysis> analysis;
    std::shared_ptr<GapWork> work, plan;
    std::future<void> future;
    GLuint buffer = 0, texture = 0;
    GLsync retirement = nullptr;
    bool retiring = false;
    Clock::time_point retirement_started{};

    void detach() noexcept
    {
        if (resource) {
            const bool changed = resource->gap_preview_active || resource->gap_preview_count;
            resource->gap_preview_active = false;
            resource->gap_preview_rejected = false;
            resource->gap_preview_count = 0;
            resource->gap_preview_texture = resource->gap_preview_buffer = 0;
            if (changed) {
                resource->hover_frame_cache_valid = false;
                resource->hover_frame_cache_adoption_receipt = {};
                resource->clear_color_certificate();
            }
        }
        if ((buffer || texture) && !retiring) {
            retirement = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            if (retirement) glFlush();
            else glFinish();
            retiring = true; retirement_started = Clock::now();
        }
    }
    bool collect(bool wait = false)
    {
        if (!retiring) return true;
        if (retirement) {
            const auto value = glClientWaitSync(retirement, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
            if (value == GL_WAIT_FAILED) throw std::runtime_error("Gap preview retirement failed");
            if (value == GL_TIMEOUT_EXPIRED) {
                if (!wait) {
                    if (Clock::now() - retirement_started >= std::chrono::seconds(30))
                        throw std::runtime_error("Gap preview retirement deadline");
                    return false;
                }
                glFinish();
            }
            glDeleteSync(retirement); retirement = nullptr;
        }
        if (texture) glDeleteTextures(1, &texture);
        if (buffer) glDeleteBuffers(1, &buffer);
        texture = buffer = 0; retiring = false;
        return true;
    }
    void cancel_work() noexcept
    {
        if (work) work->cancelled.store(true, std::memory_order_relaxed);
    }
    void join() noexcept
    {
        if (future.valid()) try { future.get(); } catch (...) {}
        work.reset();
    }
    void reject(const char* error) noexcept
    {
        cancel_work(); detach(); plan.reset();
        observed.status = HoverStatus::Rejected;
        observed.candidate_cells = observed.preview_bytes = 0;
        copy_error(observed.error, error);
    }
    bool matches(const GpuPaintMeshResources& resources,
        const std::shared_ptr<const TriangleMesh>& geometry,
        const std::shared_ptr<const SurfacePaintFacetTopology>& topology,
        const Neighbors& links, const Matrix3d& linear) const
    { return source && neighbors == links && area_transform == linear && source->matches(resources, geometry, topology); }

    void start()
    {
        if (future.valid()) return;
        auto candidate = std::make_shared<GapWork>();
        candidate->source = source; candidate->neighbors = neighbors;
        candidate->area_transform = area_transform;
        candidate->analysis = analysis; candidate->threshold = observed.threshold;
        candidate->request = observed.request;
        if (candidate->threshold > 0.f) {
            if (analysis) ++observed.analysis_reuses;
            else ++observed.analysis_builds;
        }
        work = candidate;
        future = std::async(std::launch::async, [candidate] { candidate->run(); });
    }
    void poll()
    {
        if (!future.valid() || future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        future.get();
        auto result = std::move(work);
        if (result->analysis_ms > 0.) PaintProfiling::log_info([&](auto& log) {
            const auto& g = result->gap_stats; const auto& c = result->costs; const auto& p = result->granular;
            log << "phase=gpu_paint_page_gap_costs result=" << (result->complete ? "complete" : "incomplete")
                << " request=" << result->request << " source_commit_revision=" << result->source->baseline.revision.commit_revision
                << " threshold=" << result->threshold << " analysis_ms=" << result->analysis_ms << " roots=" << g.scanned_roots
                << " leaves=" << g.leaves << " enumerated_nodes=" << g.enumerated_nodes
                << " enumeration_batches=" << g.enumeration_batches << " enumeration_reloads=" << g.enumeration_reloads
                << " component_leaves=" << g.component_leaves << " contact_queries=" << g.contact_queries
                << " contact_frames=" << g.contact_frames << " contact_seek_steps=" << g.contact_seek_steps
                << " contact_stops=" << g.contact_stops
                << " skipped_uniform_roots=" << g.skipped_uniform_roots << " token_resets=" << g.token_resets
                << " token_groups_peak=" << g.token_groups_peak << " small_components=" << g.small_components
                << " excluded_prefixes=" << g.excluded_prefixes << " page_reads=" << result->page_reads
                << " memo_hits=" << result->memo_hits << " memo_entries=" << result->memo_entries
                << " span_hits=" << p.span_hits << " span_misses=" << p.span_misses << " span_evictions=" << p.span_evictions
                << " canonical_requests=" << p.canonical_requests << " fallback_requests=" << p.fallback_requests
                << " encoding_ns=" << p.encoding_ns << " lookup_ns=" << p.lookup_ns
                << " root_calls=" << c.root_calls << " root_ns=" << c.root_ns
                << " node_calls=" << c.node_calls << " node_ns=" << c.node_ns
                << " page_calls=" << c.page_calls << " page_ns=" << c.page_ns
                << " check_calls=" << c.check_calls << " check_ns=" << c.check_ns
                << " authority_calls=" << c.authority_calls << " authority_ns=" << c.authority_ns
                << " memory_calls=" << c.memory_calls << " memory_ns=" << c.memory_ns
                << " neighbor_calls=" << result->neighbor_calls << " neighbor_ns=" << result->neighbor_ns
                << " outer_checks=" << result->outer_checks << " outer_check_ns=" << result->outer_check_ns
                << " host_peak_bytes=" << result->host_peak << " cost_timings=" << c.timing
                << " nested_costs=1 unique_visit_diagnostics=0";
        });
        if (result->cancelled.load(std::memory_order_relaxed)) return;
        observed.host_peak_bytes = result->host_peak;
        if (result->analysis_ms > 0.) {
            observed.analysis_ms = result->analysis_ms; observed.page_reads = result->page_reads;
            observed.scanned_roots = result->gap_stats.scanned_roots;
            observed.small_components = result->gap_stats.small_components;
        }
        observed.source_commit_revision = result->source->baseline.revision.commit_revision;
        if (!result->complete) throw std::runtime_error(result->error.data());
        PageRegionSource::check(result->source.get());
        analysis = result->analysis;
        if (result->built) {
            observed.analysis_ms = result->analysis_ms;
            observed.page_reads = result->page_reads;
        }
        if (analysis) {
            observed.scanned_roots = analysis->stats.scanned_roots;
            observed.small_components = analysis->stats.small_components;
        }
        if (result->threshold != observed.threshold) { result.reset(); start(); return; }
        plan = std::move(result);
        observed.plan_ms = plan->plan_ms;
        observed.candidate_cells = plan->region->cells.size();
        observed.source_commit_revision = source->baseline.revision.commit_revision;
        observed.status = HoverStatus::Pending; // Renderer acknowledgement is separate.
    }
    void upload()
    {
        if (!plan || !resource || !collect()) return;
        const uint64_t bytes = plan->preview->rows.size() * sizeof(GpuPaintGapPreviewRow);
        if (bytes == 0u) { observed.status = HoverStatus::Ready; return; }
        UploadBindings bindings;
        GLint units = 0, texels = 0;
        glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
        glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &texels);
        if (units <= GLint(PreviewUnit) || texels < 0 || !gpu_paint_gap_preview_fits(plan->preview->rows.size(), uint64_t(texels)))
            throw std::runtime_error("Gap preview texture capability");
        uint64_t retained = 0, peak = 0;
        const auto residency = resource->paged_store_residency;
        if (!residency || bytes > kGpuPaintGapPreviewMaxBytes ||
            !admit_current_contour(*resource, bytes, residency->staged_budget_bytes(), retained, peak))
            throw std::runtime_error("Gap preview residency budget");
        glGenBuffers(1, &buffer);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
        glBufferData(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(bytes), plan->preview->rows.data(), GL_STATIC_DRAW);
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_BUFFER, texture);
        glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32UI, buffer);
        if (!buffer || !texture || glGetError() != GL_NO_ERROR) throw std::runtime_error("Gap preview upload failed");
        resource->gap_preview_buffer = buffer;
        resource->gap_preview_texture = texture;
        resource->gap_preview_count = uint32_t(plan->preview->rows.size());
        resource->gap_preview_generation = observed.request;
        resource->gap_preview_rejected = false;
        resource->gap_preview_active = true;
        resource->hover_frame_cache_valid = false;
                resource->hover_frame_cache_adoption_receipt = {};
                resource->clear_color_certificate();
        observed.preview_bytes = bytes;
    }
};

PageGapSession::PageGapSession() : m_impl(std::make_unique<Impl>()) {}
PageGapSession::~PageGapSession() { release(); }

void PageGapSession::update(GpuPaintMeshResources* resources,
    const std::shared_ptr<const TriangleMesh>& geometry,
    const std::shared_ptr<const SurfacePaintFacetTopology>& topology,
    const Neighbors& neighbors, const Transform3d& transform, float threshold, bool eligible)
{
    auto& state = *m_impl;
    try {
        if (state.resource != resources) { state.detach(); state.resource = resources; }
        if (state.work && state.work->cancelled.load(std::memory_order_relaxed) && state.future.valid() &&
            state.future.wait_for(std::chrono::seconds(0)) == std::future_status::ready) state.join();
        if (!eligible) { deactivate(); (void)state.collect(); return; }
        if (!transform.linear().allFinite())
            throw std::runtime_error("Gap nonfinite area transform");
        if (!std::isfinite(threshold) || threshold < 0.f || threshold > 5.f)
            throw std::runtime_error("Gap threshold outside 0..5");
        if (!resources || !geometry || !topology || !neighbors || !PageFillSession::supported(resources) ||
            resources->page_authority_residency_pending || !resources->paged_store_residency ||
            resources->paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending) {
            state.cancel_work(); state.detach(); state.plan.reset();
            state.observed.status = HoverStatus::Pending;
            return;
        }
        if (!state.matches(*resources, geometry, topology, neighbors, transform.linear())) {
            state.cancel_work(); state.detach(); state.plan.reset();
            if (state.future.valid() && state.future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                state.observed.status = HoverStatus::Pending; return;
            }
            state.join(); state.analysis.reset();
            state.source = PageRegionSource::capture(*resources, geometry, topology);
            state.neighbors = neighbors;
            state.area_transform = transform.linear();
            state.observed.scanned_roots = state.observed.small_components = 0;
            state.observed.status = HoverStatus::Inactive;
        }
        if (state.observed.threshold != threshold || state.observed.status == HoverStatus::Inactive) {
            state.detach(); state.plan.reset();
            state.observed.threshold = threshold; ++state.observed.request;
            state.observed.status = HoverStatus::Pending; state.observed.error = {};
            state.observed.candidate_cells = state.observed.preview_bytes = 0;
        }
        if (state.observed.status == HoverStatus::Rejected) return;
        if (resources->gap_preview_rejected && resources->gap_preview_generation == state.observed.request)
            throw std::runtime_error("Gap renderer cannot qualify the current Page preview");
        (void)state.collect(); // Also progress retirement while a new threshold is still analysing.
        state.poll();
        if (!state.plan && !state.future.valid()) state.start();
        if (state.plan && (!state.texture || state.retiring)) state.upload();
        if (state.plan && state.texture && !state.retiring &&
            resources->gap_preview_last_drawn_generation == state.observed.request)
            state.observed.status = HoverStatus::Ready;
        if (state.plan && state.observed.status == HoverStatus::Ready && state.observed.error[0] == '\0') {
            // One receipt per completed generation, not one log per frame.
            if (!state.plan->receipt_logged) {
                state.plan->receipt_logged = true;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_gap result=ready request=" << state.observed.request
                        << " threshold=" << threshold << " roots=" << state.observed.scanned_roots
                        << " components=" << state.observed.small_components << " cells=" << state.observed.candidate_cells
                        << " analysis_builds=" << state.observed.analysis_builds << " reuses=" << state.observed.analysis_reuses
                        << " analysis_ms=" << state.observed.analysis_ms << " plan_ms=" << state.observed.plan_ms
                        << " page_reads=" << state.observed.page_reads << " host_peak_bytes=" << state.observed.host_peak_bytes
                        << " selector_materialized=0 authority_mutated=0";
                });
            }
        }
    } catch (const std::exception& failure) {
        state.reject(failure.what());
        PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_page_gap result=rejected reason=" << failure.what() << " authority_retained=1"; });
    }
}

FillStatus PageGapSession::resolve_gap(const std::shared_ptr<GpuPaintQueuedStroke>& stroke,
    const GpuPaintMeshResources& resources, const std::shared_ptr<const TriangleMesh>& geometry,
    const std::shared_ptr<const SurfacePaintFacetTopology>& topology, const Neighbors& neighbors,
    std::shared_ptr<GpuPaintRegionEdit>& output)
{
    auto& state = *m_impl;
    try {
        if (resources.page_authority_residency_pending || !resources.paged_store_residency ||
            resources.paged_store_residency->status() != GpuPaintPagedStoreResidencyStatus::Ready)
            throw std::runtime_error("Gap Page source is transitioning");
        if (!stroke || !stroke->sealed || stroke->operation != GpuPaintOperationKind::GapFill ||
            !state.plan || !state.matches(resources, geometry, topology, neighbors, stroke->transform.linear()) ||
            state.plan->threshold != stroke->gap_area || !state.plan->complete)
            throw std::runtime_error("Gap frozen preview plan is not current");
        PageRegionSource::check(state.source.get());
        if (!state.plan->region || state.plan->region->base_revision != state.source->baseline.revision)
            throw std::runtime_error("Gap frozen region revision mismatch");
        output = state.plan->region;
        state.detach();
        PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_page_gap_commit result=ready queue_id=" << stroke->id
            << " request=" << state.observed.request << " cells=" << output->cells.size()
            << " threshold=" << stroke->gap_area << " source_commit=" << output->base_revision.commit_revision
            << " preview_plan_reused=1 selector_materialized=0"; });
        return FillStatus::Ready;
    } catch (const std::exception& failure) {
        state.reject(failure.what());
        return FillStatus::Rejected;
    }
}

bool PageGapSession::pending() const noexcept
{ return m_impl->observed.status == HoverStatus::Pending || m_impl->retiring; }

bool PageGapSession::ready(float threshold) const noexcept
{
    const auto& state = *m_impl;
    try {
        return state.plan && state.resource && state.observed.status == HoverStatus::Ready &&
            state.observed.threshold == threshold && !state.retiring && !state.resource->gap_preview_rejected &&
            !state.resource->page_authority_residency_pending && state.resource->paged_store_residency &&
            state.resource->paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Ready && state.source && state.matches(*state.resource, state.source->geometry, state.source->topology, state.neighbors, state.area_transform);
    } catch (...) { return false; }
}

GapObservation PageGapSession::observation() const
{
    auto value = m_impl->observed;
    if (m_impl->resource) {
        value.preview_draws = m_impl->resource->gap_preview_draws;
        value.preview_generation = m_impl->resource->gap_preview_last_drawn_generation;
    }
    return value;
}

void PageGapSession::deactivate() noexcept
{
    auto& state = *m_impl;
    state.cancel_work(); state.detach();
    state.observed.status = HoverStatus::Inactive;
}

ContourRetirement PageGapSession::poll_retirement() noexcept
{
    try { return m_impl->collect() ? ContourRetirement::Ready : ContourRetirement::Pending; }
    catch (const std::exception& failure) {
        m_impl->reject(failure.what()); return ContourRetirement::Rejected;
    }
}

void PageGapSession::release() noexcept
{
    auto& state = *m_impl;
    state.cancel_work(); state.join(); state.detach();
    try { state.collect(true); } catch (...) {
        glFinish();
        if (state.retirement) glDeleteSync(state.retirement);
        if (state.texture) glDeleteTextures(1, &state.texture);
        if (state.buffer) glDeleteBuffers(1, &state.buffer);
        state.retirement = nullptr; state.texture = state.buffer = 0; state.retiring = false;
    }
    state.plan.reset(); state.analysis.reset(); state.source.reset(); state.neighbors.reset();
    state.resource = nullptr; state.observed.status = HoverStatus::Inactive;
}

} // namespace Slic3r::GUI::PageFill
