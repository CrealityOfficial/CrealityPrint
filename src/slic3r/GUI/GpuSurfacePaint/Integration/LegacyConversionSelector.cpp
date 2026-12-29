#include "LegacyConversionSelector.hpp"
#include "libslic3r/TriangleSelectorPreparation.hpp"
#include "EntryPreparationPolicy.hpp"
#include "../Authority/SparseHierarchyStoreBridge.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"

#include <limits>
#include <utility>

namespace Slic3r::GUI {
namespace {
struct SelectorReservation {
    std::shared_ptr<const TriangleMesh> mesh;
    const size_t bytes;
    SelectorReservation(std::shared_ptr<const TriangleMesh> source, size_t charge)
        : mesh(std::move(source)), bytes(charge)
    { surface_paint_host_memory().acquire(bytes, SurfacePaintHostMemoryKind::Scratch); }
    ~SelectorReservation()
    { surface_paint_host_memory().release(bytes, SurfacePaintHostMemoryKind::Scratch); }
};

struct PreparedSelectorDelete {
    std::shared_ptr<SelectorReservation> reservation;
    void operator()(TriangleSelector* value) noexcept
    {
        delete value;
        reservation.reset();
    }
};

bool memory_current()
{
    gpu_paint_refresh_host_memory_budget("legacy_conversion_selector_checkpoint", 0u);
    const auto ledger = surface_paint_host_memory().stats();
    const auto current = surface_paint_select_host_memory_budget(surface_paint_query_host_memory(), ledger.used_bytes);
    return ledger.used_bytes < (std::min)(ledger.limit_bytes, current.limit_bytes);
}

struct StoredLease {
    explicit StoredLease(std::shared_ptr<SelectorReservation> value) : reservation(std::move(value)) {}
    std::shared_ptr<SelectorReservation> reservation;
};

// Reverse base destruction frees GUI/selector arrays before releasing the
// reservation. The prepared shell and its geometry are released after the swap.
class OriginalSelector final : private StoredLease, public TriangleSelectorPatch {
public:
    OriginalSelector(const TriangleSelectorGUI& source, std::shared_ptr<SelectorReservation> value)
        : StoredLease(std::move(value)), TriangleSelectorPatch(source, source.gpu_paint_palette(),
              TriangleSelector::SourceGeometryMode::DeferredGpuEntry) {}
};
}

std::shared_ptr<TriangleSelector> gpu_paint_prepare_legacy_conversion_selector(
    std::shared_ptr<const TriangleMesh> mesh,
    const TriangleSelector::TriangleSplittingData& original,
    uint32_t max_state, const char*& reason, uint64_t gpu_headroom_bytes,
    bool asynchronous_recovery, const std::function<bool()>& cancelled) noexcept
{
    reason = "invalid_input";
    if (!mesh || mesh->its.indices.empty() ||
        mesh->its.indices.size() > size_t((std::numeric_limits<int>::max)()) ||
        mesh->its.vertices.size() > size_t((std::numeric_limits<int>::max)()) ||
        original.bitstream.size() > size_t((std::numeric_limits<int>::max)()) ||
        max_state > uint32_t(EnforcerBlockerType::ExtruderMax)) return {};
    try {
        gpu_paint_refresh_host_memory_budget("legacy_conversion_selector_prepare", 0u);
        const auto plan = gpu_paint_plan_entry_fallback(surface_paint_query_host_memory(),
            surface_paint_host_memory().stats(), mesh->its.indices.size(), mesh->its.vertices.size(),
            original.bitstream.size() / 4u, gpu_headroom_bytes, asynchronous_recovery, asynchronous_recovery);
        reason = "host_or_gpu_budget";
        if (!plan.admitted || plan.host_bytes > uint64_t((std::numeric_limits<size_t>::max)())) return {};
        reason = "cancelled";
        if (cancelled && cancelled()) return {};
        TriangleSelectorPreparationScope preparation(cancelled);
        auto reservation = std::make_shared<SelectorReservation>(mesh, size_t(plan.host_bytes));
        auto prepared = std::shared_ptr<TriangleSelector>(new TriangleSelector(*mesh, 0.2f),
            PreparedSelectorDelete{std::move(reservation)});
        reason = "cancelled";
        if (cancelled && cancelled()) return {};
        reason = "low_memory";
        if (!memory_current()) return {};
        reason = "invalid_annotation";
        // Use the existing full-stream validator before the historical eager
        // decoder, whose bit reader assumes valid lengths and mappings.
        if (!original.triangles_to_split.empty()) {
            if (!prepared->defer_deserialize(original, EnforcerBlockerType(max_state))) return {};
            prepared->ensure_state_materialized();
        }
        reason = "cancelled";
        if (cancelled && cancelled()) return {};
        reason = "low_memory";
        if (!memory_current()) return {};
        reason = "annotation_not_exact";
        if (prepared->has_deferred_state() || prepared->source_geometry_deferred() ||
            prepared->serialize() != original) return {};
        reason = "low_memory";
        if (!memory_current()) return {};
        reason = "ready";
        return prepared;
    } catch (const TriangleSelectorPreparationCancelled&) {
        reason = "cancelled";
    } catch (const std::bad_alloc&) {
        reason = "allocation_or_host_budget";
    } catch (...) {
        reason = "selector_preparation_failed";
    }
    return {};
}

bool gpu_paint_install_legacy_conversion_selector(
    std::unique_ptr<TriangleSelectorGUI>& live,
    const std::shared_ptr<const TriangleMesh>& mesh,
    std::shared_ptr<TriangleSelector> prepared) noexcept
{
    const auto* deleter = std::get_deleter<PreparedSelectorDelete>(prepared);
    if (!live || !mesh || !prepared || !deleter || !deleter->reservation ||
        deleter->reservation->mesh != mesh || deleter->reservation->mesh.owner_before(mesh) ||
        mesh.owner_before(deleter->reservation->mesh) || prepared->has_deferred_state() ||
        prepared->source_geometry_deferred() || !live->can_replace_mutable_state_from(*prepared)) return false;
    try {
        if (!memory_current()) return false;
        std::unique_ptr<TriangleSelectorGUI> candidate = std::make_unique<OriginalSelector>(*live, deleter->reservation);
        candidate->set_gpu_fill_mesh_owner(mesh);
        candidate->set_gpu_fill_enabled(false);
        candidate->set_wireframe_needed(true);
        candidate->request_update_render_data();
        if (!candidate->replace_mutable_state_from(*prepared)) return false;
        live.swap(candidate);
        return true;
    } catch (...) {
        return false;
    }
}
}
