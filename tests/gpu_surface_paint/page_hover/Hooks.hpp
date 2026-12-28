#ifndef GPU_PAINT_PAGE_HOVER_TEST_HOOKS_HPP
#define GPU_PAINT_PAGE_HOVER_TEST_HOOKS_HPP
#include "libslic3r/Point.hpp"
#include <nlohmann/json.hpp>
#include <array>
#include <memory>
#include <string>
#include <vector>
namespace Slic3r { class TriangleMesh; class SurfacePaintFacetTopology; namespace GUI {
struct GpuPaintMeshResources;
struct GpuPaintQueuedStroke;
struct GpuPaintRegionEdit;
namespace PageHoverTest {
// Delay delivery only; the real cold-history worker still runs. Explicit GUI
// tests use this to cancel at a deterministic prepublication boundary.
inline bool& hold_page_region_edit_delivery_for_test() noexcept
{
    static bool hold = false;
    return hold;
}
// Owner-thread hooks: trigger the real idle migration earlier and hold only its publication.
inline uint64_t& idle_cold_raw_trigger_for_test() noexcept
{
    static uint64_t bytes = 0;
    return bytes;
}
inline bool& hold_idle_cold_adoption_for_test() noexcept
{
    static bool hold = false;
    return hold;
}
inline bool& hold_brush_history_delivery_for_test() noexcept
{
    static bool hold = false;
    return hold;
}
inline bool& fail_brush_history_input_retention_for_test() noexcept
{
    static bool fail = false;
    return fail;
}
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
// Scoped to the test driver's synchronous CPU toolbar action.
inline thread_local bool fail_cpu_selector_allocation = false;

// One synchronous Undo/Redo target in the requesting painter and project.
struct HistoryAnnotationProbe {
    const void* painter = nullptr;
    uint64_t project = 0;
    size_t source = 0;
    bool matches(const void* current, uint64_t project_id, size_t time) const noexcept {
        return painter && painter == current && project == project_id && source == time;
    }
};
inline HistoryAnnotationProbe& history_annotation_for_test() noexcept {
    static HistoryAnnotationProbe probe;
    return probe;
}
#endif
// Owner-thread, one-shot allocation failure. Armed only by the explicit GUI
// test command; consuming it exercises the production bad_alloc catch path.
inline bool queue_owner_allocation_failure_for_test(bool arm = false) noexcept
{
    static bool pending = false;
    const bool consume = pending && !arm;
    pending = arm;
    return consume;
}
enum class QueueFailurePoint { None, BeforeCommit, AfterPublication };
struct QueueFailureProbe {
    QueueFailurePoint point = QueueFailurePoint::None;
    std::array<char, 512> detail{};
};
inline QueueFailureProbe& queue_failure_for_test() noexcept {
    static QueueFailureProbe probe;
    return probe;
}

enum class FillStatus { Unhandled, Pending, Ready, Rejected };
FillStatus resolve_fill(const void* painter,const std::shared_ptr<GpuPaintQueuedStroke>& stroke,
    const GpuPaintMeshResources& resource,const std::shared_ptr<const TriangleMesh>& geometry,
    const std::shared_ptr<const SurfacePaintFacetTopology>& topology,std::shared_ptr<GpuPaintRegionEdit>& output);
void cancel_fill(const void* painter) noexcept;
bool exact_compact_current(const GpuPaintMeshResources&) noexcept;
bool enabled() noexcept;
bool cpu_page_predicates_enabled() noexcept;
bool parent_page_reuse_enabled() noexcept;
bool set_parent_page_reuse_for_native_test(bool enabled) noexcept;
uint64_t parent_page_reuse_hits() noexcept;
void note_parent_page_reuse() noexcept;
bool native_parent_page_cache_test_enabled() noexcept;
bool set_native_parent_page_cache_test(bool enabled) noexcept;
bool pending() noexcept;
bool move(const void* painter, int mesh, uint32_t facet, const Vec3f& hit);
bool render(const void* painter, int mesh, const GpuPaintMeshResources* resources,
    const TriangleMesh& geometry, const std::vector<Vec3i32>& neighbors,
    const Transform3d& transform, const Vec4f& clip, bool eligible,
    const std::shared_ptr<const SurfacePaintFacetTopology>& topology = {},
    const std::shared_ptr<const TriangleMesh>& geometry_owner = {}, float angle_degrees = -1.f, double clip_ratio = 0.);
void cancel(const void* painter);
void release(const void* painter) noexcept;
nlohmann::json command(const nlohmann::json& request, const GpuPaintMeshResources* source=nullptr);
nlohmann::json advance_block_window(const GpuPaintMeshResources& source,const TriangleMesh& mesh,
    const SurfacePaintFacetTopology& neighbors);
nlohmann::json run_native_component(const nlohmann::json& config,const GpuPaintMeshResources& source,
    const TriangleMesh& mesh,const SurfacePaintFacetTopology& neighbors);
nlohmann::json run_native_group_census(const nlohmann::json& config,const GpuPaintMeshResources& source,
    const TriangleMesh& mesh,const SurfacePaintFacetTopology& neighbors);
nlohmann::json run_native_complete_groups(const nlohmann::json& config,const GpuPaintMeshResources& source,
    const TriangleMesh& mesh,const SurfacePaintFacetTopology& neighbors);
nlohmann::json run_native_cpu_sparse(const nlohmann::json& config,const GpuPaintMeshResources& source,
    const TriangleMesh& mesh,const SurfacePaintFacetTopology& neighbors);
nlohmann::json cpu_sparse_core_self_test();
nlohmann::json cpu_sparse_core_fixture(const nlohmann::json& fixture);
nlohmann::json cpu_sparse_gpu_self_test(const std::string& shader_directory);
}
}}
#endif
