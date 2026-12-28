#ifndef slic3r_GuiGpuPaintDeferredProjectPageAction_hpp_
#define slic3r_GuiGpuPaintDeferredProjectPageAction_hpp_

#include <atomic>
#include <functional>
#include <memory>
#include <utility>

namespace Slic3r::GUI {

// A project Page action may either follow exact publication or be cancelled
// when its obligation is invalidated/failed. Copies share one terminal claim,
// including copies already moved into a GUI dispatch closure.
class GpuPaintDeferredProjectPageAction {
public:
    GpuPaintDeferredProjectPageAction() = default;

    GpuPaintDeferredProjectPageAction(std::function<void()> success,
                                      std::function<void()> cancel)
    {
        if (success || cancel)
            m_state = std::make_shared<State>(std::move(success), std::move(cancel));
    }

    explicit operator bool() const noexcept
    { return bool(m_state) && !m_state->claimed.load(std::memory_order_acquire); }

    void run_success() const noexcept { run(true); }
    void run_cancel() const noexcept { run(false); }

private:
    struct State {
        State(std::function<void()> success_callback, std::function<void()> cancel_callback)
            : success(std::move(success_callback)), cancel(std::move(cancel_callback)) {}

        std::atomic<bool> claimed {false};
        std::function<void()> success;
        std::function<void()> cancel;
    };

    void run(bool succeeded) const noexcept
    {
        const auto state = m_state;
        if (!state || state->claimed.exchange(true, std::memory_order_acq_rel))
            return;
        auto callback = succeeded ? std::move(state->success) : std::move(state->cancel);
        try { if (callback) callback(); } catch (...) {}
    }

    std::shared_ptr<State> m_state;
};

} // namespace Slic3r::GUI

#endif
