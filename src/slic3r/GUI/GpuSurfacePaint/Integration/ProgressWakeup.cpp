#include "ProgressWakeup.hpp"

#include <chrono>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Slic3r::GUI {

namespace {
uint64_t delivery_timestamp_us()
{
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
uint64_t delivery_thread_id()
{
#ifdef _WIN32
    return ::GetCurrentThreadId();
#else
    return std::hash<std::thread::id>{}(std::this_thread::get_id());
#endif
}
}

#ifdef _WIN32
namespace {
struct OwnerNotification : std::enable_shared_from_this<OwnerNotification> {
    using Notification = GpuPaintProgressWakeup::Notification;
    static constexpr UINT message = WM_APP + 0x351;
    HWND window = nullptr;
    UINT_PTR cookie = 0u;
    std::mutex mutex;
    bool pending = false;
    bool delivering = false;
    bool message_deferred = false;
    GpuPaintProgressDelivery evidence;
    Notification owner, fallback;

    ~OwnerNotification() { if (window) ::DestroyWindow(window); }
    static LRESULT CALLBACK procedure(HWND window, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_NCCREATE) {
            const auto* creation = reinterpret_cast<const CREATESTRUCTW*>(lp);
            ::SetWindowLongPtrW(window, GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(creation->lpCreateParams));
        }
        auto* self = reinterpret_cast<OwnerNotification*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
        if (msg == message && self) {
            if (wp != self->cookie) return 0; // Ignore a retired HWND generation.
            // The callback may finish/cancel a stroke and destroy its timer.
            // Keep the window and callable alive until this message returns.
            const auto keep = self->shared_from_this();
            const uint64_t entered = delivery_timestamp_us();
            GpuPaintProgressDelivery receipt;
            {
                std::lock_guard<std::mutex> lock(keep->mutex);
                if (!keep->pending) return 0;
                if (!keep->evidence.first_window_us) keep->evidence.first_window_us = entered;
                if (keep->delivering) {
                    keep->message_deferred = true;
                    ++keep->evidence.nested_deferrals;
                    return 0;
                }
                keep->pending = false;
                keep->delivering = true;
                keep->message_deferred = false;
                receipt = keep->evidence;
                receipt.window_entered_us = entered;
                receipt.window_tid = delivery_thread_id();
                receipt.delivery_backend = "windows_owner_message";
            }
            keep->owner(receipt);
            bool repost = false;
            bool post_failed = false;
            GpuPaintProgressDelivery retry;
            {
                std::lock_guard<std::mutex> lock(keep->mutex);
                keep->delivering = false;
                // A nested GUI message loop may have consumed the next tick.
                // Defer it until this bounded owner callback has returned.
                repost = keep->pending && keep->message_deferred;
                keep->message_deferred = false;
                if (repost) {
                    ++keep->evidence.reposts;
                    // Keep the original post interval; nested delivery has its
                    // own first/final window-entry times and repost counter.
                    if (!::PostMessageW(window, message, keep->cookie, 0)) {
                        keep->evidence.post_error = ::GetLastError();
                        keep->pending = false;
                        retry = keep->evidence;
                        retry.delivery_backend = "owner_post_failed_call_after";
                        post_failed = true;
                    }
                }
            }
            if (post_failed) keep->fallback(retry);
            return 0;
        }
        return ::DefWindowProcW(window, msg, wp, lp);
    }
    bool create()
    {
        static const wchar_t* name = L"C3DSlicer.GpuPaintProgressOwner.v1";
        static const ATOM registration = [] {
            WNDCLASSW type{};
            type.lpfnWndProc = procedure;
            type.hInstance = ::GetModuleHandleW(nullptr);
            type.lpszClassName = name;
            return ::RegisterClassW(&type);
        }();
        if (!registration) return false;
        static std::atomic<UINT_PTR> next_cookie {0u};
        cookie = ++next_cookie;
        window = ::CreateWindowExW(0, name, L"", 0, 0, 0, 0, 0,
            HWND_MESSAGE, nullptr, ::GetModuleHandleW(nullptr), this);
        return window != nullptr;
    }
    void post(GpuPaintProgressDelivery receipt)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (pending) { ++evidence.coalesced; return; }
            pending = true;
            receipt.poster_tid = delivery_thread_id();
            receipt.post_begin_us = delivery_timestamp_us();
            const bool posted = ::PostMessageW(window, message, cookie, 0) != FALSE;
            receipt.post_error = posted ? 0u : ::GetLastError();
            receipt.post_end_us = delivery_timestamp_us();
            receipt.native_post_begin_us = receipt.post_begin_us;
            receipt.native_post_end_us = receipt.post_end_us;
            evidence = receipt; // Owner copies only after this mutex is released.
            if (posted) return;
            pending = false;
        }
        receipt.delivery_backend = "owner_post_failed_call_after";
        fallback(receipt);
    }
};
} // namespace
#endif

GpuPaintProgressWakeup::Notification GpuPaintProgressWakeup::MakeOwnerNotification(
    Notification owner, Notification fallback, bool& native_delivery)
{
    native_delivery = false;
#ifdef _WIN32
    try {
        auto delivery = std::make_shared<OwnerNotification>();
        delivery->owner = std::move(owner);
        delivery->fallback = fallback;
        if (delivery->create()) {
            Notification result = [delivery](const GpuPaintProgressDelivery& receipt) {
                delivery->post(receipt);
            };
            native_delivery = true;
            return result;
        }
    } catch (...) {} // Window/host admission failure keeps the existing path.
#endif
    return [fallback](const GpuPaintProgressDelivery& receipt) {
        auto delivered = receipt;
        delivered.delivery_backend = "owner_unavailable_call_after";
        fallback(delivered);
    };
}

struct GpuPaintProgressWakeup::Impl {
    using Clock = std::chrono::steady_clock;
    Notification notify;
    std::mutex mutex;
    std::condition_variable changed;
    bool stopping = false, pending = false;
    uint64_t generation = 0;
    Clock::time_point deadline;
    ReadyPredicate completion_ready;
    struct ExternalSignal {
        std::mutex mutex;
        Impl* owner = nullptr;
    };
    std::shared_ptr<ExternalSignal> external = std::make_shared<ExternalSignal>();
#ifdef _WIN32
    struct NativeWait {
        HANDLE timer = nullptr, cancel = nullptr;
        NativeWait()
        {
            // Optional on older Windows/SDKs. No global timer-resolution change.
            using CreateTimer = HANDLE (WINAPI*)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
            const auto module = ::GetModuleHandleW(L"kernel32.dll");
            const auto create = module ? reinterpret_cast<CreateTimer>(
                ::GetProcAddress(module, "CreateWaitableTimerExW")) : nullptr;
            if (create) timer = create(nullptr, nullptr, 0x00000002u, // HIGH_RESOLUTION (Win10 1803+)
                TIMER_MODIFY_STATE | SYNCHRONIZE);
            if (timer) cancel = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (timer && !cancel) { ::CloseHandle(timer); timer = nullptr; }
        }
        ~NativeWait()
        {
            if (timer) ::CloseHandle(timer);
            if (cancel) ::CloseHandle(cancel);
        }
    } native;
#endif
    std::thread worker;

    explicit Impl(Notification notification) : notify(std::move(notification))
    {
        external->owner = this;
        worker = std::thread([this] { run(); });
    }
    ~Impl()
    {
        {
            std::lock_guard<std::mutex> lock(external->mutex);
            external->owner = nullptr;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            signal();
        }
        worker.join();
    }
    void signal()
    {
#ifdef _WIN32
        if (native.cancel) ::SetEvent(native.cancel);
#endif
        changed.notify_one();
    }
    bool start(int delay_ms)
    {
        if (delay_ms <= 0) return false;
        std::lock_guard<std::mutex> lock(mutex);
        if (stopping) return false;
        deadline = Clock::now() + std::chrono::milliseconds(delay_ms);
        ++generation;
        pending = true;
        signal();
        return true;
    }
    CompletionNotification completion_notifier()
    {
        return [weak = std::weak_ptr<ExternalSignal>(external)](ReadyPredicate ready) {
            const auto signal_owner = weak.lock();
            if (!signal_owner) return;
            std::lock_guard<std::mutex> lifetime_lock(signal_owner->mutex);
            if (auto* owner = signal_owner->owner) {
                std::lock_guard<std::mutex> lock(owner->mutex);
                owner->completion_ready = std::move(ready);
                ++owner->generation;
                owner->signal();
            }
        };
    }
    void run()
    {
        std::unique_lock<std::mutex> lock(mutex);
        while (!stopping) {
            changed.wait(lock, [&] { return stopping || pending; });
            if (stopping) break;
            const auto ticket = generation;
            auto due = deadline;
            bool worker_completed = false;
            if (completion_ready) {
                try { worker_completed = completion_ready(); }
                catch (...) { completion_ready = {}; }
                if (worker_completed) {
                    completion_ready = {};
                    due = Clock::now();
                } else if (completion_ready) {
                    // set_value_at_thread_exit may still be releasing counted
                    // scratch. Probe here, never wake the GUI before readiness.
                    due = std::min(due, Clock::now() + std::chrono::milliseconds(1));
                }
            }
            const char* backend = worker_completed ? "worker_completion" : "condition_variable";
            const auto interrupted = [&] { return stopping || generation != ticket; };
            bool use_portable_wait = true;
#ifdef _WIN32
            if (native.timer && Clock::now() < due) {
                LARGE_INTEGER relative;
                const auto ticks = std::chrono::duration_cast<std::chrono::nanoseconds>(due - Clock::now()).count() / 100;
                relative.QuadPart = ticks > 0 ? -ticks : -1;
                if (::SetWaitableTimer(native.timer, &relative, 0, nullptr, nullptr, FALSE)) {
                    const HANDLE handles[] = {native.cancel, native.timer};
                    lock.unlock();
                    const DWORD result = ::WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                    lock.lock();
                    if (result == WAIT_OBJECT_0) continue;
                    if (result == WAIT_OBJECT_0 + 1) {
                        use_portable_wait = false;
                        backend = "windows_high_resolution";
                    }
                }
            }
#endif
            if (use_portable_wait) changed.wait_until(lock, due, interrupted);
            if (interrupted()) continue;
            if (Clock::now() < due) continue; // Early/spurious notification: re-arm, never poll GL.
            if (!worker_completed && Clock::now() < deadline) continue;
            pending = false;
            lock.unlock();
            bool posted = false;
            try {
                GpuPaintProgressDelivery receipt;
                receipt.notification_id = ticket;
                receipt.due_us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(due.time_since_epoch()).count());
                receipt.notified_us = delivery_timestamp_us();
                receipt.notifier_tid = delivery_thread_id();
                receipt.wake_backend = backend;
                notify(receipt);
                posted = true;
            } catch (...) {
                // A failed GUI-event allocation must not terminate the process
                // or lose this sole wakeup. Retry at CPU cadence, cancellably.
            }
            lock.lock();
            if (!posted && !stopping && generation == ticket) {
                pending = true;
                deadline = Clock::now() + std::chrono::milliseconds(16);
            }
        }
    }
};

GpuPaintProgressWakeup::GpuPaintProgressWakeup(Notification notification)
    : m_impl(std::make_unique<Impl>(std::move(notification))) {}
GpuPaintProgressWakeup::~GpuPaintProgressWakeup() = default;
bool GpuPaintProgressWakeup::StartOnce(int delay_ms) { return m_impl->start(delay_ms); }
GpuPaintProgressWakeup::CompletionNotification GpuPaintProgressWakeup::CompletionNotifier() const
{ return m_impl->completion_notifier(); }

} // namespace Slic3r::GUI
