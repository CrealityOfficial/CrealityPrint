#include "slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>

using namespace Slic3r::GUI;

static void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

int main()
{
    try {
        GpuPaintHierarchyLookupFaultQuery query;
        const auto begin = [&](uint64_t publication, uint64_t revision, uint64_t hash) {
            return gpu_paint_hierarchy_fault_probe_should_begin(query, publication, revision, hash);
        };
        require(begin(1u, 6u, 42u), "A fresh immutable value must be checked");
        query.publication_serial = 1u;
        query.working_revision = 6u;
        query.logical_hash = 42u;
        query.active = true;
        require(!begin(1u, 7u, 43u), "An active GL query cannot be replaced by a new value");
        query.active = false;
        query.pending = true;
        query.segment_count = 3u;
        query.segments_ended = 2u;
        require(!begin(1u, 7u, 43u), "A partial paired probe cannot be overwritten");
        query.segments_ended = query.segment_count;
        require(!begin(1u, 7u, 43u), "Ended GPU work remains pending until polled");
        query.pending = false;
        query.completed = true;
        require(!begin(1u, 6u, 42u), "An exact completed value is not probed every frame");
        require(begin(1u, 7u, 42u), "Redo revision is distinct even with an equal semantic hash");
        require(begin(2u, 6u, 42u), "Reinstalled GL publication needs a new certificate");
        require(begin(1u, 6u, 43u), "Changed paint needs a new certificate");
        // This test never dereferences the handle or creates a GL context.
        query.detail_fence = reinterpret_cast<GLsync>(uintptr_t(1u));
        require(!begin(1u, 7u, 43u), "A diagnostic witness must not be reset before its fence retires");
        require(!begin(1u, 5u, 41u), "Undo cannot overwrite the in-flight witness either");
        query.detail_fence = nullptr;
        require(begin(1u, 5u, 41u), "Undo can be validated after the old witness retires");
        require(!begin(1u, 6u, 42u), "Retiring a witness does not revoke the exact tuple certificate");
        GpuPaintMeshResources mesh;
        mesh.hierarchy_lookup_fault_count = 1u;
        mesh.hierarchy_lookup_fault_latched = true;
        mesh.hierarchy_lookup_fault_publication_serial = 1u;
        mesh.hierarchy_lookup_fault_working_revision = 6u;
        mesh.hierarchy_lookup_fault_logical_hash = 42u;
        GpuPaintPersistentHierarchyGlView view;
        view.resident = view.publication_verified = true;
        view.publication_serial = 1u;
        view.working_revision = 6u;
        view.logical_hash = 42u;
        auto& probe = mesh.hierarchy_lookup_fault_query;
        probe = query;
        probe.segments_polled = probe.segment_count;
        require(mesh.lookup_fault_blocks_view(view), "An older clean result cannot clear a fault on the same view");
        view.working_revision = 7u;
        const auto restricted = [&]() {
            return !mesh.lookup_fault_blocks_view(view) && mesh.hierarchy_lookup_fault_latched;
        };
        require(restricted(), "A new revision may draw but a stale result cannot qualify its cache");
        probe.working_revision = view.working_revision;
        --probe.segments_polled;
        require(restricted(), "An incomplete or failed segmented probe is not clean");
        ++probe.segments_polled;
        probe.pending = true;
        require(restricted(), "Pending GL feedback cannot restore caching");
        probe.pending = false;
        probe.lookup_failed = true;
        require(restricted(), "A nonzero query must keep the restriction");
        probe.lookup_failed = false;
        probe.detail_fence = reinterpret_cast<GLsync>(uintptr_t(1u));
        require(restricted(), "A live diagnostic fence must retire first");
        probe.detail_fence = nullptr;
        view.publication_verified = false;
        require(restricted(), "An unverified publication cannot restore caching");
        view.publication_verified = true;
        require(!mesh.lookup_fault_blocks_view(view) && !mesh.hierarchy_lookup_fault_latched,
                "A fully verified replacement should restore normal caching");
        view.working_revision = 6u;
        require(mesh.lookup_fault_blocks_view(view) && mesh.hierarchy_lookup_fault_latched &&
                mesh.hierarchy_lookup_fault_count == 1u, "Revisiting the original faulty view must still be blocked");

        auto& delay = mesh.preview_warning_delay;
        constexpr uint64_t start = 1000000u;
        require(delay.waiting(start) && delay.waiting(start + 749999u), "A short display handoff should stay quiet");
        require(!delay.waiting(start + 750000u) && !delay.waiting(start + 900000u),
                "Redrawing must not indefinitely extend the preview warning timeout");
        delay.reset();
        require(delay.waiting(start + 900001u), "An exact display should reset the next independent episode");
        std::cout << "GPU lookup feedback state tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
