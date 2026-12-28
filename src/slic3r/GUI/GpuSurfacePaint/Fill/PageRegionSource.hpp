#pragma once

#include "../Rendering/MeshResources.hpp"
#include "../Rendering/PagedStoreResidency.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include <algorithm>
#include <stdexcept>

namespace Slic3r::GUI::PageFill {

inline void page_host_memory_checkpoint()
{
    const auto stats = surface_paint_host_memory().stats();
    const auto budget = surface_paint_select_host_memory_budget(surface_paint_query_host_memory(), stats.used_bytes);
    if (budget.headroom_bytes < 65536u || stats.used_bytes >= std::min(stats.limit_bytes, budget.limit_bytes))
        throw std::runtime_error("Page query low Host memory");
}

// Immutable source cohort shared by hover and seed-independent region tools.
// Capturing it borrows existing geometry/Page owners and never expands a selector.
struct PageRegionSource {
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    std::shared_ptr<const TriangleMesh> geometry;
    std::shared_ptr<const SurfacePaintFacetTopology> topology;
    GpuPaintCanonicalPageBaseline baseline;
    GpuPaintCanonicalPageHistorySnapshot history;
    uint64_t mesh_revision = 0;

    static void check(const void* pointer)
    {
        const auto& input = *static_cast<const PageRegionSource*>(pointer);
        const auto current = input.owner->current_page_baseline();
        if (!input.owner->page_history_snapshot_is_current(input.history) ||
            current.receipt != input.baseline.receipt || current.archive != input.baseline.archive ||
            current.revision != input.baseline.revision)
            throw std::runtime_error("Page query source/history changed");
    }

    bool matches(const GpuPaintMeshResources& resources,
        const std::shared_ptr<const TriangleMesh>& mesh,
        const std::shared_ptr<const SurfacePaintFacetTopology>& links) const
    {
        if (!resources.paged_store_residency || geometry != mesh || topology != links ||
            mesh_revision != resources.mesh_revision || resources.paged_store_residency->canonical_store_owner() != owner)
            return false;
        const auto current = owner->current_page_baseline();
        return current.receipt == baseline.receipt && current.archive == baseline.archive &&
            current.revision == baseline.revision && owner->page_history_snapshot_is_current(history);
    }

    // Completed logical members survive only the archive writer's exact storage-only proof.
    std::shared_ptr<PageRegionSource> rebind_exact_cold() const
    {
        if(!owner || !baseline.valid() || !baseline.archive || !baseline.receipt)return {};
        const auto current=owner->current_page_baseline();
        if(!current.valid() || !current.archive || !current.receipt ||
           current.revision!=baseline.revision || current.semantic_identity!=baseline.semantic_identity ||
           current.root_count!=baseline.root_count || current.default_state!=baseline.default_state ||
           current.canonical_source!=baseline.canonical_source || current.page_authority!=baseline.page_authority ||
           current.cpu_store_fallback_available!=baseline.cpu_store_fallback_available ||
           current.compatibility_identity_available!=baseline.compatibility_identity_available ||
           (current.compatibility_identity_available && current.compatibility_identity!=baseline.compatibility_identity) ||
           current.receipt->page_semantic_tree()!=baseline.receipt->page_semantic_tree() ||
           !current.archive->verified_exact_cold_rebind_of(baseline.archive))return {};
        page_host_memory_checkpoint();
        auto fresh=std::make_shared<PageRegionSource>();
        fresh->owner=owner;fresh->geometry=geometry;fresh->topology=topology;
        fresh->mesh_revision=mesh_revision;fresh->baseline=current;
        if(owner->capture_page_history_snapshot(owner->current(),fresh->history)!=
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared ||
            fresh->history.values().capacity()*sizeof(std::shared_ptr<const GpuPaintCanonicalStoreValue>)>65536u)return {};
        check(fresh.get());return fresh;
    }

    static std::shared_ptr<PageRegionSource> capture(const GpuPaintMeshResources& resources,
        const std::shared_ptr<const TriangleMesh>& mesh,
        const std::shared_ptr<const SurfacePaintFacetTopology>& links)
    {
        page_host_memory_checkpoint();
        if (!mesh || !links || links->facet_count() != resources.source_facet_count ||
            mesh->its.indices.size() != resources.source_facet_count || !resources.paged_store_residency)
            throw std::runtime_error("Page query immutable geometry/topology unavailable");
        auto input = std::make_shared<PageRegionSource>();
        input->owner = resources.paged_store_residency->canonical_store_owner();
        if (!input->owner) throw std::runtime_error("Page query authority unavailable");
        input->baseline = input->owner->current_page_baseline();
        if (!input->baseline.valid() || !input->baseline.archive ||
            input->owner->capture_page_history_snapshot(input->owner->current(), input->history) !=
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared ||
            input->history.values().capacity() * sizeof(std::shared_ptr<const GpuPaintCanonicalStoreValue>) > 65536u)
            throw std::runtime_error("Page query source/history unavailable");
        input->geometry = mesh;
        input->topology = links;
        input->mesh_revision = resources.mesh_revision;
        check(input.get());
        return input;
    }
};

} // namespace Slic3r::GUI::PageFill
