#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>

namespace Slic3r::GUI {

// One presentation per conversion, including both halves of a palette edit.
// Visibility never controls input admission, cancellation or worker scheduling.
class GpuPaintConversionDisplay {
public:
    enum class Stage { Prepare, Finish, Publish, RemapOut, RemapIn };
    static constexpr int range = 1000;

    bool reveal(std::chrono::milliseconds elapsed) noexcept
    {
        if (m_revealed || elapsed < std::chrono::milliseconds(300)) return false;
        m_revealed = true;
        return true;
    }

    int advance(std::size_t completed, std::size_t total, Stage stage) noexcept
    {
        const double fraction = double(completed) / double(std::max(std::size_t{1}, total));
        double units = range * fraction;
        switch (stage) {
        case Stage::Prepare:
        case Stage::Publish: break;
        case Stage::Finish:   units = 900.0 * fraction; break;
        case Stage::RemapOut: units = 500.0 * fraction; break;
        case Stage::RemapIn:  units = 500.0 + 500.0 * fraction; break;
        }
        // Keep the old position when geometry switches to per-volume units.
        // Only the final successful handoff can display a full bar.
        m_value = std::max(m_value, int(std::min(double(range - 1), units)));
        return m_value;
    }

private:
    int  m_value = 0;
    bool m_revealed = false;
};

// Only the display part of a close has a deadline. A missed presentation
// must still go through the normal project publication barrier.
class GpuPaintSceneWait {
public:
    using Clock = std::chrono::steady_clock;
    enum class Result { Waiting, Presented, Hidden, TimedOut };

    Result poll(bool painter_off, bool presented, bool visible, Clock::time_point now) noexcept
    {
        if (!painter_off) return Result::Waiting;
        if (presented) return Result::Presented;

        if (!m_started) m_started = now;
        if (visible)
            m_hidden_since.reset();
        else if (!m_hidden_since)
            m_hidden_since = now;
        else if (now - *m_hidden_since >= std::chrono::seconds(1))
            return Result::Hidden;

        return now - *m_started >= std::chrono::seconds(15) ? Result::TimedOut : Result::Waiting;
    }

private:
    std::optional<Clock::time_point> m_started, m_hidden_since;
};

} // namespace Slic3r::GUI
