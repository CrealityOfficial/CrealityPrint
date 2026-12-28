// Exact hover contours are prepared in short slices on the GUI owner thread.
// Keeping traversal here avoids copying the entire mutable selector and never
// exposes live selector/GUI/GL state to a worker. Partial edges stay private.
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include <algorithm>
#include <climits>

namespace Slic3r::GUI {

struct TriangleSelectorGUI::FillContourPreparation {
    GpuPaintFillContourCache::Key key;
    uint64_t topology_revision = 0u, selection_revision = 0u;
    uint64_t started_us = 0u, active_us = 0u, max_gui_step_us = 0u;
    uint64_t selected_roots = 0u, visited_nodes = 0u, steps = 0u;
    uint32_t next_node = UINT32_MAX;
    uint8_t generation = 0u;
    bool failed = false;
    std::vector<Vec2i32> edges;
};

void TriangleSelectorGUI::cancel_gpu_fill_contour_preparation() const noexcept
{
    m_gpu_fill_contour_preparation.reset();
    m_gpu_fill_contour_pending = false;
    m_gpu_fill_contour_failed = false;
}

void TriangleSelectorGUI::discard_stale_gpu_fill_contour_preparation(
    const GpuPaintFillContourCache::Key& key) const noexcept
{
    if (m_gpu_fill_contour_preparation &&
        (m_gpu_fill_contour_preparation->key.topology_owner != key.topology_owner ||
         m_gpu_fill_contour_preparation->key.content_revision != key.content_revision ||
         m_gpu_fill_contour_preparation->key.component != key.component ||
         m_gpu_fill_contour_preparation->topology_revision != fill_region_topology_revision() ||
         m_gpu_fill_contour_preparation->selection_revision != seed_fill_selection_revision()))
        cancel_gpu_fill_contour_preparation();
}

uint64_t TriangleSelectorGUI::gpu_fill_contour_preparation_bytes() const noexcept
{
    return m_gpu_fill_contour_preparation ?
        uint64_t(m_gpu_fill_contour_preparation->edges.capacity()) * sizeof(Vec2i32) : 0u;
}

void TriangleSelectorGUI::request_gpu_fill_contour_frame() const
{
    if (auto* plater = wxGetApp().plater())
        if (auto* canvas = plater->get_current_canvas3D()) {
            canvas->set_as_dirty();
            canvas->request_extra_frame();
        }
}

const std::vector<Vec2i32>& TriangleSelectorGUI::advance_gpu_fill_contour(
    const GpuPaintFillContourCache::Key& key, uint64_t host_limit) const
{
    static const std::vector<Vec2i32> empty;
    const uint64_t step_started = PaintProfiling::timestamp_us();
    const uint64_t topology = fill_region_topology_revision();
    const uint64_t selection = seed_fill_selection_revision();
    discard_stale_gpu_fill_contour_preparation(key);
    m_gpu_fill_contour_pending = false;
    const char* failure_reason = "host_budget";
    try {
        if (!m_gpu_fill_contour_preparation) {
            auto job = std::make_shared<FillContourPreparation>();
            job->key = key;
            job->topology_revision = topology;
            job->selection_revision = selection;
            job->started_us = step_started;
            job->next_node = m_gpu_fill_heads[key.component];
            m_gpu_fill_contour_preparation = std::move(job);
            if (m_gpu_fill_contour_stamps.size() != size_t(m_orig_size_indices)) {
                const uint64_t retained = gpu_fill_host_bytes();
                if (retained > host_limit || uint64_t(m_orig_size_indices) > host_limit - retained)
                    m_gpu_fill_contour_preparation->failed = true;
                else {
                    std::vector<uint8_t> stamps(size_t(m_orig_size_indices), 0u);
                    m_gpu_fill_contour_stamps.swap(stamps);
                    m_gpu_fill_contour_generation = 0u;
                }
            }
            if (!m_gpu_fill_contour_preparation->failed) {
                if (m_gpu_fill_contour_generation == UINT8_MAX) {
                    std::fill(m_gpu_fill_contour_stamps.begin(), m_gpu_fill_contour_stamps.end(), 0u);
                    m_gpu_fill_contour_generation = 0u;
                }
                m_gpu_fill_contour_preparation->generation = ++m_gpu_fill_contour_generation;
            }
        }
        auto& job = *m_gpu_fill_contour_preparation;
        if (job.failed && m_gpu_fill_contour_failed) return empty;
        if (gpu_fill_host_bytes() > host_limit) job.failed = true;
        const auto slice = job.failed ? GpuPaintFillContourSliceResult{} :
            gpu_paint_fill_contour_slice(job.next_node, [&](uint32_t node) {
                if (node >= m_gpu_fill_graph.facets.size() || node >= m_gpu_fill_next.size() ||
                    ++job.visited_nodes > m_gpu_fill_graph.facets.size()) {
                    failure_reason = "invalid_component_chain";
                    job.failed = true;
                    return uint32_t(UINT32_MAX);
                }
                const int facet = m_gpu_fill_graph.facets[node];
                if (facet < 0 || size_t(facet) >= m_triangles.size()) {
                    failure_reason = "invalid_component_facet";
                    job.failed = true;
                    return uint32_t(UINT32_MAX);
                }
                const int root = m_triangles[facet].source_triangle;
                if (root < 0 || root >= m_orig_size_indices) {
                    failure_reason = "invalid_component_root";
                    job.failed = true;
                    return uint32_t(UINT32_MAX);
                }
                uint8_t& stamp = m_gpu_fill_contour_stamps[size_t(root)];
                if (stamp != job.generation) {
                    stamp = job.generation;
                    ++job.selected_roots;
                    const size_t old_capacity = job.edges.capacity();
                    get_seed_fill_contour_for_facet(root, job.edges);
                    // Charge partial edge capacities as retained host memory.
                    // A single root's recursive append is atomic; reject its
                    // result on pressure instead of synchronously replaying it.
                    if (job.edges.capacity() != old_capacity && gpu_fill_host_bytes() > host_limit) {
                        job.failed = true;
                        return uint32_t(UINT32_MAX);
                    }
                }
                return m_gpu_fill_next[node];
            }, [] { return PaintProfiling::timestamp_us(); });
        const uint64_t step_us = PaintProfiling::timestamp_us() - step_started;
        job.active_us += step_us;
        job.max_gui_step_us = std::max(job.max_gui_step_us, step_us);
        ++job.steps;
        if (job.failed) {
            std::vector<Vec2i32>().swap(job.edges);
            m_gpu_fill_contour_failed = true;
            PaintProfiling::log_info([&](auto& out) {
                out << "phase=gpu_paint_fill_contour result=failed sliced=1 reason=" << failure_reason
                    << " selector_revision=" << key.content_revision << " component=" << key.component
                    << " visited_nodes=" << job.visited_nodes << " selected_roots=" << job.selected_roots
                    << " slices=" << job.steps << " gui_active_us=" << job.active_us
                    << " max_gui_step_us=" << job.max_gui_step_us
                    << " total_us=" << PaintProfiling::timestamp_us() - job.started_us;
            });
            return empty;
        }
        if (!slice.complete) {
            m_gpu_fill_contour_pending = true;
            if (job.steps == 1u || (job.steps & 31u) == 0u)
                PaintProfiling::log_info([&](auto& out) {
                    out << "phase=gpu_paint_fill_contour_prepare result=pending sliced=1"
                        << " selector_revision=" << key.content_revision << " component=" << key.component
                        << " visited_nodes=" << job.visited_nodes << " selected_roots=" << job.selected_roots
                        << " contour_edges=" << job.edges.size() << " slices=" << job.steps
                        << " gui_active_us=" << job.active_us << " max_gui_step_us=" << job.max_gui_step_us
                        << " total_us=" << PaintProfiling::timestamp_us() - job.started_us;
                });
            request_gpu_fill_contour_frame();
            return empty;
        }
        const uint64_t owned = gpu_fill_host_bytes();
        const uint64_t edge_bytes = gpu_fill_contour_preparation_bytes();
        const uint64_t non_cache = owned - m_gpu_fill_contour_cache.owned_bytes() - edge_bytes;
        m_gpu_fill_contour_cache.set_limits(GpuPaintFillContourCache::max_entries,
            non_cache < host_limit ? std::min<uint64_t>(GpuPaintFillContourCache::default_byte_budget,
                host_limit - non_cache) : 0u);
        const auto* cached = m_gpu_fill_contour_cache.store(key, job.edges, job.selected_roots);
        const size_t edge_count = cached ? cached->edges.size() : job.edges.size();
        PaintProfiling::log_info([&](auto& out) {
            out << "phase=gpu_paint_fill_contour result=ready cache_hit=0 sliced=1"
                << " selector_revision=" << key.content_revision << " component=" << key.component
                << " selected_roots=" << job.selected_roots << " source_facets=" << m_orig_size_indices
                << " contour_edges=" << edge_count << " visited_nodes=" << job.visited_nodes
                << " cached=" << int(cached != nullptr) << " slices=" << job.steps
                << " gui_active_us=" << job.active_us << " max_gui_step_us=" << job.max_gui_step_us
                << " cache_entries=" << m_gpu_fill_contour_cache.entry_count()
                << " cache_bytes=" << m_gpu_fill_contour_cache.owned_bytes()
                << " total_us=" << PaintProfiling::timestamp_us() - job.started_us;
        });
        if (!cached) m_gpu_fill_contour_scratch = std::move(job.edges);
        m_gpu_fill_contour_preparation.reset();
        m_gpu_fill_contour_failed = false;
        request_gpu_fill_contour_frame();
        return cached ? cached->edges : m_gpu_fill_contour_scratch;
    } catch (const std::bad_alloc&) {
        if (m_gpu_fill_contour_preparation) {
            m_gpu_fill_contour_preparation->failed = true;
            std::vector<Vec2i32>().swap(m_gpu_fill_contour_preparation->edges);
        }
        m_gpu_fill_contour_pending = false;
        m_gpu_fill_contour_failed = true;
        PaintProfiling::log_info([&](auto& out) {
            out << "phase=gpu_paint_fill_contour result=failed sliced=1 reason=host_allocation"
                << " selector_revision=" << key.content_revision << " component=" << key.component;
        });
        return empty;
    }
}
} // namespace Slic3r::GUI
