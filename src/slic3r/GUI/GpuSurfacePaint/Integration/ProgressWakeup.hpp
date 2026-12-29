#ifndef slic3r_GUI_GpuSurfacePaint_ProgressWakeup_hpp_
#define slic3r_GUI_GpuSurfacePaint_ProgressWakeup_hpp_

#include <cstdint>
#include <functional>
#include <memory>

namespace Slic3r::GUI {

// Passed by value across asynchronous boundaries. No references into timer,
// window or stack storage escape. CPU timestamps all use steady_clock.
struct GpuPaintProgressDelivery {
    uint64_t notification_id = 0u, due_us = 0u, notified_us = 0u;
    uint64_t post_begin_us = 0u, post_end_us = 0u;
    uint64_t native_post_begin_us = 0u, native_post_end_us = 0u;
    uint64_t first_window_us = 0u, window_entered_us = 0u;
    uint64_t notifier_tid = 0u, poster_tid = 0u, window_tid = 0u;
    unsigned nested_deferrals = 0u, reposts = 0u, coalesced = 0u;
    uint32_t post_error = 0u;
    const char* wake_backend = "unknown";
    const char* delivery_backend = "call_after";
};

// One cancellable deadline and one notification thread, with no GL or model
// access. The notification must ONLY enqueue owner-thread work. Destruction
// cancels the deadline and joins without waiting for the GUI to consume it.
class GpuPaintProgressWakeup {
public:
    using Notification = std::function<void(const GpuPaintProgressDelivery&)>;
    explicit GpuPaintProgressWakeup(Notification notification);
    ~GpuPaintProgressWakeup();
    GpuPaintProgressWakeup(const GpuPaintProgressWakeup&) = delete;
    GpuPaintProgressWakeup& operator=(const GpuPaintProgressWakeup&) = delete;
    bool StartOnce(int delay_ms);
    using ReadyPredicate = std::function<bool()>;
    using CompletionNotification = std::function<void(ReadyPredicate)>;
    // Worker-only signal; predicate must be a nonblocking readiness probe. It
    // accelerates an armed deadline, or latches until the next StartOnce.
    // Safe to retain/invoke after this helper has been destroyed.
    CompletionNotification CompletionNotifier() const;
    // Construct on the GUI thread, retain/destroy with the deadline helper.
    // Windows posts one coalesced message directly to a message-only owner
    // window. Other platforms/admission failures use the supplied enqueue path.
    static Notification MakeOwnerNotification(Notification owner, Notification fallback,
                                              bool& native_delivery);
private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace Slic3r::GUI
#endif
