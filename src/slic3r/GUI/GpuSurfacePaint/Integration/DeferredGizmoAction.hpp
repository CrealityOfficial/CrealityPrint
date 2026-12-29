#ifndef slic3r_GUI_GpuPaintDeferredGizmoAction_hpp_
#define slic3r_GUI_GpuPaintDeferredGizmoAction_hpp_

#include <atomic>
#include <functional>
#include <memory>
#include <utility>

namespace Slic3r::GUI {

// All callbacks run on the producing canvas's GUI thread. A successful defer
// owns its callback until publication/completion or explicit cancellation.
// A false defer_current may have staged a Page handoff, but owns no callback.
struct GpuPaintDeferredGizmoActionCallbacks {
    std::function<bool()> scope_valid;
    std::function<bool()> gizmo_closed;
    std::function<bool(std::function<void()>)> defer_current;
    std::function<bool()> page_pending;
    std::function<void(bool allow_deferred_deactivation)> close;
    std::function<bool(std::function<void()>)> defer_page;
};

// Preserve the whole UI action through both painter completion and the logical
// LeavingGizmo boundary. Destructive resets do not use this orchestration.
inline bool gpu_paint_defer_normal_gizmo_action(
    std::function<void()> continuation,
    GpuPaintDeferredGizmoActionCallbacks callbacks,
    bool require_closed = false)
{
    if (!continuation || !callbacks.scope_valid || !callbacks.gizmo_closed ||
        !callbacks.defer_current || !callbacks.page_pending || !callbacks.close ||
        !callbacks.defer_page)
        return false;
    if (!callbacks.scope_valid())
        return true; // The original action no longer belongs to this scope.

    struct Completion {
        explicit Completion(std::function<void()> action) : continuation(std::move(action)) {}
        std::atomic<bool> claimed {false};
        std::function<void()> continuation;
    };
    const auto completion = std::make_shared<Completion>(std::move(continuation));
    const auto resume = [callbacks, completion] {
        if (completion->claimed.load(std::memory_order_acquire) || !callbacks.scope_valid())
            return;

        // This must remain a normal close: the project may still own an exact
        // unpublished Page even after the painter's own deferral has finished.
        callbacks.close(true);
        if (!callbacks.scope_valid())
            return;
        const auto complete = [scope_valid = callbacks.scope_valid,
                               gizmo_closed = callbacks.gizmo_closed, completion] {
            if (!scope_valid() || !gizmo_closed() ||
                completion->claimed.exchange(true, std::memory_order_acq_rel))
                return;
            auto action = std::move(completion->continuation);
            action();
        };
        if (!callbacks.defer_page(complete))
            complete();
    };

    if (callbacks.defer_current(resume))
        return true;
    if (!callbacks.scope_valid())
        return true;
    if (!callbacks.page_pending()) {
        if (!require_closed || callbacks.gizmo_closed())
            return false;
        // Mesh/ID consumers also need an idle published or CPU painter to
        // finish its normal write-back before they mutate the Model.
        callbacks.close(true);
        if (!callbacks.scope_valid())
            return true;
        if (!callbacks.page_pending()) {
            if (callbacks.gizmo_closed())
                return false;
            // Normal close may first create a local drain before its Page
            // publication exists. Attach to that new work instead of losing
            // this request; a genuine refused close still cannot mutate.
            if (callbacks.defer_current(resume))
                return true;
            if (!callbacks.scope_valid())
                return true;
            if (!callbacks.page_pending())
                return !callbacks.gizmo_closed();
        }
    } else {
        // Queue the manager's logical exit before the action's resume. On
        // successful publication FIFO completion takes LeavingGizmo first.
        callbacks.close(true);
        if (!callbacks.scope_valid())
            return true;
    }
    // A previously idle normal close may itself have created this Page wait.
    const bool page_deferred = callbacks.defer_page(resume);
    if (page_deferred || !require_closed)
        return page_deferred;
    if (!callbacks.scope_valid())
        return true;
    if (callbacks.gizmo_closed() && !callbacks.page_pending())
        return false;
    if (callbacks.defer_current(resume))
        return true;
    // A false queue result is never permission to change an open painter or
    // consume an unpublished Page. Preserve the old default-false contract.
    return !callbacks.scope_valid() || !callbacks.gizmo_closed() || callbacks.page_pending();
}

} // namespace Slic3r::GUI

#endif
