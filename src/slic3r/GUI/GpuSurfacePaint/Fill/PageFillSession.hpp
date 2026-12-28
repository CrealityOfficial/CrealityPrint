#pragma once

#include "SelectionMode.hpp"
#include "SmartFillParameters.hpp"
#include "CpuPageContour.hpp"
#include "libslic3r/Point.hpp"
#include <cstdint>
#include <memory>
#include <array>

namespace Slic3r {
class TriangleMesh;
class SurfacePaintFacetTopology;
namespace GUI {
struct Camera;
struct GpuPaintMeshResources;
struct GpuPaintQueuedStroke;
struct GpuPaintRegionEdit;
class GpuPaintCanonicalStoreOwner;
class GpuPaintCanonicalPageReceipt;
class GpuPaintCanonicalPageHistorySnapshot;
class GpuPaintWorkingPageArchive;
namespace PageFill {
namespace cpu_sparse { struct Selection; }

enum class FillStatus { Unhandled, Pending, Ready, Rejected };
enum class HoverStatus { Inactive, Pending, Ready, Rejected };
enum class ContourRetirement { Ready, Pending, Rejected };

struct Observation {
    HoverStatus status = HoverStatus::Inactive;
    SelectionMode selection_mode = SelectionMode::Connected;
    int mesh = -1;
    uint32_t facet = UINT32_MAX;
    uint64_t request = 0, selected = 0, edges = 0, draws = 0;
    uint64_t commit_revision = 0, mesh_revision = 0, parameter_generation = 0;
    uint64_t cache_builds = 0, cache_queries = 0, cache_bytes = 0, host_peak_bytes = 0;
    uint64_t page_reads = 0, fill_completed = 0, fill_samples = 0, fill_queries = 0;
    uint64_t contour_bytes = 0, completed_selection_reuses = 0;
    double last_reuse_lookup_us = 0;
    uint64_t raw_edges = 0, contour_data_bytes = 0, contour_chunks = 0;
    uint64_t fill_reused = 0, fill_handoff_bytes = 0, fill_host_peak_bytes = 0, fill_page_reads = 0;
    bool contour_retirement_pending = false;
    bool selection_ready = false;
    double selection_ms = 0, first_draw_ms = 0, fill_elapsed_ms = 0;
    double contour_compaction_ms = 0;
    // CPU call durations and a monotonic GL submission timestamp, not presentation.
    double upload_cpu_ms = 0, draw_submit_cpu_ms = 0;
    uint64_t first_draw_us = 0;
    std::array<char, 512> error{};
};

// Borrowed only during an already completed request's draw callback. An
// observer may retain immutable owners, never the Selection or these references.
// Its observation.facet, seed and hit describe the submitted query together;
// PageFillSession::observation().facet continues to describe the latest cursor.
struct DrawView {
    const Observation& observation;
    const cpu_sparse::Selection& selection;
    std::shared_ptr<const TriangleMesh> geometry;
    std::shared_ptr<const SurfacePaintFacetTopology> topology;
    std::shared_ptr<const GpuPaintCanonicalStoreOwner> owner;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt;
    std::shared_ptr<const GpuPaintWorkingPageArchive> archive;
    const GpuPaintCanonicalPageHistorySnapshot& history;
    std::array<uint32_t, 4> seed, physical_seed;
    uint32_t material;
    Vec3f hit;
    float angle;
    double clip_ratio;
    bool clip_active;
    Vec4f clip_plane;
    Matrix4f view_model, projection;
    std::array<int, 4> viewport;
    uint32_t contour_buffer, position_buffer, index_buffer;
    std::array<uint32_t,ContourLimits::max_chunks> contour_buffers{};
    size_t contour_buffer_count = 0;
};

class DrawObserver {
public:
    virtual ~DrawObserver() = default;
    // Diagnostic observers may substitute a reference contour for one frame.
    // true suppresses the production draw and its receipt; it is not a
    // production latency or independent membership proof. Errors belong to
    // the observer report. Authority remains read-only.
    virtual bool before_draw(const DrawView&) noexcept = 0;
    virtual void after_draw(const DrawView&) noexcept = 0;
    virtual void cancel() noexcept = 0;
};

// Owned by one painter. Call on its GL thread; immutable Page queries run on
// the private worker and never materialize a TriangleSelector.
class PageFillSession {
public:
    PageFillSession();
    ~PageFillSession();
    PageFillSession(const PageFillSession&) = delete;
    PageFillSession& operator=(const PageFillSession&) = delete;

    static bool supported(const GpuPaintMeshResources* resources) noexcept;
    void move(int mesh, uint32_t facet, const Vec3f& hit);
    void render(int mesh, const GpuPaintMeshResources* resources,
        const std::shared_ptr<const TriangleMesh>& geometry,
        const std::shared_ptr<const SurfacePaintFacetTopology>& topology,
        const Transform3d& transform, const Vec4f& clip, float angle,
        double clip_ratio, bool eligible, const Camera& camera,
        SelectionMode mode = SelectionMode::Connected,
        const SmartFillParameters& smart_fill = {});
    bool pending() const noexcept;
    Observation observation() const;
    bool observe_draw(uint64_t request, std::shared_ptr<DrawObserver> observer) noexcept;
    // Share complete members before cancellation, including pending/failed display.
    // Failure merely leaves the ordinary bounded recomputation path in place.
    void prepare_fill(const std::shared_ptr<GpuPaintQueuedStroke>& stroke) noexcept;
    void cancel() noexcept;
    // GL owner thread, zero-time fence poll. New GPU work waits for Ready.
    ContourRetirement poll_contour_retirement() noexcept;
    void cancel_fill() noexcept;
    void release() noexcept;
    // Read-only incremental Triangle feedback; null input polls cancellation.
    bool update_triangle_preview(const std::shared_ptr<GpuPaintQueuedStroke>& stroke,
        const GpuPaintMeshResources& resources,
        const std::shared_ptr<const TriangleMesh>& geometry,
        const std::shared_ptr<const SurfacePaintFacetTopology>& topology, size_t budget);
    FillStatus resolve_fill(const std::shared_ptr<GpuPaintQueuedStroke>& stroke,
        const GpuPaintMeshResources& resources,
        const std::shared_ptr<const TriangleMesh>& geometry,
        const std::shared_ptr<const SurfacePaintFacetTopology>& topology,
        std::shared_ptr<GpuPaintRegionEdit>& output);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace PageFill
} // namespace GUI
} // namespace Slic3r
