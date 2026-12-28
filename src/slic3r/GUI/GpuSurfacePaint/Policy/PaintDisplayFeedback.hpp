#pragma once

#include <cstdint>

namespace Slic3r::GUI {

// Only observe frames actually presented in Prepare. A base-color frame is
// evidence about the display, never about the contents of the project file.
class PaintDisplayFeedback {
public:
    enum class State { Clear, Waiting, Updating, Delayed, Limited };
    State state() const noexcept { return m_state; }
    State present(uint64_t project, int64_t now_ms, bool base_only, bool denied) noexcept
    {
        if (m_project != project || (!base_only && !denied)) {
            m_project = project;
            m_state = State::Clear;
        }
        if (!base_only && !denied) return m_state;
        if (m_state == State::Clear) m_start = now_ms;
        if (denied || m_state == State::Limited) return m_state = State::Limited;
        const auto elapsed = now_ms - m_start;
        return m_state = elapsed < explain_ms ? State::Waiting :
                         elapsed < delayed_ms ? State::Updating : State::Delayed;
    }
    int wakeup_ms(int64_t now_ms) const noexcept
    {
        if (m_state != State::Waiting && m_state != State::Updating) return 0;
        return int(m_start + (m_state == State::Waiting ? explain_ms : delayed_ms) - now_ms);
    }

private:
    static constexpr int explain_ms = 1000;
    static constexpr int delayed_ms = 10000;
    State m_state = State::Clear;
    uint64_t m_project = 0;
    int64_t m_start = 0;
};

} // namespace Slic3r::GUI
