#include "slic3r/GUI/GpuSurfacePaint/Integration/DeferredGizmoAction.hpp"
#include <functional>
#include <vector>

// Exercise the same normal-close choreography used by Plater, with real Page
// preparation/publication and an event queue standing in for the GUI dispatcher.
// No Plater, visible window or slicer thread is started by this console suite.
static void deferred_slice_action_test()
{
    const auto prepare = [](Fixture& f, GpuPaintHierarchyCompatibilityCandidate& candidate) {
        GpuPaintHierarchyCompatibilityReport report;
        require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline,
            f.mesh, f.request(), candidate, report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
            "direct Slice must start with a real exact Page candidate");
    };
    const auto publish = [](Fixture& f, GpuPaintHierarchyCompatibilityCandidate& candidate) {
        const auto expected = candidate.selector_data();
        GpuPaintHierarchyCompatibilityReport report;
        require(gpu_paint_publish_page_final_compatibility(f.compatibility, candidate,
            f.baseline, f.mesh, f.volume->mmu_segmentation_facets, report) ==
                GpuPaintHierarchyCompatibilityStatus::Published &&
            f.volume->mmu_segmentation_facets.get_data() == expected &&
            !f.page_owner->current()->cpu_backed(),
            "Slice resume must follow exact annotation publication without full Store");
    };
    {
        Fixture f;
        GpuPaintHierarchyCompatibilityCandidate candidate;
        prepare(f, candidate);
        bool scope_valid = true, closed = false, pending = false;
        unsigned snapshot = 0u, slices = 0u, normal_close_calls = 0u;
        const auto source_snapshot = snapshot;
        std::vector<std::function<void()>> actions;
        std::vector<unsigned> order;
        GpuPaintDeferredGizmoActionCallbacks callbacks;
        callbacks.scope_valid = [&] { return scope_valid; };
        callbacks.gizmo_closed = [&] { return closed; };
        callbacks.defer_current = [&](std::function<void()>) {
            // Prepared fast handoff: the complete Page display is staged, but
            // the project publication and logical Leaving boundary still wait.
            pending = true;
            return false;
        };
        callbacks.page_pending = [&] { return pending; };
        callbacks.defer_page = [&](std::function<void()> action) {
            if (!pending) return false;
            actions.emplace_back(std::move(action));
            return true;
        };
        callbacks.close = [&](bool allow_deferred) {
            ++normal_close_calls;
            require(allow_deferred, "normal Slice close must opt into deferred snapshots");
            if (closed) return;
            if (pending) {
                actions.emplace_back([&] {
                    if (!scope_valid) return;
                    closed = true;
                    ++snapshot;
                    order.push_back(2u);
                });
            } else {
                closed = true;
                ++snapshot;
                order.push_back(2u);
            }
        };
        require(gpu_paint_defer_normal_gizmo_action([&] {
            require(closed && !pending && !f.volume->mmu_segmentation_facets.get_data().bitstream.empty(),
                "original Slice cannot run before logical close and published annotation");
            ++slices;
            order.push_back(3u);
        }, callbacks), "direct Slice request must be consumed while Page publication waits");
        require(snapshot == source_snapshot && slices == 0u && actions.size() == 2u,
            "fast close advanced the snapshot or lost FIFO continuations before publication");
        const auto duplicate_resume = actions.back();
        publish(f, candidate);
        order.push_back(1u);
        pending = false;
        auto ready = std::move(actions);
        actions.clear();
        for (auto& action : ready) action();
        duplicate_resume();
        require(order == std::vector<unsigned>({1u, 2u, 3u}) && slices == 1u && snapshot == 1u,
            "publish -> Leaving snapshot -> original Slice must run exactly once in order");
        require(normal_close_calls >= 2u && actions.empty(), "resume left an unnecessary publication wait");
    }
    {
        Fixture f;
        GpuPaintHierarchyCompatibilityCandidate candidate;
        prepare(f, candidate);
        bool closed = false, published = false;
        unsigned snapshots = 0u, slices = 0u;
        std::function<void()> drain_complete;
        GpuPaintDeferredGizmoActionCallbacks callbacks;
        callbacks.scope_valid = [] { return true; };
        callbacks.gizmo_closed = [&] { return closed; };
        callbacks.defer_current = [&](std::function<void()> action) {
            drain_complete = std::move(action);
            return true;
        };
        callbacks.page_pending = [] { return false; };
        callbacks.defer_page = [](std::function<void()>) { return false; };
        callbacks.close = [&](bool allow_deferred) {
            require(allow_deferred && published, "slow Slice close ran before drain publication");
            if (!closed) { closed = true; ++snapshots; }
        };
        require(gpu_paint_defer_normal_gizmo_action([&] { ++slices; }, callbacks) &&
            slices == 0u && snapshots == 0u && bool(drain_complete),
            "slow close must preserve the complete click through drain");
        publish(f, candidate);
        published = true;
        drain_complete();
        drain_complete();
        require(closed && snapshots == 1u && slices == 1u, "slow completion duplicated the Slice click");
    }
    {
        // A failed producer consumes the click safely. A separate explicit retry
        // gets a fresh continuation; stale project callbacks cannot run it.
        bool valid = true, pending = true, closed = false;
        unsigned slices = 0u;
        std::function<void()> deferred;
        GpuPaintDeferredGizmoActionCallbacks callbacks;
        callbacks.scope_valid = [&] { return valid; };
        callbacks.gizmo_closed = [&] { return closed; };
        callbacks.defer_current = [](std::function<void()>) { return false; };
        callbacks.page_pending = [&] { return pending; };
        callbacks.close = [&](bool allow_deferred) { require(allow_deferred, "retry forced close"); closed = true; };
        callbacks.defer_page = [&](std::function<void()> action) { deferred = std::move(action); return true; };
        require(gpu_paint_defer_normal_gizmo_action([&] { ++slices; }, callbacks), "pending retry click");
        valid = false;
        pending = false;
        deferred();
        require(slices == 0u, "project/history switch resumed a stale Slice request");
        valid = true;
        pending = true;
        callbacks.defer_page = [](std::function<void()>) { return true; }; // terminal Failed consumes
        require(gpu_paint_defer_normal_gizmo_action([&] { ++slices; }, callbacks) && slices == 0u,
            "failed Page producer must never fall through to stale annotation slicing");
    }
    {
        unsigned closes = 0u, slices = 0u;
        GpuPaintDeferredGizmoActionCallbacks callbacks;
        callbacks.scope_valid = [] { return true; };
        callbacks.gizmo_closed = [] { return true; };
        callbacks.defer_current = [](std::function<void()>) { return false; };
        callbacks.page_pending = [] { return false; };
        callbacks.defer_page = [](std::function<void()>) { return false; };
        callbacks.close = [&](bool) { ++closes; };
        require(!gpu_paint_defer_normal_gizmo_action([&] { ++slices; }, callbacks) && closes == 0u && slices == 0u,
            "no paint deferral must leave the caller's ordinary synchronous action intact");
    }

    {
        Fixture f;
        GpuPaintHierarchyCompatibilityCandidate candidate;
        prepare(f, candidate);
        publish(f, candidate);
        bool closed = false;
        unsigned closes = 0u, mutations = 0u;
        GpuPaintDeferredGizmoActionCallbacks callbacks;
        callbacks.scope_valid = [] { return true; };
        callbacks.gizmo_closed = [&] { return closed; };
        callbacks.defer_current = [](std::function<void()>) { return false; };
        callbacks.page_pending = [] { return false; };
        callbacks.defer_page = [](std::function<void()>) { return false; };
        callbacks.close = [&](bool allow_deferred) {
            require(allow_deferred && !f.volume->mmu_segmentation_facets.empty(),
                "idle published Page consumer must request a normal close");
            closed = true;
            ++closes;
        };
        const bool deferred = gpu_paint_defer_normal_gizmo_action([&] { ++mutations; }, callbacks, true);
        require(!deferred && closed && closes == 1u && mutations == 0u,
            "idle published painter must close synchronously before caller mutation");
        if (!deferred) ++mutations;
        require(mutations == 1u, "synchronous published consumer must execute once");
    }
    {
        // Actual CPU annotation write-back happens during normal close, rather
        // than being mistaken for a GPU NotApplicable admission.
        TriangleMesh mesh = make_cube(2., 2., 2.);
        TriangleSelector selector(mesh);
        selector.set_facet(0, static_cast<EnforcerBlockerType>(2));
        Model model;
        auto* volume = model.add_object()->add_volume(mesh);
        const auto expected = selector.serialize();
        bool closed = false;
        unsigned closes = 0u, mutations = 0u;
        GpuPaintDeferredGizmoActionCallbacks callbacks;
        callbacks.scope_valid = [] { return true; };
        callbacks.gizmo_closed = [&] { return closed; };
        callbacks.defer_current = [](std::function<void()>) { return false; };
        callbacks.page_pending = [] { return false; };
        callbacks.defer_page = [](std::function<void()>) { return false; };
        callbacks.close = [&](bool allow_deferred) {
            require(allow_deferred, "CPU consumer forced a destructive painter reset");
            volume->mmu_segmentation_facets.set(selector);
            closed = true;
            ++closes;
        };
        require(!gpu_paint_defer_normal_gizmo_action([&] { ++mutations; }, callbacks) &&
            !closed && closes == 0u && volume->mmu_segmentation_facets.empty(),
            "default false must preserve the existing active/no-pending behavior");
        const bool deferred = gpu_paint_defer_normal_gizmo_action([&] { ++mutations; }, callbacks, true);
        require(!deferred && closed && closes == 1u && mutations == 0u &&
            volume->mmu_segmentation_facets.get_data() == expected,
            "required close must publish real CPU selector paint before mutation");
        if (!deferred) ++mutations;
        require(mutations == 1u, "synchronous CPU consumer must execute once");
    }
    {
        Fixture f;
        GpuPaintHierarchyCompatibilityCandidate candidate;
        prepare(f, candidate);
        bool valid = true, closed = false, pending = false;
        unsigned snapshots = 0u, mutations = 0u;
        std::vector<std::function<void()>> actions;
        std::vector<unsigned> order;
        GpuPaintDeferredGizmoActionCallbacks callbacks;
        callbacks.scope_valid = [&] { return valid; };
        callbacks.gizmo_closed = [&] { return closed; };
        callbacks.defer_current = [](std::function<void()>) { return false; };
        callbacks.page_pending = [&] { return pending; };
        callbacks.close = [&](bool allow_deferred) {
            require(allow_deferred, "required close must preserve normal Page publication");
            if (closed) return;
            if (!pending) {
                pending = true;
                actions.emplace_back([&] {
                    if (!valid) return;
                    require(!pending && !f.volume->mmu_segmentation_facets.empty(),
                        "LeavingGizmo ran before exact annotation publication");
                    closed = true;
                    ++snapshots;
                    order.push_back(2u);
                });
            }
        };
        callbacks.defer_page = [&](std::function<void()> action) {
            if (!pending) return false;
            actions.emplace_back(std::move(action));
            return true;
        };
        require(gpu_paint_defer_normal_gizmo_action([&] {
            require(valid && closed && !pending &&
                !f.volume->mmu_segmentation_facets.empty(),
                "model consumer crossed a new close/publication boundary too early");
            ++mutations;
            order.push_back(3u);
        }, callbacks, true), "an idle close that creates Page work must defer the action");
        require(pending && !closed && snapshots == 0u && mutations == 0u && actions.size() == 2u,
            "new close wait lost the request or captured stale annotation");
        const auto duplicate_resume = actions.back();
        publish(f, candidate);
        pending = false;
        order.push_back(1u);
        auto ready = std::move(actions);
        actions.clear();
        for (auto& action : ready) action();
        duplicate_resume();
        require(order == std::vector<unsigned>({1u, 2u, 3u}) && snapshots == 1u && mutations == 1u,
            "required close must preserve exact publish -> Leaving -> consumer once");
        valid = false;
        duplicate_resume();
        require(mutations == 1u, "completed required-close request replayed in another scope");
    }
    {
        Fixture f;
        GpuPaintHierarchyCompatibilityCandidate candidate;
        prepare(f, candidate);
        bool drain_started = false, published = false, closed = false;
        unsigned snapshots = 0u, mutations = 0u;
        std::function<void()> drain_complete;
        GpuPaintDeferredGizmoActionCallbacks callbacks;
        callbacks.scope_valid = [] { return true; };
        callbacks.gizmo_closed = [&] { return closed; };
        callbacks.defer_current = [&](std::function<void()> action) {
            if (!drain_started) return false;
            drain_complete = std::move(action);
            return true;
        };
        callbacks.page_pending = [] { return false; };
        callbacks.defer_page = [](std::function<void()>) { return false; };
        callbacks.close = [&](bool allow_deferred) {
            require(allow_deferred, "new local drain used forced close");
            if (!published) {
                drain_started = true;
                return;
            }
            if (!closed) { closed = true; ++snapshots; }
        };
        require(gpu_paint_defer_normal_gizmo_action([&] {
            require(closed && published && !f.volume->mmu_segmentation_facets.empty(),
                "new local drain consumer ran before exact publication and close");
            ++mutations;
        }, callbacks, true) && bool(drain_complete) && snapshots == 0u && mutations == 0u,
            "required close dropped the action when local drain precedes a Page wait");
        publish(f, candidate);
        published = true;
        drain_complete();
        drain_complete();
        require(closed && snapshots == 1u && mutations == 1u,
            "new local drain must resume the required-close action once");
    }
    {
        bool valid = true, pending = false, closed = false;
        unsigned mutations = 0u;
        std::function<void()> resume;
        GpuPaintDeferredGizmoActionCallbacks callbacks;
        callbacks.scope_valid = [&] { return valid; };
        callbacks.gizmo_closed = [&] { return closed; };
        callbacks.defer_current = [](std::function<void()>) { return false; };
        callbacks.page_pending = [&] { return pending; };
        callbacks.close = [&](bool allow_deferred) {
            require(allow_deferred, "scope cancellation used forced close");
            pending = true;
        };
        callbacks.defer_page = [&](std::function<void()> action) { resume = std::move(action); return true; };
        require(gpu_paint_defer_normal_gizmo_action([&] { ++mutations; }, callbacks, true) && resume,
            "required-close action was not retained");
        valid = false;
        pending = false;
        closed = true;
        resume();
        resume();
        require(mutations == 0u, "scope change revived a deferred model mutation");
    }
    {
        unsigned closes = 0u, mutations = 0u;
        GpuPaintDeferredGizmoActionCallbacks callbacks;
        callbacks.scope_valid = [] { return true; };
        callbacks.gizmo_closed = [] { return false; };
        callbacks.defer_current = [](std::function<void()>) { return false; };
        callbacks.page_pending = [] { return false; };
        callbacks.defer_page = [](std::function<void()>) { return false; };
        callbacks.close = [&](bool allow_deferred) { require(allow_deferred, "refused close forced reset"); ++closes; };
        const bool consumed = gpu_paint_defer_normal_gizmo_action([&] { ++mutations; }, callbacks, true);
        if (!consumed) ++mutations;
        require(consumed && closes == 1u && mutations == 0u,
            "a refused required close must not fall through to a destructive consumer");
    }
    {
        // Defensive queue denial: even a false queue result cannot release a
        // required-close caller while a Page still needs publication.
        bool closed = false, pending = true;
        unsigned mutations = 0u;
        GpuPaintDeferredGizmoActionCallbacks callbacks;
        callbacks.scope_valid = [] { return true; };
        callbacks.gizmo_closed = [&] { return closed; };
        callbacks.defer_current = [](std::function<void()>) { return false; };
        callbacks.page_pending = [&] { return pending; };
        callbacks.close = [&](bool allow_deferred) { require(allow_deferred, "queue denial forced close"); closed = true; };
        callbacks.defer_page = [](std::function<void()>) { return false; };
        const bool consumed = gpu_paint_defer_normal_gizmo_action([&] { ++mutations; }, callbacks, true);
        if (!consumed) ++mutations;
        require(consumed && closed && pending && mutations == 0u,
            "false Page queue result let a required-close consumer use unpublished annotation");
        require(!gpu_paint_defer_normal_gizmo_action([&] { ++mutations; }, callbacks),
            "default-false Page queue result contract changed");
    }
    {
        // If the Page wait disappears during the queue attempt but the local
        // painter still has not closed, the caller must remain blocked.
        bool closed = false, pending = true;
        unsigned mutations = 0u;
        GpuPaintDeferredGizmoActionCallbacks callbacks;
        callbacks.scope_valid = [] { return true; };
        callbacks.gizmo_closed = [&] { return closed; };
        callbacks.defer_current = [](std::function<void()>) { return false; };
        callbacks.page_pending = [&] { return pending; };
        callbacks.close = [](bool allow_deferred) { require(allow_deferred, "local wait forced close"); };
        callbacks.defer_page = [&](std::function<void()>) { pending = false; return false; };
        const bool consumed = gpu_paint_defer_normal_gizmo_action([&] { ++mutations; }, callbacks, true);
        if (!consumed) ++mutations;
        require(consumed && !closed && !pending && mutations == 0u,
            "false Page queue result released an open local painter");
    }

}
