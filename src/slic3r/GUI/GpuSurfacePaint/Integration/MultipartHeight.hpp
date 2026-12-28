#pragma once

#include "StrokeQueue.hpp"
#include "../Authority/CanonicalPageBatch.hpp"
#include "../Operations/HeightRange.hpp"

namespace Slic3r::GUI {

// One hit supplies the height for every model part of the selected instance.
// The parent retains the ordered gesture, including gaps. Only the current
// part owns projected samples and Working scratch. Earlier parts retain a
// verified Page value and private display, never a second Working runtime.
struct GpuPaintMultipartHeight {
    struct Part {
        uint64_t volume_id = 0, mesh_revision = 0;
        Transform3d transform = Transform3d::Identity();
        TriangleSelector::ClippingPlane clipping;
        double low = 0., high = 0.;
        std::shared_ptr<GpuPaintPagedStoreResidency> display;

        bool intersects(double lower, double height) const {
            // In the height builder guard * quantum < target / 2 and target
            // is capped at 0.1 mm. Reject only provably disjoint intervals.
            constexpr double padding = kGpuPaintHeightRangeTolerance + 0.05;
            return lower <= high + padding && lower + height >= low - padding;
        }

        GpuPaintStrokeBrushSample project(const GpuPaintStrokeBrushSample& sample, double lower) const {
            auto local = sample;
            // Height classification depends only on dot(rowZ, local point).
            // Use its largest coefficient to avoid amplifying small scales.
            const auto row = transform.linear().row(2);
            Eigen::Index axis;
            row.cwiseAbs().maxCoeff(&axis);
            local.p0.setZero();
            local.p0[axis] = float((lower - transform.translation().z()) / row[axis]);
            local.p1 = local.p0;
            local.dir = Vec3f::UnitZ();
            local.facet_hint = 0;
            local.seed_cell_id = 0;
            local.clipping = clipping;
            return local;
        }
    };
    uint64_t instance_id = 0;
    std::vector<Part> parts;
    // Display-only union relative to the hit part's translation. The exact
    // GPU executor always uses the original, ordered samples.
    GpuPaintHeightRangePreview preview;
    size_t index = 0;
    std::unique_ptr<GpuPaintQueuedStroke> job;
    GpuPaintCanonicalPageBatch batch;
    std::vector<uint64_t> changed;
    std::string action;
    uint64_t gpu_samples = 0, gpu_fallbacks = 0;
    bool taking_snapshot = false;

    void reset_execution() {
        for (auto& part : parts) part.display.reset();
        index = 0;
        job.reset();
        batch = {};
        changed.clear();
        action.clear();
        gpu_samples = gpu_fallbacks = 0;
        taking_snapshot = false;
    }

    static double lower_z(const GpuPaintQueuedStroke& input, const GpuPaintStrokeBrushSample& sample) {
        return (input.transform * sample.p0.cast<double>()).z();
    }

    static bool previews(const GpuPaintQueuedStroke& input, int mesh, uint64_t revision) {
        if (!input.multipart) return mesh == input.mesh_idx && revision == input.mesh_revision;
        return size_t(mesh) < input.multipart->parts.size() &&
            input.multipart->parts[mesh].mesh_revision == revision;
    }
};

} // namespace Slic3r::GUI
