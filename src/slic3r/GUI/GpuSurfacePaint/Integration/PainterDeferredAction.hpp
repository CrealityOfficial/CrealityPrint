#ifndef slic3r_GpuPaintPainterDeferredAction_hpp_
#define slic3r_GpuPaintPainterDeferredAction_hpp_

#include <atomic>
#include <functional>
#include <memory>
#include <utility>

namespace Slic3r::GUI {

enum class GpuPaintDeferredActionPurpose {
    ExitPainter,
    InternalReset,
    SaveProject
};

struct GpuPaintDeferredPainterActionCallbacks {
    std::function<bool()> scope_valid;
    std::function<void()> before_exit;
    std::function<void()> after_internal_reset;
};

// Purpose travels with the continuation through queue/finalization handoffs.
// Copies share the execution claim, so reposting cannot reset or exit twice.
class GpuPaintDeferredPainterAction {
public:
    GpuPaintDeferredPainterAction() = default;

    static GpuPaintDeferredPainterAction exit_painter(
        std::function<void()> action, std::function<void()> on_cancel = {})
    { return GpuPaintDeferredPainterAction(GpuPaintDeferredActionPurpose::ExitPainter, std::move(action), std::move(on_cancel)); }

    static GpuPaintDeferredPainterAction internal_reset(
        std::function<void()> action, std::function<void()> on_cancel = {})
    { return GpuPaintDeferredPainterAction(GpuPaintDeferredActionPurpose::InternalReset, std::move(action), std::move(on_cancel)); }

    static GpuPaintDeferredPainterAction save_project(
        std::function<void()> action, std::function<void()> on_cancel)
    { return GpuPaintDeferredPainterAction(GpuPaintDeferredActionPurpose::SaveProject, std::move(action), std::move(on_cancel)); }

    explicit operator bool() const noexcept
    { return m_state && m_state->action && !m_state->claimed.load(std::memory_order_acquire); }

    GpuPaintDeferredActionPurpose purpose() const noexcept
    { return m_state ? m_state->purpose : GpuPaintDeferredActionPurpose::ExitPainter; }

    bool requests_scene_handoff() const noexcept
    { return purpose() == GpuPaintDeferredActionPurpose::ExitPainter; }

    // Direct invocation retains the old callback interface and its once rule.
    void operator()() const
    {
        const auto state = m_state;
        if (state && state->action &&
            !state->claimed.exchange(true, std::memory_order_acq_rel))
            state->action();
    }

    // A false deferral never took ownership. Suppress the last-owner cancel
    // notification so the caller can continue through the project Page barrier.
    void discard_unaccepted() const noexcept
    {
        if (m_state) m_state->claimed.store(true, std::memory_order_release);
    }

    // Success and cancellation share one terminal claim across all copies.
    void cancel() const noexcept
    {
        const auto state = m_state;
        if (state && !state->claimed.exchange(true, std::memory_order_acq_rel))
            state->invoke_cancel();
    }

private:
    struct State {
        State(GpuPaintDeferredActionPurpose value, std::function<void()> callback,
              std::function<void()> cancellation)
            : purpose(value), action(std::move(callback)), on_cancel(std::move(cancellation)) {}
        ~State()
        {
            if (!claimed.exchange(true, std::memory_order_acq_rel))
                invoke_cancel();
        }
        GpuPaintDeferredActionPurpose purpose;
        std::function<void()> action;
        std::function<void()> on_cancel;
        std::atomic<bool> claimed{false};
        void invoke_cancel() const noexcept
        {
            try {
                if (on_cancel) on_cancel();
            } catch (...) {}
        }
    };

    GpuPaintDeferredPainterAction(GpuPaintDeferredActionPurpose purpose,
                                  std::function<void()> action,
                                  std::function<void()> on_cancel)
    {
        if (action)
            m_state = std::make_shared<State>(purpose, std::move(action), std::move(on_cancel));
    }

    bool claim() const noexcept
    {
        return m_state && m_state->action &&
            !m_state->claimed.exchange(true, std::memory_order_acq_rel);
    }

    friend bool gpu_paint_complete_deferred_painter_action(
        const GpuPaintDeferredPainterAction&, const GpuPaintDeferredPainterActionCallbacks&);
    std::shared_ptr<State> m_state;
};

// The caller supplies the same live-object/epoch guard used by its posted
// continuation. Publication and pre-clear Undo preparation stay in that
// caller's existing exact barriers; this helper selects only completion intent.
inline bool gpu_paint_complete_deferred_painter_action(
    const GpuPaintDeferredPainterAction& action,
    const GpuPaintDeferredPainterActionCallbacks& callbacks)
{
    const GpuPaintDeferredPainterAction held = action;
    if (!held || !callbacks.scope_valid || !callbacks.scope_valid())
        return false;
    if (!held.claim())
        return false;
    if (held.requests_scene_handoff()) {
        if (callbacks.before_exit)
            callbacks.before_exit();
        // Scene staging may synchronously process a focus/selection callback.
        if (!callbacks.scope_valid()) {
            held.m_state->invoke_cancel();
            return false;
        }
    }
    held.m_state->action();
    if (!held.requests_scene_handoff() && callbacks.after_internal_reset)
        callbacks.after_internal_reset();
    return true;
}

} // namespace Slic3r::GUI

#endif
