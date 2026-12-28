#ifndef slic3r_SurfacePaintBackgroundWork_hpp_
#define slic3r_SurfacePaintBackgroundWork_hpp_

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>

namespace Slic3r {

// Optional CPU preparation only. The GUI posts a short quiet deadline; workers
// observe it between bounded units without touching a canvas, model or GL owner.
// A camera gesture pauses preparation without invalidating immutable results.
class SurfacePaintBackgroundWorkControl {
public:
    void pause_for_ms(uint64_t milliseconds) noexcept
    {
        const uint64_t now = now_us();
        const uint64_t delay = milliseconds > (std::numeric_limits<uint64_t>::max() - now) / 1000u ?
            std::numeric_limits<uint64_t>::max() - now : milliseconds * 1000u;
        const uint64_t target = now + delay;
        auto previous = m_pause_until_us.load(std::memory_order_relaxed);
        while (previous < target && !m_pause_until_us.compare_exchange_weak(
                   previous, target, std::memory_order_relaxed)) {}
    }

    void resume() noexcept { m_pause_until_us.store(0u, std::memory_order_relaxed); }

    bool wait(const std::atomic<bool>* cancelled = nullptr) const noexcept
    {
        for (;;) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
            const uint64_t deadline = m_pause_until_us.load(std::memory_order_relaxed);
            if (deadline == 0u || now_us() >= deadline) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    bool paused() const noexcept
    {
        return now_us() < m_pause_until_us.load(std::memory_order_relaxed);
    }

private:
    static uint64_t now_us() noexcept
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    std::atomic<uint64_t> m_pause_until_us{0u};
};

} // namespace Slic3r
#endif
