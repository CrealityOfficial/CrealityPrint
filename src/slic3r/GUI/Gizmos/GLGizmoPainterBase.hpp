#ifndef slic3r_GLGizmoPainterBase_hpp_
#define slic3r_GLGizmoPainterBase_hpp_

#include "slic3r/GUI/GpuSurfacePaint/Integration/QueueFailure.hpp"
#include "GLGizmoBase.hpp"

#include "slic3r/GUI/GLModel.hpp"

#include "libslic3r/ObjectID.hpp"
#include "libslic3r/SurfacePaint/PaintBVH.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintArea.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintBackgroundWork.hpp"
#include "libslic3r/Model.hpp"

#include <cereal/types/vector.hpp>
#include <glad/gl.h>
#include <wx/timer.h>

// BEGIN GPU Paint integration: dependencies and declarations.
#include "slic3r/GUI/GpuSurfacePaint/Policy/PathConfig.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/Acceleration.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Operations/FillComponents.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/StrokePipeline.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/StrokeQueue.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/SingleStrokeInputPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/BrushInputPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/ProgressSchedule.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/FinalizationPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/PainterDeferredAction.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/ProgressWakeup.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityCommitDiagnostics.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/GizmoBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/ApplicationHistoryRetention.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/FillContourCache.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/PageFillSession.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/PageGapSession.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>


namespace Slic3r { class FacetsAnnotation; }
namespace Test { struct GpuPaintReadOnlyAccess; }

namespace Slic3r::GUI {

using Slic3r::FacetsAnnotation;

enum class SLAGizmoEventType : unsigned char;
class ClippingPlane;
struct Camera;
class GLGizmoMmuSegmentation;
class Selection;
class GpuPaintAuthorityEntryImport;
class GpuPaintAuthorityProjectRegistry;
struct GpuPaintPreparedPageCompatibility;
struct GpuPaintAuthorityCompatibilityReceipt;

#define Vec2i Vec2i32

enum class PainterGizmoType {
    FDM_SUPPORTS,
    SEAM,
    MMU_SEGMENTATION,
    FUZZY_SKIN
};

constexpr SurfacePaintAnnotationTarget gpu_paint_annotation_target_for_tool(PainterGizmoType type)
{
    switch (type) {
    case PainterGizmoType::FDM_SUPPORTS: return SurfacePaintAnnotationTarget::FdmSupports;
    case PainterGizmoType::SEAM: return SurfacePaintAnnotationTarget::Seam;
    case PainterGizmoType::FUZZY_SKIN: return SurfacePaintAnnotationTarget::FuzzySkin;
    case PainterGizmoType::MMU_SEGMENTATION: return SurfacePaintAnnotationTarget::MmuSegmentation;
    }
    return static_cast<SurfacePaintAnnotationTarget>(255);
}

class TriangleSelectorGUI : public TriangleSelector {
public:
    struct RenderDataStats {
        uint64_t total_requests                        = 0;
        uint64_t total_paint_changed_requests          = 0;
        uint64_t total_deferred_requests               = 0;
        uint64_t total_deferred_paint_changed_requests = 0;
        uint64_t pending_requests                      = 0;
        uint64_t pending_paint_changed_requests        = 0;
        uint64_t total_updates                         = 0;
        uint64_t last_batch_requests                   = 0;
        uint64_t last_batch_paint_changed              = 0;
        uint64_t max_batch_requests                    = 0;
        uint64_t max_batch_paint_changed               = 0;
        uint64_t last_route_stroke_id                  = 0;
        int      last_route_mesh_idx                   = -1;
        const char* last_route                         = "none";
        const char* last_render_path_state             = "unknown";
        size_t   last_route_dirty_chunks               = 0;
        size_t   last_route_dirty_source_facets        = 0;
        bool     last_route_paint_changed              = false;
        bool     last_route_has_render_change          = false;
        bool     last_route_has_source_facet_change    = false;
        bool     last_route_transitioning_from_gpu     = false;
        bool     last_route_fallback_sync_pending      = false;
        bool     last_route_mixed                      = false;
        uint64_t fallback_ensure_count                 = 0;
        bool     last_fallback_ensure_had_pending      = false;
        bool     last_fallback_ensure_executed_update  = false;
        uint64_t last_update_index                     = 0;
        const char* last_update_mode                   = "none";
        const char* last_update_geometry_mode          = "none";
        bool     last_update_rebuild                   = false;
        bool     last_update_chunk_fallback            = false;
        size_t   last_update_patch_count               = 0;
        size_t   last_update_triangle_index_count      = 0;
        uint64_t last_update_total_us                  = 0;
    };

    struct RenderDataBatchStats {
        uint64_t request_count               = 0;
        uint64_t paint_changed_request_count = 0;
        uint64_t update_index                = 0;
    };

    explicit TriangleSelectorGUI(const TriangleMesh& mesh, float edge_limit = 0.6f,
        SourceGeometryMode source_geometry = SourceGeometryMode::Eager)
        : TriangleSelector(mesh, edge_limit, source_geometry) {}
    // Share only immutable geometry; mutable paint starts empty.
    TriangleSelectorGUI(const TriangleSelector& source, SourceGeometryMode source_geometry)
        : TriangleSelector(source, source_geometry, ImmutableGeometryTag{}) {}
    virtual ~TriangleSelectorGUI();

    void set_gap_fill_transform(const Transform3d& transform);

    virtual void render(ImGuiWrapper* imgui, const Transform3d& matrix, bool render_contour = true);
    void render_compact_paint_contour(const Transform3d& matrix)
    { render_paint_contour(matrix); }
    virtual bool discard_gpu_compact_replaced_geometry(const char* = "compact_display_ready") { return false; }
    //void         render(const Transform3d& matrix) { this->render(nullptr, matrix); }
    void         set_wireframe_needed(bool need_wireframe) { m_need_wireframe = need_wireframe; }
    bool         get_wireframe_needed() { return m_need_wireframe; }
    virtual std::vector<ColorRGBA> gpu_paint_palette() const;
    void set_gpu_fill_enabled(bool enabled)
    {
        if (!enabled)
            release_gpu_fill_resources();
        m_gpu_fill_enabled = enabled;
    }
    void release_gpu_fill_resources() noexcept;
    // Retain immutable source geometry while optional CPU preparation runs.
    void set_gpu_fill_mesh_owner(std::shared_ptr<const TriangleMesh> mesh)
    { m_gpu_fill_mesh_owner = std::move(mesh); }
    bool gpu_fill_preview_pending() const noexcept { return m_gpu_fill_preview_pending; }
    bool gpu_fill_contour_pending() const noexcept { return m_gpu_fill_contour_pending; }
    bool gpu_fill_exact_snapshot_pending() const noexcept { return m_gpu_fill_exact_pending; }
    // Includes cancelled detached workers until their owners actually retire.
    uint64_t gpu_fill_retained_host_bytes() const noexcept { return gpu_fill_host_bytes(); }
    // A successful authority preflight can make an older optional job obsolete.
    void discard_gpu_fill_exact_snapshot() noexcept { cancel_gpu_fill_exact_snapshot(); }
    void discard_gpu_fill_preview() noexcept
    {
        cancel_gpu_fill_preparation();
        cancel_gpu_fill_contour_preparation();
        m_gpu_fill_contour_cache.clear();
        m_gpu_fill_selection_revision = 0;
    }
    // Render-thread preparation without a hover seed; the selector must already
    // be admitted against the current authority by the caller.
    GpuPaintFillStepStatus prepare_gpu_fill_for_tool(float angle)
    { return prepare_gpu_fill_preview(angle); }
    GpuPaintFillStepStatus prepare_gpu_fill_exact_snapshot(const TriangleSplittingData& data,
        std::unique_ptr<TriangleSelector>& prepared, StateOnlySyncPlan& state_only_plan);
    bool build_gpu_region_edit(GpuPaintOperationKind kind, const Vec3f& hit, int facet,
        uint32_t target, float angle, float area_limit, GpuPaintRegionEdit& out,
        const std::vector<GpuPaintStrokeBrushSample>* seeds = nullptr, bool* deferred = nullptr,
        const ClippingPlane& clipping = ClippingPlane{});
    // Hides the core method only in GUI selectors; its CPU implementation stays
    // available verbatim and is used for unsupported/failed compute admission.
    // Returns whether the hover flags changed, so callers can retain contour VBOs.
    bool update_bucket_fill_selection(const Vec3f& hit, int facet, const ClippingPlane& clip,
        float angle, bool propagate, bool force = false, bool async_hover = false);
    void bucket_fill_select_triangles(const Vec3f& hit, int facet, const ClippingPlane& clip,
                                     float angle, bool propagate, bool force = false);
    void         set_paint_chunk_tree(const MeshChunkTree* tree) { m_paint_chunk_tree = tree; m_pending_dirty_chunks.clear(); m_pending_dirty_source_facets.clear(); }
    void         clear_paint_chunk_tree() { set_paint_chunk_tree(nullptr); }
    const MeshChunkTree* paint_chunk_tree() const noexcept { return m_paint_chunk_tree; }

    // BBS
    void request_update_render_data(bool paint_changed = false)
    {
        ++ m_render_data_stats.total_requests;
        ++ m_render_data_stats.pending_requests;
        m_render_data_stats.total_paint_changed_requests += paint_changed ? 1 : 0;
        m_render_data_stats.pending_paint_changed_requests += paint_changed ? 1 : 0;
        m_update_render_data = true;
        m_paint_changed |= paint_changed;
    }

    void clear_seed_fill_preview()
    {
        // Replacing the selector's triangles also replaces their selection flags.
        if (m_cleared_seed_fill_revision == seed_fill_selection_revision() &&
            m_cleared_seed_fill_topology_revision == fill_region_topology_revision())
            return;
        seed_fill_unselect_all_triangles();
        m_cleared_seed_fill_revision = seed_fill_selection_revision();
        m_cleared_seed_fill_topology_revision = fill_region_topology_revision();
        request_update_render_data();
    }

    void note_gpu_paint_route(
        uint64_t    stroke_id,
        int         mesh_idx,
        const char* route,
        const char* render_path_state,
        size_t      dirty_chunk_count,
        size_t      dirty_source_facet_count,
        bool        paint_changed,
        bool        has_render_change,
        bool        has_source_facet_change,
        bool        transitioning_from_gpu,
        bool        fallback_sync_pending,
        bool        mixed_source_facets)
    {
        m_render_data_stats.last_route_stroke_id = stroke_id;
        m_render_data_stats.last_route_mesh_idx = mesh_idx;
        m_render_data_stats.last_route = route;
        m_render_data_stats.last_render_path_state = render_path_state;
        m_render_data_stats.last_route_dirty_chunks = dirty_chunk_count;
        m_render_data_stats.last_route_dirty_source_facets = dirty_source_facet_count;
        m_render_data_stats.last_route_paint_changed = paint_changed;
        m_render_data_stats.last_route_has_render_change = has_render_change;
        m_render_data_stats.last_route_has_source_facet_change = has_source_facet_change;
        m_render_data_stats.last_route_transitioning_from_gpu = transitioning_from_gpu;
        m_render_data_stats.last_route_fallback_sync_pending = fallback_sync_pending;
        m_render_data_stats.last_route_mixed = mixed_source_facets;
    }

    void request_update_render_chunks(const std::vector<int>& dirty_chunks, bool paint_changed = false)
    {
        request_update_render_chunks(dirty_chunks, std::vector<int>{}, paint_changed);
    }

    void request_update_render_chunks(const std::vector<int>& dirty_chunks, const std::vector<int>& dirty_source_facets, bool paint_changed = false)
    {
        request_update_render_data(paint_changed);
        append(m_pending_dirty_chunks, dirty_chunks);
        sort_remove_duplicates(m_pending_dirty_chunks);
        append(m_pending_dirty_source_facets, dirty_source_facets);
        sort_remove_duplicates(m_pending_dirty_source_facets);
    }

    void defer_render_update_for_gpu_fallback(bool paint_changed = false)
    {
        ++ m_render_data_stats.total_deferred_requests;
        m_render_data_stats.total_deferred_paint_changed_requests += paint_changed ? 1 : 0;
        m_pending_dirty_chunks.clear();
        m_pending_dirty_source_facets.clear();
        m_update_render_data = true;
        m_paint_changed |= paint_changed;
        m_gpu_fallback_render_sync_pending = true;
    }

    void ensure_render_data_ready_for_cpu_fallback()
    {
        const bool had_pending = m_gpu_fallback_render_sync_pending || m_update_render_data;
        const bool executed_update = m_update_render_data;
        ++ m_render_data_stats.fallback_ensure_count;
        m_render_data_stats.last_fallback_ensure_had_pending = had_pending;
        m_render_data_stats.last_fallback_ensure_executed_update = executed_update;

        if (!had_pending)
            return;

        m_gpu_fallback_render_sync_pending = false;
        if (m_update_render_data) {
            m_update_render_data = false;
            update_render_data();
        }
    }

    bool has_gpu_fallback_render_sync_pending() const noexcept { return m_gpu_fallback_render_sync_pending; }
    const RenderDataStats& render_data_stats() const noexcept { return m_render_data_stats; }

    // BBS
    static ColorRGBA enforcers_color;
    static ColorRGBA blockers_color;

#ifdef PRUSASLICER_TRIANGLE_SELECTOR_DEBUG
    void render_debug(ImGuiWrapper* imgui);
    bool m_show_triangles{false};
    bool m_show_invalid{false};
#endif

protected:
    bool ensure_gpu_fill_components(float angle, bool gap_analysis);
    GpuPaintFillStepStatus prepare_gpu_fill_preview(float angle);
    void cancel_gpu_fill_preparation() noexcept;
    void reap_gpu_fill_preparation() noexcept;
    void cancel_gpu_fill_exact_snapshot() noexcept;
    uint64_t gpu_fill_preparation_bytes() const noexcept;
    bool gpu_fill_selection_matches_cache() const;
    uint64_t gpu_fill_host_bytes() const noexcept;
    const std::vector<Vec2i32>& get_fill_preview_contour() const;
    void cancel_gpu_fill_contour_preparation() const noexcept;
    void discard_stale_gpu_fill_contour_preparation(
        const GpuPaintFillContourCache::Key& key) const noexcept;
    uint64_t gpu_fill_contour_preparation_bytes() const noexcept;
    void request_gpu_fill_contour_frame() const;
    const std::vector<Vec2i32>& advance_gpu_fill_contour(
        const GpuPaintFillContourCache::Key& key, uint64_t host_limit) const;
    struct FillPreparation;
    struct ExactFillPreparation;
    std::shared_ptr<FillPreparation> m_gpu_fill_preparation, m_gpu_fill_retired_preparation;
    std::shared_ptr<ExactFillPreparation> m_gpu_fill_exact_preparation, m_gpu_fill_retired_exact;
    std::shared_ptr<const TriangleMesh> m_gpu_fill_mesh_owner;
    bool m_gpu_fill_preview_pending = false;
    bool m_gpu_fill_exact_pending = false;
    GpuPaintFillComponents m_gpu_fill_compute;
    FillRegionGraph m_gpu_fill_graph;
    Matrix3d m_gap_area_transform = Matrix3d::Identity();
    double gap_fill_triangle_area(int facet) const;
    std::vector<uint32_t> m_gpu_fill_labels, m_gpu_fill_heads, m_gpu_fill_next;
    // Reusable source-facet marks for GPU fill contour extraction. This is a
    // transient workspace only; it is deliberately excluded from paint state
    // and therefore from Store/Undo/Redo snapshots.
    mutable std::vector<uint8_t> m_gpu_fill_contour_stamps;
    mutable uint8_t m_gpu_fill_contour_generation = 0;
    struct FillContourPreparation;
    mutable std::shared_ptr<FillContourPreparation> m_gpu_fill_contour_preparation;
    mutable bool m_gpu_fill_contour_pending = false;
    mutable bool m_gpu_fill_contour_failed = false;
    mutable GpuPaintFillContourCache m_gpu_fill_contour_cache;
    mutable std::vector<Vec2i32> m_gpu_fill_contour_scratch;
    uint64_t m_gpu_fill_attempt_revision = 0;
    uint64_t m_gpu_fill_attempt_topology_revision = 0;
    uint64_t m_gpu_fill_topology_revision = 0;
    uint64_t m_gpu_fill_selection_revision = 0;
    uint32_t m_gpu_fill_selected_component = UINT32_MAX;
    float m_gpu_fill_angle = 0.f;
    float m_gpu_fill_topology_angle = 0.f;
    bool m_gpu_fill_enabled = false, m_gpu_fill_gap = false, m_gpu_fill_ready = false;
    bool m_gpu_fill_topology_gap = false;
    bool m_update_render_data = false;
    bool m_gpu_fallback_render_sync_pending = false;
    // BBS
    bool m_paint_changed = true;

    void note_render_update_result(
        const RenderDataBatchStats& request_batch,
        const char*                 update_mode,
        const char*                 geometry_mode,
        bool                        rebuild,
        bool                        chunk_fallback,
        size_t                      patch_count,
        size_t                      triangle_index_count,
        uint64_t                    total_us)
    {
        m_render_data_stats.last_update_index = request_batch.update_index;
        m_render_data_stats.last_update_mode = update_mode;
        m_render_data_stats.last_update_geometry_mode = geometry_mode;
        m_render_data_stats.last_update_rebuild = rebuild;
        m_render_data_stats.last_update_chunk_fallback = chunk_fallback;
        m_render_data_stats.last_update_patch_count = patch_count;
        m_render_data_stats.last_update_triangle_index_count = triangle_index_count;
        m_render_data_stats.last_update_total_us = total_us;
    }

    RenderDataBatchStats consume_render_data_request_batch()
    {
        RenderDataBatchStats batch;
        batch.request_count = m_render_data_stats.pending_requests;
        batch.paint_changed_request_count = m_render_data_stats.pending_paint_changed_requests;
        batch.update_index = ++ m_render_data_stats.total_updates;
        m_render_data_stats.last_batch_requests = batch.request_count;
        m_render_data_stats.last_batch_paint_changed = batch.paint_changed_request_count;
        m_render_data_stats.max_batch_requests = std::max(m_render_data_stats.max_batch_requests, batch.request_count);
        m_render_data_stats.max_batch_paint_changed = std::max(m_render_data_stats.max_batch_paint_changed, batch.paint_changed_request_count);
        m_render_data_stats.pending_requests = 0;
        m_render_data_stats.pending_paint_changed_requests = 0;
        return batch;
    }

    static ColorRGBA get_seed_fill_color(const ColorRGBA &base_color);
    std::vector<int> consume_pending_dirty_chunks()
    {
        std::vector<int> dirty_chunks = std::move(m_pending_dirty_chunks);
        m_pending_dirty_chunks.clear();
        sort_remove_duplicates(dirty_chunks);
        return dirty_chunks;
    }

    std::vector<int> consume_pending_dirty_source_facets()
    {
        std::vector<int> dirty_source_facets = std::move(m_pending_dirty_source_facets);
        m_pending_dirty_source_facets.clear();
        sort_remove_duplicates(dirty_source_facets);
        return dirty_source_facets;
    }

private:
    virtual void update_render_data();

    uint64_t               m_cleared_seed_fill_revision = 0;
    uint64_t               m_cleared_seed_fill_topology_revision = 0;
    GLModel                m_iva_enforcers;
    GLModel                m_iva_blockers;
    std::array<GLModel, 3> m_iva_seed_fills;
#ifdef PRUSASLICER_TRIANGLE_SELECTOR_DEBUG
    std::array<GLModel, 3> m_varrays;
#endif // PRUSASLICER_TRIANGLE_SELECTOR_DEBUG

protected:
    GLModel                      m_paint_contour;
    uint64_t                     m_paint_contour_selection_revision = 0;
    uint64_t                     m_paint_contour_content_revision = 0;
    const MeshChunkTree*         m_paint_chunk_tree { nullptr };
    std::vector<int>             m_pending_dirty_chunks;
    std::vector<int>             m_pending_dirty_source_facets;

    void update_paint_contour();
    void render_paint_contour(const Transform3d& matrix);

    bool                                m_need_wireframe {false};
    RenderDataStats                     m_render_data_stats;
};

// BBS
struct TrianglePatch {
    std::vector<float>  patch_vertices;
    std::vector<int> triangle_indices;
    std::vector<int> facet_indices;
    std::vector<int> triangle_source_facets;
    EnforcerBlockerType type = EnforcerBlockerType::NONE;
    std::set<EnforcerBlockerType> neighbor_types;
    // if area is larger than GapAreaMax, stop accumulate left triangle areas to improve performance
    float area = 0.f;

    bool is_fragment() const;
    ColorRGBA render_color(const std::vector<ColorRGBA>& palette) const;
};

class TriangleSelectorPatch : public TriangleSelectorGUI {
public:
    explicit TriangleSelectorPatch(const TriangleMesh& mesh, const std::vector<ColorRGBA> ebt_colors, float edge_limit = 0.6f,
        SourceGeometryMode source_geometry = SourceGeometryMode::Eager)
        : TriangleSelectorGUI(mesh, edge_limit, source_geometry), m_ebt_colors(ebt_colors) {}
    TriangleSelectorPatch(const TriangleSelector& source, const std::vector<ColorRGBA>& ebt_colors,
        SourceGeometryMode source_geometry)
        : TriangleSelectorGUI(source, source_geometry), m_ebt_colors(ebt_colors) {}
    ~TriangleSelectorPatch() override;
    void set_stream_display(bool stream);

    // Render current selection. Transformation matrices are supposed
    // to be already set.
    void render(ImGuiWrapper* imgui, const Transform3d& matrix, bool render_contour = true) override;
    bool discard_gpu_compact_replaced_geometry(const char* reason = "compact_display_ready") override;
    // TriangleSelector.m_triangles => m_gizmo_scene.triangle_patches
    void update_triangles_per_type();
    // m_gizmo_scene.triangle_patches => TriangleSelector.m_triangles
    void update_selector_triangles();
    void apply_gap_fill_cpu(float area_limit);
    void update_triangles_per_patch();

    void set_ebt_colors(const std::vector<ColorRGBA> ebt_colors) { m_ebt_colors = ebt_colors; }
    std::vector<ColorRGBA> gpu_paint_palette() const override { return m_ebt_colors; }
    void set_filter_state(bool is_filter_state);

    constexpr static float GapAreaMin = 0.f;
    constexpr static float GapAreaMax = 5.f;
    constexpr static float GapAreaStep = 0.2f;

    // BBS: fix me
    static float gap_area;

private:
    struct PatchRange {
        size_t patch, first, count; // Leaf triangles within the patch.
    };
    struct DisplayBatch {
        std::vector<PatchRange> ranges;
        size_t triangles = 0;
    };

    void release_geometry() noexcept;
    void prepare_display();
    void upload_batch(const DisplayBatch& batch, std::vector<float>& scratch) const;

    std::vector<TrianglePatch> m_triangle_patches;
    std::vector<DisplayBatch> m_batches;
    std::vector<unsigned int> m_vertices_VBO_ids;
    std::vector<ColorRGBA> m_ebt_colors;
    bool m_filter_state = false;
    bool m_stream_display = false;
    bool m_wireframe = false;
    bool m_streaming = false;

    bool update_triangles_per_patch_gpu();
    void update_render_data() override;
};


// Following class is a base class for a gizmo with ability to paint on mesh
// using circular blush (such as FDM supports gizmo and seam painting gizmo).
// The purpose is not to duplicate code related to mesh painting.
class GpuPaintAuthorityImportedSnapshotNavigation;
struct GpuPaintSuspendedHistory;

class GLGizmoPainterBase : public GLGizmoBase
{
    friend class GpuPaintProjectSave;
    // Test-mode telemetry only; the accessor never advances paint or GL work.
    friend struct ::Test::GpuPaintReadOnlyAccess;
private:
    ObjectID m_old_mo_id;
    size_t m_old_volumes_size = 0;
    void on_render() override {}

public:
    // Owner-thread progress for GPU paint data conversion. The counters are
    // stage/volume units; they intentionally do not estimate elapsed time.
    struct GpuPaintConversionProgress {
        bool active = false;
        bool entering = false;
        size_t completed_units = 0u;
        size_t total_units = 0u;
        const char* phase = "";
    };

    GLGizmoPainterBase(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id);
    ~GLGizmoPainterBase() override;
    void data_changed(bool is_serializing) override;
    // Capture before EnteringGizmo can discard a redo branch. A failed
    // allocation refuses entry without changing Model or application history.
    bool prepare_gpu_paint_entry_snapshot();
    bool cpu_paint_entry_admitted(const ModelObject& object, bool notify, size_t* stream_parts = nullptr);
    virtual bool gizmo_event(SLAGizmoEventType action, const Vec2d& mouse_position, bool shift_down, bool alt_down, bool control_down);

    // Following function renders the triangles and cursor. Having this separated
    // from usual on_render method allows to render them before transparent
    // objects, so they can be seen inside them. The usual on_render is called
    // after all volumes (including transparent ones) are rendered.
    virtual void render_painter_gizmo() = 0;

    // Owner-thread save/slice admission for P4H-W4. NotApplicable means the
    // current process stage or selected model has no structural hierarchy
    // compatibility owner and the caller must preserve the normal legacy
    // action. Ready returns one verified token per relevant model-part volume.
    // Explicit consumers may request bounded on-demand publication of a
    // deferred exact compatibility value. Deferred means the exact single
    // background producer is still running and the current action may be
    // retried later; Rejected is a hard fail-closed identity/publication error.
    GpuPaintHierarchyCompatibilityAdmission
    acquire_gpu_paint_hierarchy_compatibility_barriers(
        GpuPaintHierarchyCompatibilityConsumer consumer,
        std::vector<SurfacePaintCompatibilityBarrierToken>* out_tokens = nullptr,
        bool materialize_deferred = false);

    // Canvas navigation may bypass painter mouse dispatch entirely.
    void pause_gpu_paint_optional_preparation() noexcept {
        m_gpu_paint_background_work->pause_for_ms(250u);
    }
    // Full-frame Scene barrier queried by project publication on the GUI thread.
    bool gpu_paint_scene_handoff_pending() const;
    // The Page candidate may already be published while the modeless close
    // dialog is still holding input. Project-level consumers must wait for
    // that dialog barrier to be released as well.
    bool gpu_paint_project_publication_barrier_pending(
        uint64_t project_identity) const noexcept;
    // Owner-thread notification after the project coordinator publishes the
    // exact annotation. Shares its compact proof with matching dormant state.
    void adopt_gpu_paint_project_compatibility(
        const ModelVolume& volume, uint64_t mesh_hash,
        const GpuPaintHierarchyCompatibilityOwner& published_owner);

    // Returns a call-scoped, non-owning view of the dormant paint renderer's
    // exact committed hierarchy when it still matches the canonical project
    // registry Store. Ordinary-scene rendering uses this to avoid allocating a
    // second model-sized root table after the paint gizmo closes. An exact
    // committed working handoff is also borrowable. The method may perform only
    // the renderer runtime's zero-timeout publication-fence poll;
    // it never stages data, edits the Store/Model, or changes authority.
    // O(1) proof from the published owner; zero rejects stale/missing annotation.
    uint64_t gpu_paint_scene_published_annotation_token(const ModelVolume& volume) const;

    // Returns the FacetsAnnotation owned by the active painter. GPU
    // compatibility publication must use the same target as the CPU gizmo
    // (supports, seam, MMU segmentation or fuzzy skin); keeping this mapping
    // at the painter boundary prevents async commits from defaulting to MMU.
    SurfacePaintAnnotationTarget gpu_paint_annotation_target() const
    { return gpu_paint_annotation_target_for_tool(get_painter_type()); }
    Slic3r::FacetsAnnotation& gpu_paint_target_annotation(ModelVolume& volume) const;
    const Slic3r::FacetsAnnotation& gpu_paint_target_annotation(
        const ModelVolume& volume) const;

    bool borrow_gpu_paint_committed_scene_hierarchy_view(
        uint64_t volume_id,
        uint64_t mesh_hash,
        size_t source_facet_count,
        const SurfacePaintRevision& revision,
        const SurfacePaintSparseStructuralIdentity& structural_identity,
        GpuPaintPersistentHierarchyGlView& out_view) const noexcept;

    virtual const float get_cursor_radius_min() const { return CursorRadiusMin; }
    virtual const float get_cursor_radius_max() const { return CursorRadiusMax; }
    virtual const float get_cursor_radius_step() const { return CursorRadiusStep; }

    // BBS: just for CursorType::HeightRange
    virtual const float get_cursor_height_min() const { return CursorHeightMin; }
    virtual const float get_cursor_height_max() const { return CursorHeightMax; }
    virtual const float get_cursor_height_step() const { return CursorHeightStep; }

    /// <summary>
    /// Implement when want to process mouse events in gizmo
    /// Click, Right click, move, drag, ...
    /// </summary>
    /// <param name="mouse_event">Keep information about mouse click</param>
    /// <returns>Return True when use the information and don't want to
    /// propagate it otherwise False.</returns>
    bool on_mouse(const wxMouseEvent &mouse_event) override;
    bool defer_deactivation(std::function<void()> continuation, std::function<void()> on_cancel = {}) override;
    bool defer_deactivation(GpuPaintDeferredPainterAction continuation);
    bool defer_internal_reset(std::function<void()> continuation);
    bool complete_gpu_paint_deferred_action(const GpuPaintDeferredPainterAction& continuation);
    GpuPaintConversionProgress gpu_paint_conversion_progress() const;
    bool wants_busy_cursor() const override;
    bool gpu_paint_commit_hint_visible() const;
    bool wants_canvas_navigation_only() const override {
        return gpu_paint_input_activity().busy() || !m_gpu_paint_queue.pending.empty();
    }
    // Nonzero only for the narrow frozen Page-native display optimization.
    // Querying this never polls GL or advances the transaction.
    uint64_t gpu_paint_height_drain_display_stroke() const;
    bool gpu_paint_region_drain_active() const;
    // Cadence hint only; never authorizes framebuffer reuse or display ACK.
    uint64_t gpu_paint_immutable_wait_display_id() const;
    bool finish_queued_paint_input() override;
    bool finish_paint_input_on_release(const wxMouseEvent& event) override;
    bool undo_queued_paint(bool redo) override;
    bool queued_paint_history_available(bool redo) const override { return redo ? !m_gpu_paint_queue.undone.empty() : (!m_gpu_paint_queue.pending.empty() || gpu_paint_finalization_active()); }
    std::vector<size_t> gpu_paint_history_retention_targets(
        const std::vector<UndoRedo::Snapshot>& snapshots, size_t active) const;
    bool gpu_paint_application_history_target_valid(
        const std::vector<UndoRedo::Snapshot>& snapshots, size_t active, size_t target) const;
    // Verify the loaded Stack payload while the synchronous source snapshot is still available.
    bool verify_gpu_paint_history_load(const Model& model, size_t source, size_t target, bool restoring_source);
    bool gpu_paint_suspend_redo(size_t source, GpuPaintSuspendedHistory& out) const;
    void record_gpu_paint_project_action(size_t before);
    void gpu_paint_resume_redo(GpuPaintSuspendedHistory& saved);
    bool gpu_paint_prepare_legacy_conversion_source(const ModelVolume& source,
        const std::vector<UndoRedo::Snapshot>& snapshots, size_t active, size_t target,
        uint64_t source_token, GpuPaintAuthorityProjectRegistry& private_registry) const;
    // Idle, exact retained Page navigation does not consume the unpublished Model value.
    bool gpu_paint_can_navigate_unpublished_page_history(
        const std::vector<UndoRedo::Snapshot>& snapshots, size_t active, size_t target) const;
    std::map<uint64_t, std::shared_ptr<GpuPaintCanonicalStoreOwner>>
        gpu_paint_capture_imported_snapshot_seeds() const;

protected:
    GpuPaintInputActivity gpu_paint_input_activity() const;
    TriangleSelector::SourceGeometryMode gpu_paint_selector_source_geometry(
        const ModelVolume& volume) const;
    void deserialize_gpu_paint_selector(TriangleSelectorGUI& selector,
        const ModelVolume& volume,
        EnforcerBlockerType max_ebt = EnforcerBlockerType::ExtruderMax);
    virtual void render_triangles(const Selection& selection) const;
    void render_selector_mesh(int mesh_idx, const Transform3d& trafo_matrix) const;
    void render_cursor();
    Transform3d get_painter_volume_transform(const Selection& selection, const ModelObject& object,
                                             const ModelVolume& volume) const;
    Transform3d get_painter_volume_transform_no_offset(const Selection& selection, const ModelObject& object,
                                                       const ModelVolume& volume) const;
    void invalidate_raycast_cache() const { m_rr.valid = false; }
    void render_cursor_circle(const Vec3d& world_hit);
    void render_cursor_sphere(const Transform3d& trafo) const;
    // BBS
    void render_cursor_height_range(const Transform3d& trafo) const;
    void render_height_range_by_imgui(const Transform3d& trafo) const;
    //BBS: add logic to distinguish the first_time_update and later_update
    virtual void update_model_object() = 0;
    virtual void update_from_model_object(bool first_update) = 0;

    virtual ColorRGBA get_cursor_sphere_left_button_color() const  { return { 0.0f, 0.0f, 1.0f, 0.25f }; }
    virtual ColorRGBA get_cursor_sphere_right_button_color() const { return { 1.0f, 0.0f, 0.0f, 0.25f }; }
    // BBS
    virtual ColorRGBA get_cursor_hover_color() const { return { 0.f, 0.f, 0.f, 0.25f }; }

    virtual EnforcerBlockerType get_left_button_state_type() const { return EnforcerBlockerType::ENFORCER; }
    virtual EnforcerBlockerType get_right_button_state_type() const { return EnforcerBlockerType::BLOCKER; }

    float m_cursor_radius = 1.f;
    // BBS
    float m_cursor_height = 0.2f;
    static constexpr float CursorRadiusMin  = 0.4f; // cannot be zero
    static constexpr float CursorRadiusMax  = 8.f;
    static constexpr float CursorRadiusStep = 0.2f;
    static constexpr float CursorHeightMin = 0.1f; // cannot be zero
    static constexpr float CursorHeightMax = 8.f;
    static constexpr float CursorHeightStep = 0.2f;

    // For each model-part volume, store status and division of the triangles.
    mutable GpuPaintAccelerationGate         m_gpu_paint_acceleration;
    mutable bool m_gpu_height_preview_active = false;
    bool gpu_multipart_height_enabled() const;
    uint64_t gpu_height_sibling_bytes(size_t current) const;
    bool prepare_gpu_height_part(GpuPaintQueuedStroke& input);
    void finish_gpu_height_part(std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt);
    void commit_gpu_height_group(GpuPaintQueuedStroke& input);
    void install_gpu_height_part(int index, uint64_t revision);
    bool reconcile_gpu_height_group(const std::vector<const ModelVolume*>& volumes,
        const GpuPaintApplicationHistoryProof& proof, size_t observed, bool undo);
    bool gpu_height_range_available(bool preview_only = false) const;
    bool gpu_page_triangle_default_source(int mesh_idx) const;
    GpuPaintPageResidencyTransitionStatus prepare_gpu_page_triangle_source(int mesh_idx);
    bool gpu_page_fill_available(int mesh_idx = -1) const;
    bool gpu_page_region_tool_available(int mesh_idx = -1) const;
    PageFill::PageFillSession* ensure_gpu_page_fill_session() noexcept;
    bool render_gpu_page_fill_contour(int mesh_idx, const Transform3d& transform);
    std::unique_ptr<PageFill::PageFillSession> m_gpu_page_fill_session;
    std::unique_ptr<PageFill::PageGapSession> m_gpu_page_gap_session;
    void update_gpu_page_gap_preview(int mesh_idx, const Transform3d& transform);
    void update_gap_fill_transforms();
    bool gpu_page_gap_ready() const;
    // Before any unsupported Legacy tool touches TriangleSelector, ensure its
    // mutable state exactly matches the current Authority compatibility value.
    // Preview-only callers keep Authority authoritative and use the synchronized
    // selector only as an exact derived view. For an actual Legacy edit, all
    // potentially allocating selector preparation completes privately first; the
    // live selector then receives the exact derived state through a no-throw swap,
    // and only after that is Hierarchy Authority demoted and the project obligation
    // released. If demotion/release fails, Authority remains authoritative, the
    // synchronized selector remains only an exact derived view, and the caller
    // rejects the Legacy edit.
    bool               prepare_exact_legacy_selector_from_authority(
                           int mesh_idx, const char* reason,
                           bool demote_after_sync, bool* deferred = nullptr);
    const GpuPaintHeightRangePreview* gpu_paint_height_preview_for_mesh(int mesh_idx) const;
    GpuPaintFeatureConfig                    m_gpu_paint_config;
    GpuPaintStrokeConfig                     m_gpu_paint_stroke_config;
    // Requested path configuration is mutable; each stroke stores its resolved
    // immutable snapshot in GpuPaintStrokeSession.
    std::unique_ptr<GpuPaintPhase0Resources> m_gpu_paint_resources;
    std::unique_ptr<GpuPaintRenderer>        m_gpu_paint_renderer;
    std::unique_ptr<CpuFacetStateMirror>     m_cpu_facet_state_mirror;
    std::unique_ptr<GpuPaintStrokePipeline>  m_gpu_paint_stroke_pipeline;
    // Volume/mesh identities qualify the retained Page history after reload.
    std::vector<uint64_t>                    m_gpu_paint_history_volume_ids;
    std::vector<uint64_t>                    m_gpu_paint_history_mesh_signatures;
    uint64_t                                m_gpu_paint_history_project_identity = 0u;
    uint64_t                                m_gpu_paint_history_object_id = 0u;
    mutable GpuPaintApplicationHistoryProofs m_gpu_paint_history_transition_predecessors;
    mutable size_t m_gpu_paint_history_rejected_source = size_t(-1);
    mutable size_t m_gpu_paint_history_rejected_target = size_t(-1);
    // Application Undo/Redo may contain adjacent snapshots with identical
    // annotation content (for example a force-noop compatibility projection).
    // Track the active snapshot cursor separately from the content token so
    // history reconciliation can still choose Undo versus Redo deterministically.
    size_t                                   m_gpu_paint_history_snapshot_time = 0u;
    bool                                     m_gpu_paint_history_snapshot_time_valid = false;
    // Active UndoRedo timestamps immediately after snapshots created by this
    // painter. For Undo the old active timestamp identifies the crossed
    // transition; for Redo the new active timestamp does. The associated
    // volume id prevents an unchanged sibling volume from following that
    // global cursor move merely because its adjacent receipt has equal content.
    std::map<size_t, uint64_t>               m_gpu_paint_history_paint_snapshot_volumes;
    // A history retry may resume after an earlier model-part volume has already
    // crossed its no-throw Store/registry publication boundary. Remember that
    // one paint transition explicitly: the bounded snapshot map above proves at
    // most one affected volume for a cursor step, so a scalar receipt is enough
    // to make a later retry idempotent without retaining another Store payload.
    struct GpuPaintHistoryReconcileProgress {
        // Identifies the exact application-history cursor transition currently
        // being reconciled. It is armed before any detached compatibility work
        // can defer, so a duplicate serialization notification for that same
        // target can retain the in-flight worker instead of cancelling it.
        bool     transition_valid = false;
        // Becomes true only after the directed volume has crossed all durable
        // publication boundaries; this is separate from transition_valid
        // because a worker may defer before any volume has been published.
        bool     valid = false;
        // A cross-session CPU restore may defer while a producer cancels.
        // Keep that route after the application navigation scope has ended.
        bool     cpu_snapshot_route = false;
        // A permanent annotation/checkpoint proof rejection quarantines only
        // this exact application-history transition. GPU Pending is never timed out.
        bool     terminal_proof_rejected = false;
        bool     source_restored = false;
        size_t   source_snapshot_time = 0u;
        size_t   observed_snapshot_time = 0u;
        int8_t   direction = 0;
        uint64_t project_identity = 0u;
        uint64_t object_id = 0u;
        uint64_t volume_id = 0u;
    } m_gpu_paint_history_reconcile_progress;
    std::vector<GpuPaintStrokeMeshResources> m_gpu_paint_stroke_resources;
    // Tiny publication receipts survive painter resource teardown so the
    // ordinary scene can replace expanded legacy paint geometry with the
    // exact project Store. The live annotation timestamp guards each receipt.
    struct ScenePublicationProof {
        uint64_t project_id = 0u;
        uint64_t annotation_timestamp = 0u;
        uint64_t annotation_token = 0u;
    };
    std::map<uint64_t, ScenePublicationProof> m_gpu_paint_scene_publication_proofs;
    GpuPaintStrokeSession                    m_gpu_paint_stroke_session;
    bool                                     m_gpu_paint_resources_dirty = true;
    // Set when the gizmo opens and cleared after the first complete Phase-1
    // residency/compatibility conversion. This keeps pointer-down frozen
    // while detached entry work still owns the selected model.
    bool                                     m_gpu_paint_entry_conversion_active = false;
    std::vector<std::shared_ptr<GpuPaintAuthorityEntryImport>> m_gpu_paint_entry_imports;
    bool advance_gpu_paint_legacy_conversion(size_t mesh_idx, bool start_conversion = false);
    std::map<uint64_t, uint64_t> m_gpu_paint_legacy_conversion_attempts;
    bool m_gpu_paint_entry_import_failed = false;
    bool m_gpu_paint_entry_abort_pending = false;
    bool m_gpu_paint_entry_cpu_fallback = false;
    std::vector<bool> m_gpu_paint_entry_cpu_meshes;
    enum class PaintEntryIssue : uint8_t { Preparation, ResourceLimit, DeviceLimit, History, Display, Unverified };
    void abort_gpu_paint_entry(PaintEntryIssue issue);
    void abort_gpu_paint_entry(bool resource_limited)
        { abort_gpu_paint_entry(resource_limited ? PaintEntryIssue::ResourceLimit : PaintEntryIssue::Preparation); }
    void notify_gpu_paint_entry_failure(PaintEntryIssue issue, const char* stage = "snapshot") const;
    bool gpu_paint_cpu_entry_admitted(const Model& model) const;
    void release_gpu_paint_entry_scene_cache();
    std::vector<bool> m_gpu_paint_entry_page_seed_pending;
    std::vector<bool> m_gpu_paint_entry_handoff_pending;
    // Nonzero only for the current bounded CPU display, including palette rebuilds.
    size_t m_cpu_paint_stream_parts = 0;
    std::map<uint64_t, EnforcerBlockerType> m_gpu_paint_entry_max_states;
    size_t m_gpu_paint_entry_import_snapshot = 0u;
    bool restore_gpu_paint_stroke_authority(size_t mesh_idx, bool defer_legacy_import,
        bool* legacy_import_deferred = nullptr);
    void finish_gpu_paint_entry_selector(size_t mesh_idx, bool admitted);
    bool advance_gpu_paint_entry_imports();
    void cancel_gpu_paint_entry_imports();
    struct GpuPaintEntryTransaction;
    std::shared_ptr<GpuPaintEntryTransaction> m_gpu_paint_entry_transaction;
    void begin_gpu_paint_entry_transaction();
    std::shared_ptr<const TriangleSelector::TriangleSplittingData> checkpoint_gpu_paint_entry(ModelVolume& volume);
    void finish_gpu_paint_entry_transaction(bool commit);
    bool cancel_and_drain_gpu_paint_entry();
    struct GpuPaintConversionState;
    std::shared_ptr<GpuPaintConversionState> m_gpu_paint_conversion;
    void begin_gpu_paint_conversion(bool entering);
    void advance_gpu_paint_conversion(bool allow_deferred_history_import = true);
    void update_gpu_paint_conversion(size_t completed, size_t total, const wxString& message);
    void finish_gpu_paint_conversion(bool completed = false);
    bool m_gpu_paint_scene_handoff_requested = false;
    bool begin_gpu_paint_scene_handoff(bool stage_only = false);
    bool gpu_paint_page_publication_current(const ModelVolume& volume,
        const GpuPaintStrokeMeshResources& resources,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
        const GpuPaintCanonicalPageBaseline& baseline,
        GpuPaintAuthorityCompatibilityReceipt* receipt = nullptr) const;
    bool gpu_paint_page_compatibility_close_required() const;
    bool gpu_paint_compatibility_close_required() const;
    bool                                     m_gpu_paint_phase1_reseed_pending = false;
    bool                                     m_gpu_paint_legacy_import_deferred_for_history = false;
    struct GpuPaintImportedSnapshotContinuation {
        std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation> context;
        std::shared_ptr<const TriangleMesh> mesh;
        uint64_t project = 0u, object = 0u, volume = 0u, generation = 0u;
    };
    std::map<uint64_t, GpuPaintImportedSnapshotContinuation> m_gpu_paint_imported_snapshot_continuations;
    bool gpu_paint_imported_snapshot_context_current(const GpuPaintImportedSnapshotContinuation&) const;
    std::vector<std::unique_ptr<TriangleSelectorGUI>> m_triangle_selectors;
    std::unique_ptr<PaintBVH>                         m_paint_bvh;
    PaintChunkBuildParams                             m_paint_bvh_build_params = [] {
        PaintChunkBuildParams params;
        params.build_neighbor_chunks = false;
        params.build_vertex_indices = false;
        return params;
    }();
    std::vector<std::vector<int>>                     m_stroke_candidate_chunks;
    std::vector<std::vector<int>>                     m_stroke_dirty_chunks;

    TriangleSelector::CursorType m_cursor_type = TriangleSelector::SPHERE;

    enum class ToolType {
        BRUSH,
        BUCKET_FILL,
        SMART_FILL,
        // BBS
        GAP_FILL,
        OBJECT_FILL,
    };

    struct ProjectedMousePosition
    {
        Vec3f  mesh_hit;
        int    mesh_idx;
        size_t facet_idx;
    };

    // BBS: projected result of mouse height range for a mesh
    struct ProjectedHeightRange
    {
        float   z_world;
        int     mesh_idx;
        size_t  first_facet_idx;
    };

    bool     m_triangle_splitting_enabled = true;
    ToolType m_tool_type                  = ToolType::BRUSH;
    float    m_smart_fill_angle           = 30.f;

    bool     m_checked_support                  = false;
    bool     m_paint_on_overhangs_only          = false;
    float    m_highlight_by_angle_threshold_deg = 0.f;

    bool overhang_filter_active() const {
        return m_paint_on_overhangs_only && m_highlight_by_angle_threshold_deg > 0.f;
    }

    // Selectors and smart fill use 0 for free painting. GPU brush samples use -1.
    float overhang_filter_angle(float disabled_angle = 0.f) const {
        return overhang_filter_active() ? m_highlight_by_angle_threshold_deg : disabled_angle;
    }

    GLModel m_circle;
    static constexpr float SmartFillAngleMin  = 0.0f;
    static constexpr float SmartFillAngleMax  = 90.f;
    static constexpr float SmartFillAngleStep = 1.f;

    // Orca: paint behavior enchancement
    bool m_vertical_only = false;
    bool m_horizontal_only = false;

    // It stores the value of the previous mesh_id to which the seed fill was applied.
    // It is used to detect when the mouse has moved from one volume to another one.
    int      m_seed_fill_last_mesh_id     = -1;

    enum class Button {
        None,
        Left,
        Right
    };

    struct ClippingPlaneDataWrapper
    {
        std::array<float, 4> clp_dataf;
        std::array<float, 2> z_range;
    };

    ClippingPlaneDataWrapper get_clipping_plane_data() const;

    TriangleSelector::ClippingPlane get_clipping_plane_in_volume_coordinates(const Transform3d &trafo) const;

    bool render_section_view_slider(float& ratio, float left, float width, const wxString& label, const wxString& reset_label);

    bool cp_drag_float(
        const char* label, float* v, float v_stride = 0.05f, float v_min = 0.0f, float v_max = 1.0f, const char* format = "%.2f");

    

private:
    void reset_section_view();

    struct RenderDataTotals {
        uint64_t request_total = 0;
        uint64_t paint_changed_request_total = 0;
        uint64_t update_total = 0;
    };

    struct StrokeProfile {
        uint64_t stroke_id = 0;
        uint64_t started_ts_us = 0;
        uint64_t upstream_drag_event_count = 0;
        uint64_t upstream_completed_event_count = 0;
        uint64_t upstream_adaptive_deferred_event_count = 0;
        double   upstream_adaptive_spacing_max_px = 0.0;
        uint64_t upstream_last_drag_event_ts_us = 0;
        uint64_t upstream_event_gap_count = 0;
        uint64_t upstream_event_gap_total_us = 0;
        uint64_t upstream_event_gap_max_us = 0;
        uint64_t upstream_setup_total_us = 0;
        uint64_t upstream_setup_max_us = 0;
        uint64_t upstream_projection_total_us = 0;
        uint64_t upstream_projection_max_us = 0;
        uint64_t upstream_projection_input_position_count = 0;
        uint64_t upstream_projection_raycast_position_count = 0;
        uint64_t upstream_projection_output_position_count = 0;
        uint64_t upstream_projection_closest_facet_count = 0;
        uint64_t upstream_support_total_us = 0;
        uint64_t upstream_support_max_us = 0;
        uint64_t upstream_begin_total_us = 0;
        uint64_t upstream_begin_max_us = 0;
        uint64_t upstream_cursor_sample_total_us = 0;
        uint64_t upstream_cursor_sample_max_us = 0;
        uint64_t upstream_append_total_us = 0;
        uint64_t upstream_append_max_us = 0;
        uint64_t upstream_dirty_total_us = 0;
        uint64_t upstream_dirty_max_us = 0;
        uint64_t upstream_handler_total_us = 0;
        uint64_t upstream_handler_max_us = 0;
        uint64_t raycast_calls = 0;
        uint64_t raycast_cache_hits = 0;
        uint64_t raycast_total_us = 0;
        uint64_t raycast_max_us = 0;
        uint64_t raycast_hit_mesh_total = 0;
        uint64_t paint_op_calls = 0;
        uint64_t select_patch_calls = 0;
        uint64_t seed_fill_calls = 0;
        uint64_t bucket_fill_calls = 0;
        uint64_t paint_total_us = 0;
        uint64_t paint_max_us = 0;
        uint64_t visited_facets = 0;
        uint64_t split_calls = 0;
        uint64_t perform_split_calls = 0;
        uint64_t midpoint_allocations = 0;
        uint64_t midpoint_reuses = 0;
        uint64_t remove_useless_children_calls = 0;
        uint64_t garbage_collect_calls = 0;
        uint64_t queue_pushes = 0;
        uint64_t neighbors_precompute_us = 0;
        uint64_t commit_us = 0;
        uint64_t chunk_query_calls = 0;
        uint64_t chunk_candidate_total = 0;
        uint64_t chunk_query_node_bbox_tests = 0;
        uint64_t chunk_query_node_hits = 0;
        uint64_t chunk_query_chunk_bbox_tests = 0;
        uint64_t paint_changed_source_facet_total = 0;
        uint64_t render_changed_source_facet_total = 0;
        uint64_t paint_changed_chunk_total = 0;
        uint64_t render_changed_chunk_total = 0;
        uint64_t dirty_chunk_mark_calls = 0;
        uint64_t dirty_chunk_total = 0;
        bool gpu_supported_scope = false;
        GpuPaintStrokeSupportReason gpu_supported_scope_reason = GpuPaintStrokeSupportReason::Unknown;
        // Suppression diagnostics are emitted at most once per UI stroke; a
        // persistent internal readiness failure must remain an O(1) input gate
        // instead of turning paint_profile.log into the drag hot path.
        bool gpu_authority_fallback_suppressed_logged = false;
        GpuPaintResolvedPath gpu_resolved_path;
        bool gpu_path_snapshot_valid = false;
        uint64_t gpu_mesh_revision = 0;
        uint64_t gpu_domain_revision = 0;
        uint64_t gpu_base_commit_revision = 0;
        uint64_t gpu_stroke_sample_count = 0;
        uint64_t gpu_chunk_cull_dispatch_count = 0;
        uint64_t gpu_facet_coverage_dispatch_count = 0;
        uint64_t gpu_facet_state_write_dispatch_count = 0;
        uint64_t gpu_candidate_chunk_count = 0;
        // Number of covered domain-cell queue entries reported by the GPU;
        // this is not a unique source-facet count in micro-cell domains.
        uint64_t gpu_covered_domain_cell_count = 0;
        uint64_t gpu_dirty_written_facet_count = 0;
        uint64_t gpu_dirty_written_cell_count = 0;
        uint64_t gpu_readback_facet_count = 0;
        uint64_t gpu_readback_cell_count = 0;
        uint64_t gpu_fallback_count = 0;
        uint64_t gpu_commit_fallback_count = 0;
        uint64_t gpu_chunk_cull_mismatch_count = 0;
        uint64_t gpu_region_visited_facet_count = 0;
        uint64_t gpu_region_frontier_step_count = 0;
        uint64_t gpu_region_accepted_facet_count = 0;
        uint64_t gpu_coverage_boundary_test_cell_count = 0;
        uint64_t gpu_coverage_boundary_rejected_cell_count = 0;
        uint64_t gpu_coverage_weighted_accepted_cell_count = 0;
        uint64_t gpu_coverage_weighted_rejected_cell_count = 0;
        uint64_t gpu_region_rejected_cell_count = 0;
        uint64_t gpu_region_cross_facet_accepted_count = 0;
        uint64_t gpu_region_cross_facet_rejected_count = 0;
        GpuPaintPreviewFallbackReason gpu_last_fallback_reason = GpuPaintPreviewFallbackReason::None;
        GpuPaintCommitRoute gpu_commit_route = GpuPaintCommitRoute::None;
        GpuPaintCommitFallbackReason gpu_commit_fallback_reason = GpuPaintCommitFallbackReason::None;
        GpuPaintAuthorityCommitStage gpu_commit_failure_stage =
            GpuPaintAuthorityCommitStage::NotStarted;
        GpuPaintAuthorityCommitFailureReason gpu_commit_failure_detail =
            GpuPaintAuthorityCommitFailureReason::None;
        bool gpu_compatibility_deferred = false;
        GpuPaintHierarchyCompatibilityStatus
            gpu_compatibility_prepare_status =
                GpuPaintHierarchyCompatibilityStatus::InvalidInput;
        uint64_t gpu_compatibility_required_nodes = 0;
        uint64_t gpu_compatibility_required_leaves = 0;
        uint64_t gpu_compatibility_required_bytes = 0;
        uint64_t gpu_hierarchy_accepted_serial = 0;
        uint64_t gpu_hierarchy_queued_serial = 0;
        uint64_t gpu_hierarchy_ready_serial = 0;
        uint64_t gpu_hierarchy_rendered_serial = 0;
        uint64_t gpu_hierarchy_commit_qualified_serial = 0;
        uint32_t gpu_hierarchy_capacity_issue_flags = 0;
        GpuPaintHierarchySampleState gpu_hierarchy_last_state =
            GpuPaintHierarchySampleState::NotRequested;
        GpuPaintHierarchyFailureReason gpu_hierarchy_failure_reason =
            GpuPaintHierarchyFailureReason::None;
        bool gpu_domain_authoritative = false;
    };

    struct ProjectedMousePositionsProfile {
        uint64_t input_position_count = 0;
        uint64_t raycast_position_count = 0;
        uint64_t output_position_count = 0;
        uint64_t closest_facet_count = 0;
    };

    static const char* profiling_painter_name(PainterGizmoType painter_type);
    static const char* profiling_paint_operation_name(TriangleSelector::PaintOpStats::Operation operation);
    RenderDataTotals   collect_render_data_totals() const;
    void               ensure_paint_bvh();
    void               ensure_gpu_paint_mesh_resources();
    void               ensure_gpu_paint_stroke_resources();
    bool gpu_paint_tool_uses_legacy_selector() const;
    GpuPaintPathConfig gpu_paint_path_config_for_display(int mesh_idx) const;
    void               rebuild_gpu_paint_mesh_resources();
    void               rebuild_gpu_paint_stroke_resources(bool defer_legacy_import = false);
    void               resume_gpu_paint_legacy_import_for_edit();
    void               release_gpu_paint_mesh_resources();
    void               release_gpu_paint_stroke_resources();
    // Handles an application Undo/Redo cursor move directly from canonical
    // Page history before update_from_model_object() can rebuild millions of
    // TriangleSelector facets. True means the transition is owned by this
    // fast path (either residency is still pending or the swap completed);
    // false leaves the existing CPU/Model reconciliation path untouched.
    bool               try_reconcile_gpu_paint_page_history_navigation();

    bool               reconcile_gpu_paint_history_after_model_reload(
                           bool undo_redo_serialization);
    bool               gpu_paint_history_retention_context(
                           std::vector<GpuPaintApplicationHistoryPosition>& positions,
                           bool& page_native) const;
    // Builds the durable ModelVolume/geometry identity before an authority
    // publication. The implementation catches allocation failure and leaves
    // both outputs untouched, so the post-CAS side only needs noexcept swaps.
    bool               prepare_gpu_paint_history_identity(
                           std::vector<uint64_t>& out_volume_ids,
                           std::vector<uint64_t>& out_mesh_signatures) const noexcept;
    void               restore_gpu_paint_legacy_conversion_history_directions();
    void               publish_gpu_paint_history_identity(
                           std::vector<uint64_t>&& volume_ids,
                           std::vector<uint64_t>&& mesh_signatures) noexcept;
    // Closes transient stroke state while retaining committed Page history.
    void               close_gpu_paint_transaction_state();
    // Drives only detached topology/exact compatibility producers for one
    // current Authority volume. It never materializes on the caller thread.
    bool               drive_gpu_paint_hierarchy_compatibility_producer(
                           int mesh_idx, ModelVolume& volume,
                           const char* requester);
    // Coalesces publication of already prepared private candidates and binds
    // the queued Model callback to the current open/resource generation.
    void               schedule_gpu_paint_compatibility_publication();

    // Returns the process-selected P4-W4 bundle only for the frozen first
    // rollout scope (MMU Circle/Sphere brush with no special filtering). Every
    // unsupported painter/tool receives one complete Legacy bundle before
    // LeftDown; no live stroke may mix authorities.
    GpuPaintPathConfig gpu_paint_path_config_for_current_scope() const;
    void               sync_cpu_facet_state_mirror_full(int mesh_idx);
    void               sync_cpu_facet_state_mirror_dirty(int mesh_idx, const std::vector<int>& dirty_source_facets);
    void               update_gpu_paint_mesh_state(int mesh_idx, const CpuFacetStateMirror::MeshState& mesh_state);
    GpuPaintRenderPathState evaluate_gpu_first_display_state(int mesh_idx) const;
    bool               can_use_gpu_first_display(int mesh_idx) const;
    GpuPaintStrokeSupportReason evaluate_gpu_stroke_preview_support(int mesh_idx, Button button, bool shift_down) const;
    bool               can_continue_gpu_paint_preview_stroke(int mesh_idx, Button button, bool shift_down) const;
    bool               gpu_paint_transform_metric(int mesh_idx, SurfacePaintTransformMetric& out_metric) const;
    GpuPaintStrokeMeshResources*       gpu_paint_stroke_mesh(int mesh_idx);
    const GpuPaintStrokeMeshResources* gpu_paint_stroke_mesh(int mesh_idx) const;
    bool               begin_gpu_paint_preview_stroke(int mesh_idx, Button button, bool shift_down, bool support_prevalidated, GpuPaintWorkingOperation operation = GpuPaintWorkingOperation::Brush);
    GpuPaintAcceptedHeightContext capture_gpu_paint_accepted_height_context(int mesh_idx, const TriangleMesh& source_mesh, const Transform3d& transform, const TriangleSelector::ClippingPlane& clipping, GpuPaintAcceptedHeightOrigin origin) const noexcept;
    GpuPaintStrokeDispatchResult append_gpu_paint_preview_sample(int mesh_idx, const GpuPaintStrokeBrushSample& sample, const TriangleSelector::Cursor& preview_cursor, const std::vector<int>* candidate_chunks = nullptr, std::vector<int>* resolved_candidate_chunks = nullptr, bool defer_hierarchy_dispatch = false);
    GpuPaintBrushPreviewResult dispatch_gpu_paint_brush_preview(
        int mesh_idx,
        const TriangleMesh& source_mesh,
        const Vec2d& mouse_position,
        const std::vector<ProjectedMousePosition>& projected_mouse_positions,
        const Vec3f& camera_pos,
        const Transform3d& trafo_matrix,
        const TriangleSelector::ClippingPlane& clp,
        EnforcerBlockerType new_state,
        bool shift_down,
        GpuPaintDragUpstreamProfileContext& profile);
    void finish_gpu_paint_drag_upstream_profile(
        GpuPaintDragUpstreamProfileContext& profile,
        int mesh_idx,
        bool preview_updated);
    void               cancel_gpu_paint_preview_stroke();
    void               request_gpu_paint_working_preview_progress();
    void               schedule_gpu_paint_working_preview_tick();
    void               reset_gpu_paint_working_preview_tick();
    // HierarchyAuthority LeftUp is a render-assisted commit state machine. GPU
    // completion and the private next-Store receipt are polled in bounded GL
    // frame slices, but progress is scheduled by an owner-thread coordinator
    // heartbeat and is therefore independent of GPU renderer eligibility. The
    // authority and Model/undo publications run in separate queued owner-thread
    // phases. The live session deliberately remains active while draining so
    // the last verified READY image stays drawable and no second stroke can
    // replace its private working owner.
    bool               begin_gpu_paint_finalization(bool shift_down, Button stroke_button);
    void               request_gpu_paint_finalization_progress();
    void               schedule_gpu_paint_finalization_tick();
    void               advance_gpu_paint_finalization(int mesh_idx, const GpuPaintPersistentHierarchyGlView& working_view, bool complete_frame = false);
    void               advance_gpu_paint_committed_display_preparation();
    void               complete_gpu_paint_finalization(uint64_t stroke_id);
    void               reset_gpu_paint_finalization();
    GpuPaintCanonicalStoreColdHistoryStatus prepare_gpu_paint_brush_history(
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
        const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt,
        const SurfacePaintRevision& revision,
        GpuPaintCanonicalStoreRetentionPreflight& retention,
        std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold);
    void cancel_gpu_paint_brush_history();
    void abort_gpu_paint_brush_history();
    bool               gpu_paint_finalization_active() const;
    bool filter_gpu_paint_input(const wxMouseEvent& event);
    bool filter_gpu_paint_input(SLAGizmoEventType action);
    bool handle_gpu_paint_queue_mouse(const wxMouseEvent& event);
    bool handle_gpu_region_mouse(const wxMouseEvent& event);
    bool execute_cpu_paint_operation(const GpuPaintQueuedStroke& stroke,
                                     bool* deferred = nullptr);
    bool queue_gpu_paint_brush_before_begin(int mesh_idx, const TriangleMesh& source_mesh,
        const Vec2d& mouse, const std::vector<ProjectedMousePosition>& positions,
        const Vec3f& camera, const Transform3d& transform,
        const TriangleSelector::ClippingPlane& clipping,
        EnforcerBlockerType target, bool cpu_only);
    // Region tools are a legacy compatibility consumer. When Page Authority
    // is newer than the deferred CPU Store, prepare that exact Store
    // projection asynchronously before resolving ClearAll/Fill cells.
    bool ensure_gpu_paint_region_store_projection(int mesh_idx,
                                                  bool* deferred = nullptr);
    bool m_gpu_region_pointer_capture = false;
    void schedule_gpu_paint_queue();
    void resume_gpu_paint_queue_after_region();
    void advance_gpu_paint_clear_all(GpuPaintQueuedStroke& stroke);
    void start_gpu_paint_clear_all_cold_history(GpuPaintQueuedStroke& stroke);
    void adopt_gpu_paint_queue_stroke(Button stroke_button);
    void advance_gpu_paint_queue();
    void update_gpu_paint_queue_preview(int mesh_idx) const;
    void fail_gpu_paint_queue(const char* reason, const char* detail = nullptr);
    void schedule_gpu_paint_queue_recovery();
    void recover_gpu_paint_queue();
    void notify_gpu_paint_queue_recovery(bool recovered, const char* recovery_error = nullptr);
    void notify_gpu_paint_visibility_issue(const char* reason, int mesh_idx, const Vec3f& local_position, bool partial);
    void finish_gpu_paint_visibility_feedback(bool changed);
    void dismiss_gpu_paint_visibility_issue();
    void render_gpu_paint_visibility_marker();
    uint64_t m_gpu_paint_visibility_ticket = 0;
    int m_gpu_paint_visibility_instance = -1;
    Vec3d m_gpu_paint_visibility_point = Vec3d::Zero();
    double m_gpu_paint_visibility_marker_until = 0.;
    bool m_gpu_paint_visibility_notice = false;
    bool gpu_paint_queue_recovery_source_ready(int mesh_idx);
    int m_gpu_paint_queue_recovery_mesh_idx = -1;
    unsigned m_gpu_paint_queue_recovery_context_retries = 0u;
    GpuPaintQueueFailure m_gpu_paint_queue_failure;
    uint64_t m_gpu_paint_queue_recovery_ticket = 0u;
    bool m_gpu_paint_queue_recovery_scheduled = false;
    bool m_gpu_paint_queue_recovery_blocked = false;
    void clear_gpu_paint_queue();
    GpuPaintStrokeQueue m_gpu_paint_queue;
    GpuPaintSingleStrokeInputGate m_gpu_paint_input_gate;
    GpuPaintBrushInputConstraint m_gpu_paint_brush_input_constraint;
    bool m_gpu_paint_queue_tick = false;
    bool m_gpu_paint_queue_rejected_gesture = false;
    Vec2d m_gpu_paint_queue_last_mouse = Vec2d::Zero();
    GpuPaintDeferredPainterAction m_gpu_paint_queue_deactivation;
    // Publishes a prevalidated hierarchy compatibility candidate after the
    // candidate stroke's TakeSnapshot: normally at its later Model boundary,
    // or at the next stroke's predecessor gate before that Store can advance.
    // had_pending distinguishes an ordinary Legacy update from a failed
    // Authority publication; the latter must not overwrite annotation with a
    // stale selector fallback.
    bool               publish_pending_gpu_paint_hierarchy_compatibility(
                           int mesh_idx, ModelVolume& volume,
                           bool& had_pending, bool& annotation_changed,
                           bool explicit_retry);
    void               advance_gpu_paint_page_close();
    void               cancel_gpu_paint_page_close();
    bool               release_gpu_paint_obsolete_legacy_geometry(int mesh_idx);
    // Only complete recovery of the mesh that raised the warning may close it.
    bool               m_gpu_paint_page_display_recovery_notified = false;
    int                m_gpu_paint_page_display_recovery_mesh_idx = -1;
    uint64_t           m_gpu_paint_page_display_recovery_clear_wait_id = 0u;
    void               dismiss_gpu_paint_page_display_recovery_warning(int mesh_idx);
    void               schedule_gpu_paint_page_preparation(int mesh_idx, uint64_t interrupted_not_before_us = 0u);
    void               cancel_gpu_paint_page_preparation(const char* reason, uint64_t* interrupted_not_before_us = nullptr);
    void               advance_gpu_paint_page_preparation();
    void               schedule_gpu_paint_idle_cold_history(int mesh_idx);
    void               cancel_gpu_paint_idle_cold_history(const char* reason);
    void               advance_gpu_paint_idle_cold_history();
    // true: exact Store/candidate installed; pending: reuse the running task.
    bool               consume_gpu_paint_page_preparation(int mesh_idx, bool& pending);
    bool               take_gpu_paint_page_preparation_for_scene(
                           int mesh_idx, GpuPaintPreparedPageCompatibility& prepared);

    // Explicitly drops structural/renderer qualification before a Legacy
    // selector mutation is published. The local owner is cleared only after
    // the project registry has forgotten the exact volume (or has proved that
    // no obligation exists), so registry rejection also rejects the edit.
    // This is a promotion-ladder demotion, not a rollback of the existing
    // explicit-domain Store. When Phase1 has no transient Store, the exact
    // revision/identity tuple is taken from the durable project registry;
    // callers that provide an expected tuple must still match it exactly.
    bool gpu_paint_legacy_edit_allowed(const char* source) const;
    void reject_gpu_paint_legacy_edit_gesture();
    bool               demote_gpu_paint_hierarchy_authority(
                           int mesh_idx, const char* reason,
                           const SurfacePaintRevision* expected_revision = nullptr,
                           const SurfacePaintSparseStructuralIdentity*
                               expected_store_identity = nullptr);
    // P4-W4 Step A commits through the atomic legacy selector candidate and
    // compares its complete CPU mirror hash with the GPU readback candidate.
    // A mismatch blocks later promotion; it never repairs this legacy stroke.

    void               sync_gpu_paint_state_full(int mesh_idx);
    void               sync_gpu_paint_state_dirty(int mesh_idx, const std::vector<int>& dirty_source_facets);
    void               request_selector_render_update(int mesh_idx, const std::vector<int>& dirty_chunks, const std::vector<int>& dirty_source_facets, bool paint_changed, bool has_render_change);
    void               render_gpu_paint_mesh_debug_window() const;
    void               rebuild_paint_bvh();
    void               reset_stroke_chunk_buffers();
    const MeshChunkTree* paint_chunk_tree(int mesh_idx) const;
    float              paint_bvh_query_radius_local(const Transform3d& trafo_matrix, float radius_world) const;
    void               collect_candidate_chunks_for_point(const ProjectedMousePosition& hit, std::vector<int>& out_chunks) const;
    void               collect_candidate_chunks_for_facet(int mesh_idx, int facet_idx, std::vector<int>& out_chunks) const;
    void               collect_candidate_chunks_for_sphere(int mesh_idx, const Vec3f& center, float radius_local, std::vector<int>& out_chunks) const;
    void               collect_candidate_chunks_for_capsule(int mesh_idx, const Vec3f& p0, const Vec3f& p1, float radius_local, std::vector<int>& out_chunks) const;
    bool               consume_selector_changed_chunks(int mesh_idx, bool paint_changed, std::vector<int>& out_chunks, std::vector<int>* out_source_facets = nullptr);
    void               record_candidate_chunks(int mesh_idx, const std::vector<int>& chunk_ids, bool include_query_stats);
    void               mark_paint_chunks_dirty(int mesh_idx, const std::vector<int>& chunk_ids, PaintChunkDirtyFlags flags);
    void               consume_selector_dirty_chunks(int mesh_idx, std::vector<int>& out_chunks, PaintChunkDirtyFlags flags = PaintChunkDirtyFlags());
    void               begin_stroke_profile();
    void               accumulate_gpu_preview_stroke_profile(const GpuPaintStrokeSession& session);
    void               accumulate_selector_stroke_profile(int mesh_idx);
    void               accumulate_raycast_stroke_profile(uint64_t elapsed_us, int hit_mesh_count, bool cache_hit) const;
    void               finish_stroke_profile(const char* event_name, uint64_t commit_us);
    bool               gpu_paint_cursor_hover_motion_preview_active();

    std::vector<std::vector<ProjectedMousePosition>> get_projected_mouse_positions(
        const Vec2d &mouse_position,
        double resolution,
        const std::vector<Transform3d> &trafo_matrices,
        ProjectedMousePositionsProfile* profile = nullptr) const;

    std::vector<ProjectedHeightRange> get_projected_height_range(const Vec2d& mouse_position, double resolution, const std::vector<const ModelVolume*>& part_volumes, const std::vector<Transform3d>& trafo_matrices) const;

    bool is_mesh_point_clipped(const Vec3d& point, const Transform3d& trafo) const;
    void update_raycast_cache(const Vec2d& mouse_position,
                              const Camera& camera,
                              const std::vector<Transform3d>& trafo_matrices) const;

    static std::shared_ptr<GLModel> s_sphere;

    bool m_internal_stack_active = false;
    bool m_schedule_update = false;
    bool m_gpu_paint_context_retry_serializing = false;
    // A Model Undo/Redo may arrive while the prior Store revision's detached
    // compatibility worker still owns the per-mesh producer lane. Keep the
    // already-loaded Model and current Phase-1 authority alive while that
    // worker observes cancellation, then retry reconciliation on a later GUI
    // frame instead of rebuilding/demoting through a transient PendingWork.
    bool m_gpu_paint_history_reconcile_retry_pending = false;
    // Unlike the broader retry flag, this names only an in-flight Page swap.
    bool m_gpu_paint_page_history_navigation_pending = false;
    // render_selector_mesh() queues at most one owner-thread update_data()
    // after every cancelled producer is terminal. request_extra_frame() alone
    // repaints but does not drive GLGizmosManager history reconciliation.
    bool m_gpu_paint_history_reconcile_retry_queued = false;
    Vec2d m_last_mouse_click = Vec2d::Zero();
    Vec2d m_gpu_paint_deferred_mouse_position = Vec2d::Zero();
    bool  m_gpu_paint_deferred_mouse_pending = false;
    bool  m_force_gpu_paint_endpoint_sample = false;
    uint64_t m_paint_stroke_id = 0;
    uint64_t m_paint_drag_event_count = 0;
    bool m_gpu_paint_cursor_hover_motion_active = false;
    // An accepted hierarchy sample may still be behind a zero-timeout GPU
    // publication fence. Keep one coalesced GUI heartbeat alive until the
    // latest accepted serial is visible, even when the mouse stops moving.
    std::unique_ptr<GpuPaintProgressWakeup> m_gpu_paint_live_brush_timer;
    uint64_t m_gpu_paint_live_brush_refresh_us = 0u;
    uint64_t m_gpu_paint_preview_epoch = 0u;
    bool     m_gpu_paint_working_preview_tick_queued = false;
    uint64_t m_gpu_paint_working_preview_tick_stroke_id = 0u;
    uint64_t m_gpu_paint_working_preview_tick_count = 0u;
    mutable bool m_paint_stroke_active = false;
    mutable StrokeProfile m_stroke_profile;
    RenderDataTotals m_stroke_render_baseline;

    // Display preparation follows Working cleanup. Model/undo publication
    // still requires an explicitly acknowledged complete current-value frame.
    GpuPaintFinalizationState m_gpu_paint_finalization_state =
        GpuPaintFinalizationState::Idle;
    bool        m_gpu_paint_finalization_complete_frame_ack = false;
    uint64_t    m_gpu_paint_finalization_stroke_id = 0u;
    uint64_t    m_gpu_paint_finalization_expected_serial = 0u;
    SurfacePaintRevision m_gpu_paint_finalization_display_revision;
    GpuPaintPageSemanticIdentityV2 m_gpu_paint_finalization_display_identity;
    uint64_t    m_gpu_paint_finalization_started_us = 0u;
    uint64_t    m_gpu_paint_finalization_drive_frames = 0u;
    // Every sealed stroke advances GPU work and CPU preparation on a bounded
    // owner-thread continuation. Drag-time input keeps its ordinary render heartbeat;
    // neither path depends on incidental input events for progress.
    bool        m_gpu_paint_finalization_tick_queued = false;
    uint64_t    m_gpu_paint_finalization_tick_count = 0u;
    // Suppresses progress-only redraws, never input/view redraws. The timer
    // owns GL polling/dispatch after mouse-up and CPU receipt polling after GPU
    // completion. Post-commit publication still requires a real frame.
    bool        m_gpu_paint_finalization_background_wait = false;
    mutable uint64_t m_gpu_paint_height_display_route_stroke = 0u;
    mutable uint64_t m_gpu_paint_height_display_route_signature = 0u;
    int         m_gpu_paint_finalization_poll_interval_ms = 1;
    GpuPaintProgressSchedule m_gpu_paint_finalization_schedule;
    uint64_t    m_gpu_paint_finalization_preview_requested_us = 0u;
    uint64_t    m_gpu_paint_finalization_preview_serial = 0u;
    uint64_t    m_gpu_paint_finalization_preview_refresh_requests = 0u;
    uint64_t    m_gpu_paint_finalization_preview_refresh_suppressed = 0u;
    uint64_t    m_gpu_paint_finalization_background_ticks = 0u;
    uint64_t    m_gpu_paint_finalization_background_gpu_ticks = 0u;
    std::unique_ptr<GpuPaintProgressWakeup> m_gpu_paint_finalization_wait_timer;
    bool        m_gpu_paint_finalization_prewarm_wait_logged = false;
    // Stage 3B publishes the independently derived HeightRange page value
    // while private-next continues as a background compatibility projection.
    // Later input remains ordered in the existing pending queue until the
    // structural Store and undo publication reach their atomic boundary.
    bool        m_gpu_paint_finalization_page_candidate_queued = false;
    bool        m_gpu_paint_finalization_page_authority_published = false;
    bool        m_gpu_paint_finalization_page_no_change = false;
    uint64_t    m_gpu_paint_finalization_page_authority_us = 0u;
    int         m_gpu_paint_finalization_mesh_idx = -1;
    Vec3d       m_gpu_paint_finalization_camera_position = Vec3d::Zero();
    std::string m_gpu_paint_finalization_action_name;
    GpuPaintDeferredPainterAction m_gpu_paint_deferred_deactivation;
    // Page-native commits intentionally leave the legacy Model/selector value
    // behind. Until the Stage-2 materializer crosses its explicit barrier,
    // normal gizmo deactivation must remain deferred so Page-only history and
    // its owner cannot be destroyed silently.
    bool        m_gpu_paint_page_legacy_materialization_required = false;
    struct GpuPaintPagePreparationState;
    std::shared_ptr<GpuPaintPagePreparationState> m_gpu_paint_page_preparation;
    struct GpuPaintPagePreparationCadenceState;
    std::shared_ptr<GpuPaintPagePreparationCadenceState> m_gpu_paint_page_preparation_cadence;
    std::shared_ptr<SurfacePaintBackgroundWorkControl> m_gpu_paint_background_work =
        std::make_shared<SurfacePaintBackgroundWorkControl>();
    std::weak_ptr<const void> m_gpu_paint_page_preparation_retiring;
    std::weak_ptr<const void> m_gpu_paint_cold_history_retiring;
    struct GpuPaintBrushHistoryState;
    std::shared_ptr<GpuPaintBrushHistoryState> m_gpu_paint_brush_history;
    struct GpuPaintIdleColdHistoryState;
    std::shared_ptr<GpuPaintIdleColdHistoryState> m_gpu_paint_idle_cold_history;
    struct GpuPaintPageCloseState;
    std::shared_ptr<GpuPaintPageCloseState> m_gpu_paint_page_close;
    // Cancellation does not join a large worker. A replacement close waits
    // for its scratch to retire before starting another Page-to-Store build.
    std::shared_ptr<std::atomic<bool>> m_gpu_paint_page_close_worker_busy =
        std::make_shared<std::atomic<bool>>(false);
    bool        m_gpu_paint_finalization_commit_result = false;
    uint64_t    m_gpu_paint_finalization_authority_commit_us = 0u;
    // Queued GUI callbacks capture this as a weak lifetime token before they
    // capture the non-owning gizmo pointer.
    std::shared_ptr<uint8_t> m_gpu_paint_finalization_lifetime =
        std::make_shared<uint8_t>(0u);
    // Multiple mesh workers may complete in one frame. One queued callback
    // publishes every ready per-volume candidate, avoiding redundant whole
    // Model update passes while preserving the GUI-thread mutation boundary.
    bool m_gpu_paint_compatibility_publish_queued = false;
    // Scoped only around the compatibility worker's CallAfter publication.
    // The concrete painter must publish ready Authority candidates and notify
    // the Model, but it must not serialize unchanged Legacy sibling selectors
    // during this derived-view-only callback. Ordinary user/CPU updates leave
    // this false and retain the complete legacy synchronization path.
    bool m_gpu_paint_compatibility_publication_only = false;
    // Heartbeat callbacks are scoped to one open Phase-1 resource generation.
    // The destructor token above protects the raw pointer lifetime; this scalar
    // additionally invalidates queued work on gizmo close, object switch, or
    // resource rebuild so it cannot address cleared/replaced selectors.
    uint64_t m_gpu_paint_callback_generation = 1u;

    // END GPU Paint integration.

    Button m_button_down = Button::None;
    EState m_old_state = Off; // to be able to see that the gizmo has just been closed (see on_set_state)

    // Both hits and misses are reusable only while the screen ray and scene stay unchanged.
    struct RaycastResult {
        Vec2d mouse_position = Vec2d::Zero();
        int mesh_id = -1;
        Vec3f hit = Vec3f::Zero();
        size_t facet = 0;

        bool valid = false;
        Matrix4d view_projection = Matrix4d::Identity();
        std::array<int, 4> viewport{};
        std::array<double, 4> clipping_plane{};
        std::vector<Transform3d> transforms;
    };
    mutable RaycastResult m_rr;

    // BBS
    struct CutContours
    {
        TriangleMesh mesh;
        GLModel contours;
        double cut_z{ 0.0 };
        Vec3d position{ Vec3d::Zero() };
        Vec3d shift{ Vec3d::Zero() };
        ObjectID object_id;
        int instance_idx{ -1 };
    };
    mutable std::vector<CutContours> m_cut_contours;
    mutable int                      m_volumes_index = 0;
    mutable float       m_cursor_z{0};
    mutable double      m_height_start_z_in_imgui{0};
    mutable bool        m_is_set_height_start_z_by_imgui{false};
    mutable Vec2i32     m_height_start_pos{0, 0};
    mutable float       m_x_for_height_input{-1};
    mutable bool        m_lock_x_for_height_bottom{false};  // Lock X position when adjusting bottom height
    mutable Vec2f       m_height_range_input_all_size;
    mutable bool        m_is_cursor_in_imgui{false};
    mutable bool        m_show_height_range_by_imgui{true};  // Whether to show height range via ImGui
    BoundingBoxf3 bounding_box() const;
    void update_contours(int i, const TriangleMesh& vol_mesh, float cursor_z, float max_z, float min_z, bool update_height_start_pos) const;
    Vec2i                            _3d_to_mouse(Vec3d pos_in_3d, const Camera& camera) const;
protected:
    void on_set_state() override;
    virtual void on_opening() = 0;
    virtual void on_shutdown() = 0;
    virtual PainterGizmoType get_painter_type() const = 0;
    bool enqueue_gpu_region_operation(GpuPaintOperationKind kind, int mesh_idx,
        const Vec3f& hit = Vec3f::Zero(), int facet = 0, uint32_t target = 0);
    // Capture the exact pre-reset Model value, then retire GPU paint state.
    bool prepare_gpu_paint_legacy_reset_snapshot();
    void clear_gpu_paint_after_legacy_reset();
    // Keep each concrete painter on the same Authority/Legacy Model boundary:
    // publish a ready compatibility value, retain a deferred Store, or publish
    // a genuine Legacy selector edit only after demoting GPU authority.
    bool update_gpu_paint_model_annotation(
        int mesh_idx, ModelVolume& volume,
        FacetsAnnotation& annotation);

    bool on_is_activable() const override;
    bool on_is_selectable() const override;
    void on_load(cereal::BinaryInputArchive& ar) override;
    void on_save(cereal::BinaryOutputArchive& ar) const override {}
    CommonGizmosDataID on_get_requirements() const override;
    bool wants_enter_leave_snapshots() const override { return true; }

    virtual wxString handle_snapshot_action_name(bool shift_down, Button button_down) const = 0;
    bool             is_mouse_hit_in_imgui(const Vec2d& mouse) const;
    friend class ::Slic3r::GUI::GLGizmoMmuSegmentation;
    mutable Vec2i m_imgui_start_pos{0, 0};
    mutable Vec2i m_imgui_end_pos{0, 0};
};


} // namespace Slic3r::GUI

#endif // slic3r_GLGizmoPainterBase_hpp_
