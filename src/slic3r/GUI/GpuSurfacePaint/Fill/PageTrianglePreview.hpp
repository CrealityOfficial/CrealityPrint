#pragma once
#include "PageRegionSource.hpp"
#include "CpuPageSeed.hpp"
#include "CpuSparsePageSource.hpp"
#include "SeedBarycentrics.hpp"
#include "../Integration/StrokeQueue.hpp"
#include "../Rendering/PendingTrianglePreview.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include <atomic>
#include <chrono>
#include <future>

namespace Slic3r::GUI::PageFill {

// Read-only feedback for an unsealed Triangle stroke. The transaction still
// resolves and publishes the entire stroke once, after release. Each worker
// owns at most 64 frozen samples; it never reads the growing capture vector.
class PageTrianglePreview {
    using Clock = std::chrono::steady_clock;
    struct Batch {
        std::shared_ptr<PageRegionSource> source;
        struct Sample {int facet_hint;Vec3f p0;cpu_sparse::PageHit leaf;};
        SurfacePaintHostVector<Sample> samples;
        // Existing record, reachable entry and retained key use 152 bytes.
        static_assert(152u+sizeof(Sample)<=kGpuPaintPendingSampleTexels*sizeof(std::array<float,4>));
        std::atomic<bool> cancelled{false};
        bool complete = false;
        std::array<char, 512> error{};
        double elapsed_ms = 0;

        static void progress(void* pointer)
        {
            if (static_cast<Batch*>(pointer)->cancelled.load(std::memory_order_relaxed))
                throw std::runtime_error("Triangle preview cancelled");
        }
        void run() noexcept
        {
            const auto began = Clock::now();
            SurfacePaintHostMemoryScope scope(cpu_sparse::PageSource::host_limit_bytes);
            try {
                progress(this);
                PageRegionSource::check(source.get());
                cpu_sparse::PageSource page(*source->owner, *source->topology, progress, this,
                    nullptr, 32u, 256u, true, 1u, false, began + std::chrono::seconds(2));
                for (size_t i = 0; i < samples.size(); ++i) {
                    auto& sample = samples[i];
                    if (sample.facet_hint < 0 || size_t(sample.facet_hint) >= source->geometry->its.indices.size())
                        throw std::runtime_error("Triangle preview seed facet unavailable");
                    const auto& face = source->geometry->its.indices[size_t(sample.facet_hint)];
                    const auto& a = source->geometry->its.vertices[face[0]];
                    const auto& b = source->geometry->its.vertices[face[1]];
                    const auto& c = source->geometry->its.vertices[face[2]];
                    std::array<float, 2> uv{};
                    if (!seed_barycentrics({a.x(), a.y(), a.z()}, {b.x(), b.y(), b.z()},
                            {c.x(), c.y(), c.z()}, {sample.p0.x(), sample.p0.y(), sample.p0.z()}, uv))
                        throw std::runtime_error("Triangle preview degenerate/nonfinite seed");
                    sample.leaf = cpu_sparse::page_hit(page, uint32_t(sample.facet_hint),
                        {1.f - uv[0] - uv[1], uv[0], uv[1]});
                }
                progress(this);
                PageRegionSource::check(source.get());
                complete = true;
            } catch (const std::exception& failure) {
                const char* message = failure.what();
                size_t i = 0;
                for (; i + 1 < error.size() && message[i]; ++i) error[i] = message[i];
            } catch (...) {
                error[0] = '?';
            }
            elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - began).count();
        }
    };

    std::weak_ptr<GpuPaintQueuedStroke> m_input;
    std::shared_ptr<PageRegionSource> m_source;
    std::shared_ptr<Batch> m_batch;
    std::future<void> m_future;
    std::vector<cpu_sparse::Key> m_leaves; // Sorted unique keys; display records stay append-only.
    size_t m_consumed = 0;
    bool m_failed = false;

    static void clear_display(const GpuPaintMeshResources& resources)
    {
        resources.pending_input_words.clear();
        resources.pending_reachable_entries.clear();
        resources.pending_reachable_record_indices.clear();
        resources.pending_reachable_uploaded_count = 0;
        resources.pending_reachable_sample_count = 0;
        resources.pending_reachable_owner_id = 0;
        resources.pending_reachable_complete = false;
        resources.pending_input_covers_working = false;
        resources.pending_draw_ranges_complete = false;
        resources.pending_draw_first.clear(); resources.pending_draw_count.clear();
        resources.pending_group_local_corners.clear();
        ++resources.pending_input_revision;
    }

public:
    ~PageTrianglePreview()
    {
        if (m_batch) m_batch->cancelled.store(true, std::memory_order_relaxed);
        if (m_future.valid()) m_future.wait();
    }

    // Poll cancellation on the GL thread. Only destruction may join a worker;
    // tool changes, Undo and new strokes never wait for cold archive IO here.
    bool cancel()
    {
        if (m_batch) m_batch->cancelled.store(true, std::memory_order_relaxed);
        if (m_future.valid()) {
            if (m_future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return true;
            m_future.get();
        }
        m_batch.reset(); m_source.reset(); m_input.reset();
        m_leaves.clear(); m_consumed = 0; m_failed = false;
        return false;
    }

    // Returns whether another render should poll/continue this bounded prefix.
    bool update(const std::shared_ptr<GpuPaintQueuedStroke>& stroke,
        const GpuPaintMeshResources& resources,
        const std::shared_ptr<const TriangleMesh>& geometry,
        const std::shared_ptr<const SurfacePaintFacetTopology>& topology, size_t budget)
    {
        if (m_input.lock() != stroke) {
            clear_display(resources);
            if (cancel()) return true;
            m_input = stroke;
        }
        if (m_failed) return false;
        try {
            if (!m_source) {
                // First entry (especially Fuzzy Triangle) may have accepted
                // input while the default Page baseline is still publishing.
                // An unfinished prerequisite is not a permanent preview error.
                if (resources.page_authority_residency_pending) {
                    if (resources.page_authority_residency_pending->status() == GpuPaintPagedStoreResidencyStatus::Rejected)
                        throw std::runtime_error("Triangle preview Page preparation rejected");
                    return true;
                }
                if (!resources.paged_store_residency || !geometry || !topology ||
                    resources.paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending)
                    return true;
                if (resources.paged_store_residency->status() != GpuPaintPagedStoreResidencyStatus::Ready)
                    throw std::runtime_error("Triangle preview Page source rejected");
                m_source = PageRegionSource::capture(resources, geometry, topology);
            }
            if (!m_source->matches(resources, geometry, topology))
                throw std::runtime_error("Triangle preview source changed");
            const size_t limit = budget / (kGpuPaintPendingSampleTexels * sizeof(std::array<float, 4>));
            if (stroke->samples.size() > limit || m_consumed > stroke->samples.size())
                throw std::runtime_error("Triangle preview input budget/prefix invalid");
            if (m_future.valid()) {
                if (m_future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return true;
                m_future.get();
                if (!m_batch->complete) throw std::runtime_error(m_batch->error.data());
                page_host_memory_checkpoint();
                // These three arrays use at most 152 bytes/accepted sample,
                // within the queue's existing 256-byte preview reservation.
                // Reserve the accepted capacity, never the configured ceiling.
                const size_t capacity = std::min(limit, stroke->samples.capacity());
                resources.pending_input_words.reserve(capacity * kGpuPaintPendingRecordTexels);
                resources.pending_reachable_entries.reserve(capacity);
                m_leaves.reserve(capacity);
                for (size_t i = 0; i < m_batch->samples.size(); ++i) {
                    const auto& leaf = m_batch->samples[i].leaf;
                    const auto& key = leaf.key;
                    const auto place = std::lower_bound(m_leaves.begin(), m_leaves.end(), key);
                    if (place != m_leaves.end() && *place == key) continue;
                    m_leaves.insert(place, key);
                    const auto record = gpu_paint_pending_triangle(key, leaf.trail.bits, stroke->target);
                    const auto index = uint32_t(resources.pending_input_words.size() / kGpuPaintPendingRecordTexels);
                    resources.pending_input_words.insert(resources.pending_input_words.end(), record.begin(), record.end());
                    resources.pending_reachable_entries.push_back({key[0], index});
                }
                m_consumed += m_batch->samples.size();
                resources.pending_reachable_owner_id = stroke->id;
                resources.pending_reachable_sample_count = m_consumed;
                resources.pending_reachable_complete = !resources.pending_reachable_entries.empty();
                resources.pending_input_covers_working = m_consumed == stroke->samples.size();
                ++resources.pending_input_revision;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_triangle_preview result=ready queue_id=" << stroke->id
                        << " sealed=" << stroke->sealed << " samples=" << m_consumed
                        << " leaves=" << m_leaves.size() << " batch_ms=" << m_batch->elapsed_ms
                        << " selector_materialized=0 authority_mutated=0";
                });
                m_batch.reset();
            }
            resources.pending_input_covers_working = m_consumed == stroke->samples.size();
            if (m_consumed == stroke->samples.size()) return false;
            auto batch = surface_paint_host_shared<Batch>();
            batch->source = m_source;
            const size_t count=std::min(size_t(64),stroke->samples.size()-m_consumed);
            batch->samples.reserve(count);
            for(size_t i=0;i<count;++i) {
                const auto& sample=stroke->samples[m_consumed+i];
                batch->samples.push_back({sample.facet_hint,sample.p0,{}});
            }
            m_batch = batch;
            m_future = std::async(std::launch::async, [batch] { batch->run(); });
            return true;
        } catch (const std::exception& failure) {
            if (m_batch) m_batch->cancelled.store(true, std::memory_order_relaxed);
            // Optional feedback cannot change authority, discard accepted input
            // or turn a stale/coarse preview into a successful paint commit.
            clear_display(resources);
            m_failed = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_triangle_preview result=unavailable queue_id=" << stroke->id
                    << " samples=" << m_consumed << " reason=\"" << failure.what() << "\"";
            });
            return false;
        }
    }
};

} // namespace Slic3r::GUI::PageFill
