#pragma once

#include "PageFillSession.hpp"
#include <vector>

namespace Slic3r::GUI::PageFill {

struct GapObservation {
    HoverStatus status = HoverStatus::Inactive;
    float threshold = 0.f;
    uint64_t request = 0, source_commit_revision = 0;
    uint64_t analysis_builds = 0, analysis_reuses = 0, scanned_roots = 0;
    uint64_t small_components = 0, candidate_cells = 0, host_peak_bytes = 0, page_reads = 0;
    uint64_t preview_bytes = 0, preview_draws = 0, preview_generation = 0;
    double analysis_ms = 0, plan_ms = 0;
    std::array<char, 512> error{};
};

// One global, versioned derivative per painter. It owns no mutable paint and
// hands the same completed per-cell targets to preview and RegionCells.
class PageGapSession {
public:
    PageGapSession();
    ~PageGapSession();
    PageGapSession(const PageGapSession&) = delete;
    PageGapSession& operator=(const PageGapSession&) = delete;

    void update(GpuPaintMeshResources* resources,
        const std::shared_ptr<const TriangleMesh>& geometry,
        const std::shared_ptr<const SurfacePaintFacetTopology>& topology,
        const std::shared_ptr<const std::vector<Vec3i32>>& neighbors,
        const Transform3d& transform, float threshold, bool eligible);
    FillStatus resolve_gap(const std::shared_ptr<GpuPaintQueuedStroke>& stroke,
        const GpuPaintMeshResources& resources,
        const std::shared_ptr<const TriangleMesh>& geometry,
        const std::shared_ptr<const SurfacePaintFacetTopology>& topology,
        const std::shared_ptr<const std::vector<Vec3i32>>& neighbors,
        std::shared_ptr<GpuPaintRegionEdit>& output);
    bool pending() const noexcept;
    bool ready(float threshold) const noexcept;
    GapObservation observation() const;
    void deactivate() noexcept;
    ContourRetirement poll_retirement() noexcept;
    void release() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace Slic3r::GUI::PageFill
