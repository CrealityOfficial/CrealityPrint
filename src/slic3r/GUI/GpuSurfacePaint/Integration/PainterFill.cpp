// GPU connected regions integrated with the existing exact CPU selector handoff.
// Region labels are a derived preview cache, never Store/Undo/commit authority.
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "../Policy/MemoryBudget.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include <algorithm>
#include <cmath>
#include <climits>
#include <iomanip>
#include <limits>

namespace Slic3r::GUI {
namespace {
template<class T> uint64_t fill_vector_bytes(const std::vector<T>& values) noexcept
{
    const uint64_t count = values.capacity();
    return count > std::numeric_limits<uint64_t>::max() / sizeof(T) ?
        std::numeric_limits<uint64_t>::max() : count * sizeof(T);
}

uint64_t fill_graph_bytes(const TriangleSelector::FillRegionGraph& graph) noexcept
{
    uint64_t bytes = fill_vector_bytes(graph.facets);
    bytes = gpu_paint_memory_add(bytes, fill_vector_bytes(graph.offsets));
    bytes = gpu_paint_memory_add(bytes, fill_vector_bytes(graph.neighbors));
    bytes = gpu_paint_memory_add(bytes, fill_vector_bytes(graph.states));
    bytes = gpu_paint_memory_add(bytes, fill_vector_bytes(graph.neighbor_states));
    return gpu_paint_memory_add(bytes, fill_vector_bytes(graph.areas));
}
} // namespace

void TriangleSelectorGUI::set_gap_fill_transform(const Transform3d& transform)
{
    if (m_gap_area_transform == transform.linear()) return;
    m_gap_area_transform = transform.linear();
    // Derived patch areas were clamped while classifying. They must be rebuilt
    // from their triangles, not scaled after that early exclusion.
    request_update_render_data(true);
}

double TriangleSelectorGUI::gap_fill_triangle_area(int facet) const
{
    const auto& triangle = m_triangles[facet];
    return surface_paint_triangle_area(
        m_vertices[triangle.verts_idxs[0]].v.cast<double>(),
        m_vertices[triangle.verts_idxs[1]].v.cast<double>(),
        m_vertices[triangle.verts_idxs[2]].v.cast<double>(), m_gap_area_transform);
}

TriangleSelectorGUI::~TriangleSelectorGUI()
{
    // Selectors, like their shader/VBO members, are retired on the GUI GL thread.
    release_gpu_fill_resources();
}

uint64_t TriangleSelectorGUI::gpu_fill_host_bytes() const noexcept
{
    uint64_t bytes = fill_graph_bytes(m_gpu_fill_graph);
    bytes = gpu_paint_memory_add(bytes, fill_vector_bytes(m_gpu_fill_labels));
    bytes = gpu_paint_memory_add(bytes, fill_vector_bytes(m_gpu_fill_heads));
    bytes = gpu_paint_memory_add(bytes, fill_vector_bytes(m_gpu_fill_next));
    bytes = gpu_paint_memory_add(bytes, fill_vector_bytes(m_gpu_fill_contour_stamps));
    bytes = gpu_paint_memory_add(bytes, m_gpu_fill_contour_cache.owned_bytes());
    bytes = gpu_paint_memory_add(bytes, fill_vector_bytes(m_gpu_fill_contour_scratch));
    bytes = gpu_paint_memory_add(bytes, gpu_fill_contour_preparation_bytes());
    bytes = gpu_paint_memory_add(bytes, m_gpu_fill_compute.pending_host_bytes());
    return gpu_paint_memory_add(bytes, gpu_fill_preparation_bytes());
}

void TriangleSelectorGUI::release_gpu_fill_resources() noexcept
{
    cancel_gpu_fill_preparation();
    cancel_gpu_fill_exact_snapshot();
    // Retain observations of cancelled workers through disable/re-enable.
    // Destruction drops these handles; each worker still owns its source mesh.
    m_gpu_fill_compute.release_gpu_resources();
    cancel_gpu_fill_contour_preparation();
    m_gpu_fill_contour_cache.clear();
    std::vector<Vec2i32>().swap(m_gpu_fill_contour_scratch);
    m_gpu_fill_graph = {};
    std::vector<uint32_t>().swap(m_gpu_fill_labels);
    std::vector<uint32_t>().swap(m_gpu_fill_heads);
    std::vector<uint32_t>().swap(m_gpu_fill_next);
    std::vector<uint8_t>().swap(m_gpu_fill_contour_stamps);
    m_gpu_fill_contour_generation = 0;
    m_gpu_fill_attempt_revision = 0;
    m_gpu_fill_attempt_topology_revision = 0;
    m_gpu_fill_topology_revision = 0;
    m_gpu_fill_selection_revision = 0;
    m_gpu_fill_selected_component = UINT32_MAX;
    m_gpu_fill_angle = 0.f;
    m_gpu_fill_topology_angle = 0.f;
    m_gpu_fill_gap = false;
    m_gpu_fill_topology_gap = false;
    m_gpu_fill_ready = false;
}

bool TriangleSelectorGUI::ensure_gpu_fill_components(float angle, bool gap_analysis)
{
    // Exact edits retain the synchronous API. Cancel optional hover work before
    // touching shared GPU scratch; a running worker keeps its private snapshot.
    cancel_gpu_fill_preparation();
    cancel_gpu_fill_exact_snapshot();
    cancel_gpu_fill_contour_preparation();
    if (gpu_fill_preparation_bytes() != 0u) return false;
    m_gpu_fill_retired_preparation.reset();
    if (source_geometry_deferred() || !m_gpu_fill_enabled || m_triangles.empty() || !std::isfinite(angle))
        return false;
    if (!m_gpu_fill_compute.available()) {
        release_gpu_fill_resources();
        return false;
    }
    const uint64_t revision = fill_region_revision();
    const uint64_t topology_revision = fill_region_topology_revision();
    if (m_gpu_fill_attempt_revision == revision &&
        m_gpu_fill_attempt_topology_revision == topology_revision &&
        m_gpu_fill_angle == angle && m_gpu_fill_gap == gap_analysis)
        return m_gpu_fill_ready;
    // Failed admission belongs to the attempted key, independently of whether
    // any valid graph remains. Do not retry it on every mouse move.
    m_gpu_fill_attempt_revision = revision;
    m_gpu_fill_attempt_topology_revision = topology_revision;
    m_gpu_fill_angle = angle;
    m_gpu_fill_gap = gap_analysis;
    m_gpu_fill_ready = false;
    m_gpu_fill_selected_component = UINT32_MAX;
    m_gpu_fill_selection_revision = 0;
    std::vector<uint32_t>().swap(m_gpu_fill_labels);
    std::vector<uint32_t>().swap(m_gpu_fill_heads);
    std::vector<uint32_t>().swap(m_gpu_fill_next);
    bool topology_hit = m_gpu_fill_topology_revision == topology_revision &&
        m_gpu_fill_topology_angle == angle && m_gpu_fill_topology_gap == gap_analysis &&
        m_gpu_fill_graph.topology_revision == topology_revision &&
        m_gpu_fill_graph.validated_symmetric && m_gpu_fill_graph.topology_owner &&
        !m_gpu_fill_graph.facets.empty() &&
        m_gpu_fill_graph.offsets.size() == m_gpu_fill_graph.facets.size() + 1u &&
        m_gpu_fill_graph.states.size() == m_gpu_fill_graph.facets.size();
    const uint64_t started = PaintProfiling::timestamp_us();
    if (!topology_hit) {
        m_gpu_fill_compute.release_gpu_resources();
        m_gpu_fill_graph = {};
        m_gpu_fill_topology_revision = 0;
        m_gpu_fill_topology_angle = 0.f;
        m_gpu_fill_topology_gap = false;
    }
    GpuPaintFillComponentsReport report;
    cancel_gpu_fill_contour_preparation();
    m_gpu_fill_contour_cache.clear();
    std::vector<Vec2i32>().swap(m_gpu_fill_contour_scratch);
    const uint64_t stamp_retained_bytes = fill_vector_bytes(m_gpu_fill_contour_stamps);
    const uint64_t retained_bytes = gpu_fill_host_bytes();
    const uint64_t gpu_retained_bytes = m_gpu_fill_compute.retained_gpu_bytes();
    // CPU ownership must not be credited back as VRAM. Sample once and apply
    // the existing budget policy to each domain's actual retained allocations.
    const auto telemetry = gpu_paint_query_memory_budget(0).telemetry;
    const uint64_t host_limit = std::min<uint64_t>(uint64_t(1) << 30,
        gpu_paint_select_memory_budget(telemetry, retained_bytes).host_limit_bytes);
    const uint64_t gpu_limit = std::min<uint64_t>(uint64_t(1) << 30,
        gpu_paint_select_memory_budget(telemetry, gpu_retained_bytes).gpu_limit_bytes);
    uint64_t state_refresh_us = 0, component_index_us = 0;
    size_t graph_leaf_nodes = topology_hit ? m_gpu_fill_graph.facets.size() : 0u;
    const auto discard_cache = [&] {
        m_gpu_fill_compute.release_gpu_resources();
        report.retained_gpu_bytes = 0;
        m_gpu_fill_graph = {};
        m_gpu_fill_topology_revision = 0;
        m_gpu_fill_topology_angle = 0.f;
        m_gpu_fill_topology_gap = false;
        std::vector<uint8_t>().swap(m_gpu_fill_contour_stamps);
        m_gpu_fill_contour_generation = 0;
        // Retain the failed attempt identity; reset/disable clears it above.
    };
    auto log = [&] {
        PaintProfiling::log_info([&](auto& out) {
            out << "phase=gpu_paint_fill_components"
                << " tool=" << (gap_analysis ? "gap_fill" : "bucket_fill")
                << " result=" << (m_gpu_fill_ready ? "ready" : "cpu_fallback")
                << " reason=" << report.reason
                << " selector_revision=" << revision
                << " topology_revision=" << topology_revision
                << " topology_hit=" << int(topology_hit)
                << " retained_bytes=" << retained_bytes
                << " retained_gpu_bytes_before=" << gpu_retained_bytes
                << " source_facets=" << m_orig_size_indices
                << " leaf_nodes=" << graph_leaf_nodes
                << " rounds=" << report.rounds
                << " gpu_bytes=" << report.gpu_bytes
                << " topology_gpu_reused=" << int(report.topology_gpu_reused)
                << " uploaded_bytes=" << report.uploaded_bytes
                << " retained_gpu_bytes=" << report.retained_gpu_bytes
                << " state_refresh_us=" << state_refresh_us
                << " component_index_us=" << component_index_us
                << " cpu_validation_us=" << report.cpu_validation_us
                << " ssbo_upload_us=" << report.ssbo_upload_us
                << " dispatch_us=" << report.dispatch_us
                << " status_readback_us=" << report.status_readback_us
                << " label_readback_us=" << report.label_readback_us
                << " label_validation_us=" << report.label_validation_us
                << " byte_budget=" << gpu_limit
                << " host_byte_budget=" << host_limit
                << " total_us=" << PaintProfiling::timestamp_us() - started
                << " authority_mutated=0";
        });
    };
    try {
        ensure_state_materialized();
        if (topology_hit) {
            const uint64_t refresh_started = PaintProfiling::timestamp_us();
            const bool refreshed = refresh_fill_region_graph_states(m_gpu_fill_graph);
            state_refresh_us = PaintProfiling::timestamp_us() - refresh_started;
            if (!refreshed) {
                topology_hit = false;
                discard_cache();
                report.reason = "topology_refresh_failed";
                log();
                return false;
            }
        }
        FillRegionGraph graph;
        const FillRegionGraph* graph_ptr = nullptr;
        if (topology_hit) {
            graph_ptr = &m_gpu_fill_graph;
            report.reason = "topology_cache_hit";
        } else {
            if (stamp_retained_bytes > host_limit ||
                !build_fill_region_graph(angle, gap_analysis,
                    host_limit - stamp_retained_bytes, graph, true)) {
                report.reason = "graph_budget_or_unsupported_topology";
                discard_cache();
                log();
                return false;
            }
            graph_ptr = &graph;
            graph_leaf_nodes = graph.facets.size();
        }
        const uint64_t graph_host_bytes = fill_graph_bytes(*graph_ptr);
        const uint64_t node_count = graph_ptr->facets.size();
        const uint64_t derived_host_bytes = node_count >
            std::numeric_limits<uint64_t>::max() / (3u * sizeof(uint32_t)) ?
            std::numeric_limits<uint64_t>::max() : node_count * 3u * sizeof(uint32_t);
        const uint64_t stamp_peak_bytes = gpu_paint_memory_add(stamp_retained_bytes,
            !gap_analysis && m_gpu_fill_contour_stamps.size() != size_t(m_orig_size_indices) ?
                uint64_t(m_orig_size_indices) : 0u);
        const uint64_t after_graph = gpu_paint_memory_add(graph_host_bytes, stamp_peak_bytes);
        if (after_graph > host_limit || derived_host_bytes > host_limit - after_graph) {
            report.reason = "host_cache_budget";
            discard_cache();
            log();
            return false;
        }
        std::vector<uint32_t> labels;
        if (!m_gpu_fill_compute.compute(*graph_ptr, gpu_limit, labels, report)) {
            discard_cache();
            log();
            return false;
        }
        const uint64_t index_started = PaintProfiling::timestamp_us();
        std::vector<uint32_t> heads(labels.size(), UINT32_MAX), next(labels.size());
        for (size_t i = labels.size(); i-- > 0;) {
            next[i] = heads[labels[i]];
            heads[labels[i]] = uint32_t(i);
        }
        component_index_us = PaintProfiling::timestamp_us() - index_started;
        if (!topology_hit) {
            m_gpu_fill_graph = std::move(graph);
            m_gpu_fill_topology_revision = topology_revision;
            m_gpu_fill_topology_angle = angle;
            m_gpu_fill_topology_gap = gap_analysis;
        }
        m_gpu_fill_labels = std::move(labels);
        m_gpu_fill_heads = std::move(heads);
        m_gpu_fill_next = std::move(next);
        m_gpu_fill_ready = true;
    } catch (const std::bad_alloc&) {
        report.reason = "host_allocation";
        discard_cache();
    }
    log();
    return m_gpu_fill_ready;
}

void TriangleSelectorGUI::bucket_fill_select_triangles(const Vec3f& hit, int facet,
    const ClippingPlane& clip, float angle, bool propagate, bool force)
{
    update_bucket_fill_selection(hit, facet, clip, angle, propagate, force);
}

bool TriangleSelectorGUI::gpu_fill_selection_matches_cache() const
{
    return !source_geometry_deferred() && m_gpu_fill_enabled && m_gpu_fill_ready && !m_gpu_fill_gap &&
        m_gpu_fill_graph.revision == fill_region_revision() &&
        m_gpu_fill_graph.topology_revision == fill_region_topology_revision() &&
        m_gpu_fill_selection_revision == seed_fill_selection_revision() &&
        m_gpu_fill_selected_component < m_gpu_fill_heads.size();
}

bool TriangleSelectorGUI::update_bucket_fill_selection(const Vec3f& hit, int facet,
    const ClippingPlane& clip, float angle, bool propagate, bool force, bool async_hover)
{
    if (source_geometry_deferred()) return false;
    ensure_state_materialized();
    const uint64_t started = PaintProfiling::timestamp_us();
    const int leaf = select_unsplit_triangle(hit, facet);
    if (leaf < 0) return false;
    const bool legacy_unchanged = !force && !clip.is_active() &&
        m_triangles[leaf].is_selected_by_seed_fill();
    if (!propagate || clip.is_active()) {
        cancel_gpu_fill_preparation();
        cancel_gpu_fill_contour_preparation();
        m_gpu_fill_contour_cache.clear();
        m_gpu_fill_selection_revision = 0;
        TriangleSelector::bucket_fill_select_triangles(hit, facet, clip, angle, propagate, force);
        return !legacy_unchanged;
    }
    const auto status = async_hover ? prepare_gpu_fill_preview(angle) :
        (ensure_gpu_fill_components(angle, false) ? GpuPaintFillStepStatus::Complete : GpuPaintFillStepStatus::Failed);
    if (status == GpuPaintFillStepStatus::Pending) return false;
    if (status == GpuPaintFillStepStatus::Failed) {
        cancel_gpu_fill_contour_preparation();
        m_gpu_fill_contour_cache.clear();
        m_gpu_fill_selection_revision = 0;
        TriangleSelector::bucket_fill_select_triangles(hit, facet, clip, angle, propagate, force);
        return !legacy_unchanged;
    }
    const auto& facets = m_gpu_fill_graph.facets;
    const auto it = std::lower_bound(facets.begin(), facets.end(), leaf);
    if (it == facets.end() || *it != leaf) {
        cancel_gpu_fill_contour_preparation();
        m_gpu_fill_contour_cache.clear();
        m_gpu_fill_selection_revision = 0;
        TriangleSelector::bucket_fill_select_triangles(hit, facet, clip, angle, propagate, force);
        return !legacy_unchanged;
    }
    const uint32_t component = m_gpu_fill_labels[size_t(it - facets.begin())];
    const bool previous_selection_exact = gpu_fill_selection_matches_cache();
    if (!force && previous_selection_exact && component == m_gpu_fill_selected_component) {
        PaintProfiling::log_info([&](auto& out) {
            out << "phase=gpu_paint_fill_selection result=reused"
                << " selector_revision=" << fill_region_revision()
                << " component=" << component << " selection_changed=0"
                << " contour_rebuild=0 total_us=" << PaintProfiling::timestamp_us() - started;
        });
        return false;
    }
    // Only a version-qualified GPU selection proves that no other CPU tool has
    // selected leaves outside this component. All other cases use the old clear.
    if (previous_selection_exact) {
        for (uint32_t node = m_gpu_fill_heads[m_gpu_fill_selected_component]; node != UINT32_MAX;
             node = m_gpu_fill_next[node])
            m_triangles[facets[node]].unselect_by_seed_fill();
        notify_seed_fill_selection_changed();
    } else if (m_gpu_fill_selected_component == UINT32_MAX &&
        m_gpu_fill_selection_revision == seed_fill_selection_revision() &&
        m_gpu_fill_graph.revision == fill_region_revision() &&
        m_gpu_fill_graph.topology_revision == fill_region_topology_revision()) {
        // An asynchronous preparation publishes a version-qualified empty set
        // after clearing flags. No CPU tool has touched it since.
        notify_seed_fill_selection_changed();
    } else {
        seed_fill_unselect_all_triangles();
    }
    uint32_t selected = 0;
    for (uint32_t node = m_gpu_fill_heads[component]; node != UINT32_MAX;
         node = m_gpu_fill_next[node]) {
        m_triangles[facets[node]].select_by_seed_fill();
        ++selected;
    }
    m_gpu_fill_selected_component = component;
    m_gpu_fill_selection_revision = seed_fill_selection_revision();
    PaintProfiling::log_info([&](auto& out) {
        out << "phase=gpu_paint_fill_selection result=ready"
            << " selector_revision=" << fill_region_revision()
            << " component=" << component << " selected_leaves=" << selected
            << " selection_changed=1 clear_previous_component=" << int(previous_selection_exact)
            << " total_us=" << PaintProfiling::timestamp_us() - started
            << " components_reused=1 authority_mutated=0";
    });
    return true;
}

const std::vector<Vec2i32>& TriangleSelectorGUI::get_fill_preview_contour() const
{
    static const std::vector<Vec2i32> empty;
    if (has_deferred_state() || source_geometry_deferred() || m_gpu_fill_preview_pending) {
        cancel_gpu_fill_contour_preparation();
        m_gpu_fill_contour_cache.clear();
        std::vector<Vec2i32>().swap(m_gpu_fill_contour_scratch);
        return empty;
    }
    const auto fallback = [&]() -> const std::vector<Vec2i32>& {
        cancel_gpu_fill_contour_preparation();
        m_gpu_fill_contour_cache.clear();
        m_gpu_fill_contour_scratch = get_seed_fill_contour();
        return m_gpu_fill_contour_scratch;
    };
    if (!gpu_fill_selection_matches_cache() || !m_gpu_fill_graph.validated_symmetric ||
        !m_gpu_fill_graph.topology_owner)
        return fallback();
    const uint64_t started = PaintProfiling::timestamp_us();
    std::vector<Vec2i32>().swap(m_gpu_fill_contour_scratch);
    const GpuPaintFillContourCache::Key key{m_gpu_fill_graph.topology_owner,
        m_gpu_fill_graph.revision, m_gpu_fill_selected_component};
    discard_stale_gpu_fill_contour_preparation(key);
    const uint64_t owned_bytes = gpu_fill_host_bytes();
    const uint64_t host_limit = std::min<uint64_t>(uint64_t(1) << 30,
        gpu_paint_query_memory_budget(owned_bytes).host_limit_bytes);
    const uint64_t non_cache_bytes = owned_bytes - m_gpu_fill_contour_cache.owned_bytes();
    m_gpu_fill_contour_cache.set_limits(4u, non_cache_bytes < host_limit ?
        std::min<uint64_t>(GpuPaintFillContourCache::default_byte_budget, host_limit - non_cache_bytes) : 0u);
    if (const auto* cached = m_gpu_fill_contour_cache.find(key)) {
        cancel_gpu_fill_contour_preparation();
        PaintProfiling::log_info([&](auto& out) {
            out << "phase=gpu_paint_fill_contour result=ready cache_hit=1"
                << " selector_revision=" << key.content_revision << " component=" << key.component
                << " selected_roots=" << cached->selected_roots
                << " source_facets=" << m_orig_size_indices << " contour_edges=" << cached->edges.size()
                << " cache_entries=" << m_gpu_fill_contour_cache.entry_count()
                << " cache_bytes=" << m_gpu_fill_contour_cache.owned_bytes()
                << " total_us=" << PaintProfiling::timestamp_us() - started;
        });
        return cached->edges;
    }
    return advance_gpu_fill_contour(key, host_limit);
}

bool TriangleSelectorGUI::build_gpu_region_edit(GpuPaintOperationKind kind,
    const Vec3f& hit, int facet, uint32_t target, float angle, float area_limit,
    GpuPaintRegionEdit& out, const std::vector<GpuPaintStrokeBrushSample>* seeds, bool* deferred,
    const ClippingPlane& clipping)
{
    if (deferred) *deferred = false;
    if (source_geometry_deferred() || !surface_paint_state_code_is_valid(target)) return false;
    try {
        // Native Triangle queries a borrowed exact source and must never
        // materialize a deferred selector as an implicit CPU edit fallback.
        if (kind != GpuPaintOperationKind::Triangle) ensure_state_materialized();
        GpuPaintRegionEdit result;
        const size_t limit = std::min<uint64_t>(kGpuPaintPersistentHierarchyWorkingMaxRoots,
            gpu_paint_query_memory_budget(0).budget_bytes / (2u * sizeof(GpuPaintRegionCell)));
        const auto add = [&](const SurfacePaintCellKey& key, uint32_t state) {
            if (result.cells.size() >= limit) return false;
            result.cells.push_back({key, state}); return true;
        };
        if (kind == GpuPaintOperationKind::Triangle) {
            const uint64_t started = PaintProfiling::timestamp_us();
            const uint64_t budget = std::min<uint64_t>(uint64_t(1) << 30,
                gpu_paint_query_memory_budget(0).host_limit_bytes);
            const uint64_t previous_bytes = fill_vector_bytes(out.cells);
            const size_t count = seeds ? seeds->size() : 1u;
            if (count == 0u || previous_bytes > budget ||
                count > (budget - previous_bytes) / sizeof(GpuPaintRegionCell)) return false;
            result.cells.reserve(count);
            if (fill_vector_bytes(result.cells) > budget - previous_bytes) return false;
            for (size_t i = 0u; i < count; ++i) {
                const FillRegionSeed seed = seeds ? FillRegionSeed{(*seeds)[i].p0, (*seeds)[i].facet_hint} : FillRegionSeed{hit, facet};
                SurfacePaintCellKey key;
                EnforcerBlockerType state;
                const char* failure_stage = "none";
                if (!query_surface_paint_cell_at_hit(seed, key, state, failure_stage)) {
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_triangle_region_cells result=rejected reason=invalid_seed"
                            << " failed_seed_index=" << i << " failed_seed_source_facet=" << seed.source_facet
                            << " seed_failure_stage=" << failure_stage << " authority_mutated=0";
                    });
                    return false;
                }
                if (uint32_t(state) != target) result.cells.push_back({key, target});
            }
            std::sort(result.cells.begin(), result.cells.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
            result.cells.erase(std::unique(result.cells.begin(), result.cells.end(),
                [](const auto& a, const auto& b) { return a.key == b.key; }), result.cells.end());
            if (result.cells.size() > limit) return false;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_triangle_region_cells result=ready seeds=" << count
                    << " cells=" << result.cells.size() << " selector_revision=" << fill_region_revision()
                    << " workspace_bytes=" << previous_bytes + fill_vector_bytes(result.cells)
                    << " host_byte_budget=" << budget << " total_us=" << PaintProfiling::timestamp_us() - started
                    << " source=read_only_point_cell_query full_tree_scan=0 neighbor_scan=0 authority_mutated=0";
            });
        } else if (kind == GpuPaintOperationKind::Fill) {
            // Hover is optional. Its failed graph/snapshot admission cannot
            // decide whether an exact Page edit is supported. Retire those
            // caches before resolving only the frozen input's connected set.
            if (!m_gpu_fill_enabled) return false;
            release_gpu_fill_resources();
            if (gpu_fill_preparation_bytes() != 0u) {
                if (deferred) *deferred = true;
                return false;
            }
            const uint64_t started = PaintProfiling::timestamp_us();
            const uint64_t budget = std::min<uint64_t>(uint64_t(1) << 30,
                gpu_paint_query_memory_budget(0).host_limit_bytes);
            const uint64_t previous_output_bytes = fill_vector_bytes(out.cells);
            const uint64_t seed_count = seeds ? seeds->size() : 1u;
            if (previous_output_bytes > budget ||
                seed_count > (budget - previous_output_bytes) / sizeof(FillRegionSeed)) return false;
            std::vector<FillRegionSeed> frozen;
            if (seeds) {
                frozen.reserve(seeds->size());
                for (const auto& seed : *seeds) frozen.push_back({seed.p0, seed.facet_hint});
            } else frozen.push_back({hit, facet});
            const uint64_t seed_bytes = uint64_t(frozen.capacity()) * sizeof(FillRegionSeed);
            std::vector<SurfacePaintCellKey> keys;
            FillRegionCellsReport report;
            const size_t cell_limit = std::min<uint64_t>(limit,
                budget / (2u * (sizeof(SurfacePaintCellKey) + sizeof(GpuPaintRegionCell))));
            const uint64_t retained_bytes = gpu_paint_memory_add(seed_bytes, previous_output_bytes);
            bool ready = retained_bytes <= budget && build_fill_region_cells(frozen, target, angle,
                budget - retained_bytes, cell_limit, keys, report, clipping);
            if (ready) {
                uint64_t output_peak = gpu_paint_memory_add(retained_bytes,
                    uint64_t(keys.capacity()) * sizeof(SurfacePaintCellKey) +
                    uint64_t(keys.size()) * sizeof(GpuPaintRegionCell));
                if (output_peak > budget) {
                    ready = false; report.reason = "region_output_budget";
                } else {
                    result.cells.reserve(keys.size());
                    output_peak = gpu_paint_memory_add(retained_bytes,
                        gpu_paint_memory_add(fill_vector_bytes(keys), fill_vector_bytes(result.cells)));
                    if (output_peak > budget) {
                        ready = false; report.reason = "region_output_capacity_budget";
                    } else {
                        for (const auto& key : keys) result.cells.push_back({key, target});
                    }
                    report.peak_workspace_bytes = std::max(report.peak_workspace_bytes,
                        output_peak - retained_bytes);
                }
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_fill_region_cells result=" << (ready ? "ready" : "rejected")
                    << " reason=" << report.reason << " selector_revision=" << fill_region_revision()
                    << " topology_revision=" << fill_region_topology_revision()
                    << " seeds=" << frozen.size() << " selected_leaves=" << report.selected_leaves
                    << " cells=" << result.cells.size()
                    << " clipped_neighbor_rejections=" << report.clipped_neighbor_rejections
                    << " neighbor_bytes=" << report.neighbor_bytes
                    << " bitmap_bytes=" << report.bitmap_bytes << " frontier_peak_bytes=" << report.frontier_peak_bytes
                    << " workspace_peak_bytes=" << gpu_paint_memory_add(retained_bytes, report.peak_workspace_bytes)
                    << " required_workspace_bytes=" << gpu_paint_memory_add(retained_bytes, report.required_workspace_bytes)
                    << " previous_output_bytes=" << previous_output_bytes
                    << " seed_leaf_bytes=" << report.seed_leaf_bytes
                    << " seed_resolver=source_parameter_domain"
                    << " failed_seed_index=" << (report.failed_seed_index == UINT64_MAX ? int64_t(-1) : int64_t(report.failed_seed_index))
                    << " failed_seed_source_facet=" << report.failed_seed_source_facet
                    << " seed_failure_stage=" << report.seed_failure_stage
                    << " validation_us=" << report.validation_us << " seed_resolution_us=" << report.seed_resolution_us
                    << " neighbor_build_us=" << report.neighbor_build_us
                    << " selection_us=" << report.selection_us << " compaction_us=" << report.compaction_us
                    << " host_byte_budget=" << budget << " total_us=" << PaintProfiling::timestamp_us() - started
                    << " source=read_only_connected_selection authority_mutated=0"
                    << " clipping_active=" << clipping.is_active()
                    << std::setprecision(std::numeric_limits<float>::max_digits10)
                    << " clipping_nx=" << clipping.normal.x() << " clipping_ny=" << clipping.normal.y()
                    << " clipping_nz=" << clipping.normal.z() << " clipping_offset=" << clipping.offset;
                if (report.failed_seed_index < frozen.size()) {
                    const auto& failed = frozen[size_t(report.failed_seed_index)];
                    log << std::setprecision(std::numeric_limits<float>::max_digits10)
                        << " failed_seed_hit_x=" << failed.hit.x()
                        << " failed_seed_hit_y=" << failed.hit.y()
                        << " failed_seed_hit_z=" << failed.hit.z();
                }
            });
            if (!ready) return false;
        } else if (kind == GpuPaintOperationKind::ClearAll) {
            for (int root = 0; root < m_orig_size_indices; ++root) {
                SourceFacetStateSummary state;
                if (!query_source_facet_state_summary(root, state)) return false;
                if ((state.mixed || state.state != 0u) &&
                    !add(surface_paint_root_cell_key(uint32_t(root)), 0u)) return false;
            }
        } else {
            const bool gaps = kind == GpuPaintOperationKind::GapFill;
            if ((kind != GpuPaintOperationKind::Fill && !gaps) ||
                (gaps && (!std::isfinite(area_limit) || area_limit < 0.f || area_limit > TriangleSelectorPatch::GapAreaMax)) ||
                !ensure_gpu_fill_components(gaps ? -1.f : angle, gaps)) return false;
            const uint64_t budget = std::min<uint64_t>(uint64_t(1) << 30,
                gpu_paint_query_memory_budget(0).budget_bytes);
            std::vector<SurfacePaintCellKey> keys;
            if (!fill_region_cell_keys(m_gpu_fill_graph, budget, keys)) return false;
            {
                for (size_t component = 0; component < m_gpu_fill_heads.size(); ++component) {
                    if (m_gpu_fill_heads[component] == UINT32_MAX) continue;
                    double area = 0.; uint32_t neighbor = UINT32_MAX;
                    for (uint32_t node = m_gpu_fill_heads[component]; node != UINT32_MAX; node = m_gpu_fill_next[node]) {
                        if (area < TriangleSelectorPatch::GapAreaMax) area += gap_fill_triangle_area(m_gpu_fill_graph.facets[node]);
                        if (!std::isfinite(area)) return false;
                        neighbor = std::min(neighbor, m_gpu_fill_graph.neighbor_states[node]);
                    }
                    if (float(area) >= area_limit || neighbor == UINT32_MAX) continue;
                    for (uint32_t node = m_gpu_fill_heads[component]; node != UINT32_MAX; node = m_gpu_fill_next[node])
                        if (!add(keys[node], neighbor)) return false;
                }
            }
        }
        if (result.cells.size() > kGpuPaintPersistentHierarchyWorkingMaxRoots) return false;
        out = std::move(result);
        return true;
    } catch (const std::bad_alloc&) { return false; }
}

void TriangleSelectorPatch::apply_gap_fill_cpu(float area_limit)
{
    // Use on the private compatibility candidate. Classification and selection
    // are the existing CPU routines; do not allocate or upload any VBO.
    const bool enabled = m_gpu_fill_enabled;
    const float saved_area = gap_area;
    struct Restore {
        bool& enabled; bool old_enabled; float old_area;
        ~Restore() { enabled = old_enabled; TriangleSelectorPatch::gap_area = old_area; }
    } restore{m_gpu_fill_enabled, enabled, saved_area};
    m_gpu_fill_enabled = false; gap_area = area_limit;
    update_triangles_per_patch(); update_selector_triangles();
}

bool TriangleSelectorPatch::update_triangles_per_patch_gpu()
{
    if (source_geometry_deferred()) return false;
    ensure_state_materialized();
    if (!ensure_gpu_fill_components(-1.f, true)) return false;
    const auto& graph = m_gpu_fill_graph;
    try {
        std::vector<TrianglePatch> patches;
        for (size_t component = 0; component < m_gpu_fill_heads.size(); ++component) {
            if (m_gpu_fill_heads[component] == UINT32_MAX) continue;
            TrianglePatch patch;
            double area = 0.;
            uint32_t neighbor = UINT32_MAX;
            for (uint32_t node = m_gpu_fill_heads[component]; node != UINT32_MAX;
                 node = m_gpu_fill_next[node]) {
                const int facet = graph.facets[node];
                const Triangle& tr = m_triangles[facet];
                patch.type = tr.get_state();
                patch.facet_indices.push_back(facet);
                if (area < GapAreaMax) area += gap_fill_triangle_area(facet);
                if (!std::isfinite(area)) return false;
                neighbor = std::min(neighbor, graph.neighbor_states[node]);
            }
            patch.area = float(area);
            // The existing preview/apply both choose *neighbor_types.begin(),
            // i.e. minimum material id, not the largest neighboring patch.
            if (neighbor != UINT32_MAX)
                patch.neighbor_types.insert(EnforcerBlockerType(neighbor));
            patches.push_back(std::move(patch));
        }
        m_triangle_patches = std::move(patches);
        PaintProfiling::log_info([&](auto& out) {
            out << "phase=gpu_paint_gap_regions result=ready"
                << " selector_revision=" << fill_region_revision()
                << " regions=" << m_triangle_patches.size()
                << " leaf_nodes=" << graph.facets.size()
                << " authority_mutated=0";
        });
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}
} // namespace Slic3r::GUI
