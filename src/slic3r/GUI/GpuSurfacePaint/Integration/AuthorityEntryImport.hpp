#ifndef slic3r_GpuPaintAuthorityEntryImport_hpp_
#define slic3r_GpuPaintAuthorityEntryImport_hpp_

#include "AuthorityReloadImport.hpp"
#include "../Authority/AuthorityProjectRegistry.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintLegacyApprox.hpp"
#include <atomic>
#include <memory>

namespace Slic3r::GUI {

// One CPU producer globally, including cancelled producers until their frozen
// input/result is released. Waiting tickets contain no annotation copy.
class GpuPaintAuthorityEntryImport {
public:
    GpuPaintAuthorityEntryImport(const GpuPaintAuthorityModelVolumeKey& key,
        const GpuPaintAuthorityReloadImportRequest& request,
        uint64_t annotation_timestamp, uint64_t annotation_token);
    // Explicit GUI conversion transaction: produces a new candidate value,
    // never an equivalence receipt for the source annotation.
    GpuPaintAuthorityEntryImport(const GpuPaintAuthorityModelVolumeKey& key,
        const SurfacePaintRevision& revision, uint64_t annotation_timestamp,
        uint64_t annotation_token, std::shared_ptr<const TriangleMesh> mesh,
        const Transform3d& metric);
    // Exact CPU recovery uses the same single producer lane as GPU import.
    GpuPaintAuthorityEntryImport(const GpuPaintAuthorityModelVolumeKey& key,
        const SurfacePaintRevision& revision, uint64_t annotation_timestamp,
        uint64_t annotation_token, std::shared_ptr<const TriangleMesh> mesh,
        uint32_t max_state, uint64_t gpu_headroom_bytes);
    ~GpuPaintAuthorityEntryImport();
    GpuPaintAuthorityEntryImport(const GpuPaintAuthorityEntryImport&) = delete;
    GpuPaintAuthorityEntryImport& operator=(const GpuPaintAuthorityEntryImport&) = delete;
    bool matches(const GpuPaintAuthorityModelVolumeKey& key,
        const SurfacePaintRevision& revision, uint64_t annotation_timestamp) const;
    uint64_t annotation_token() const;
    // Owner-thread only. Copies immutable input only after acquiring the slot.
    // False means waiting/running, true means a terminal result can be consumed.
    bool advance(const TriangleSelector::TriangleSplittingData& annotation);
    void take(GpuPaintSparseHierarchyStoreOwner& owner, GpuPaintAuthorityReloadImportReport& report);
    bool is_legacy_conversion() const noexcept;
    bool is_cpu_recovery() const noexcept;
    std::shared_ptr<TriangleSelector> take_cpu_selector();
    bool conversion_source_matches(const std::shared_ptr<const TriangleMesh>& mesh,
        const Transform3d& metric) const noexcept;
    SurfacePaintLegacyApprox::Result take_conversion();
    void cancel() noexcept;
    size_t completed_roots() const noexcept;
    size_t total_roots() const noexcept;
    bool validating_conversion() const noexcept;
    uint64_t processed_nodes() const noexcept;
    // Cancellation retains the global lane until frozen input, candidate and
    // private worker allocations have retired. GUI recovery polls this gate.
    static bool worker_pending() noexcept;
private:
    bool advance_legacy_conversion(const TriangleSelector::TriangleSplittingData& annotation);
    bool advance_cpu_recovery(const TriangleSelector::TriangleSplittingData& annotation);
    struct State;
    std::shared_ptr<State> m_state;
};
} // namespace Slic3r::GUI
#endif
