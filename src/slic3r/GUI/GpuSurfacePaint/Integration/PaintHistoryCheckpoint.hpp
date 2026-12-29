#pragma once

#include "slic3r/Utils/UndoRedo.hpp"
#include "libslic3r/ModelVolume.hpp"

namespace Slic3r::GUI {

// Charge shared immutable blocks to their newest surviving reference.
std::vector<size_t> gpu_paint_checkpoint_costs(
    const std::vector<std::shared_ptr<const class GpuPaintCanonicalStoreValue>>& values);

// Removing the redo branch can remove the newest owner of shared blocks.
void reaccount_gpu_paint_history(const std::vector<UndoRedo::Snapshot>& snapshots);

// Called after compaction, before application history memory accounting.
void seal_gpu_paint_history(const std::vector<UndoRedo::Snapshot>& snapshots, size_t first,
                            const std::vector<size_t>& conversion_boundaries);

// Only the affected parts need an overlay. The application snapshot
// still supplies the complete project, configuration, and other paint channels.
struct GpuPaintHistoryCheckpoint {
    struct Part {
        uint64_t volume;
        std::weak_ptr<const TriangleMesh> mesh;
        std::shared_ptr<const GpuPaintCanonicalStoreValue> value;
    };
    SurfacePaintAnnotationTarget target;
    uint64_t project, object;
    size_t time;
    size_t option_successor = 0;
    std::vector<Part> parts;

    bool add_part(uint64_t volume, const std::shared_ptr<const TriangleMesh>& mesh,
                  const std::shared_ptr<const GpuPaintCanonicalStoreValue>& value);
};

// Prepared before the stack moves. The source copy is only needed on a
// rejected boundary when the source itself had an overlay.
class GpuPaintHistoryRestore {
public:
    bool prepare(const Model& model, const UndoRedo::Snapshot& source, const UndoRedo::Snapshot& target);
    bool apply(Model& model, size_t time);
    bool rollback(Model& model);
private:
    struct Encoded {
        TriangleSelector::TriangleSplittingData data;
        std::shared_ptr<const void> lease;
        uint64_t token = 0;
    };
    std::shared_ptr<const GpuPaintHistoryCheckpoint> m_source, m_target;
    std::vector<Encoded> m_encoded;
    std::vector<std::unique_ptr<FacetsAnnotation>> m_rollback;
};

} // namespace Slic3r::GUI
