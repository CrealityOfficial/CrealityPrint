#pragma once

#include <atomic>

namespace Slic3r::GUI {

// Keep the editor timer and the OpenGL helper watchdog in sync.
inline constexpr int kGlPaintPrewarmTimeoutMs = 60 * 1000;

// A helper may finish on another thread. Only the editor may admit GPU work,
// and only at a safe boundary between editing sessions.
class PaintPrewarm {
public:
    enum class State { Idle, Running, Ready, Admitted, Failed };

    bool begin() { return transition(State::Idle, State::Running); }
    bool finish(bool success) { return transition(State::Running, success ? State::Ready : State::Failed); }
    bool admit() { return transition(State::Ready, State::Admitted); }
    State state() const { return m_state.load(); }
    bool allows_gpu() const {
        const State current = state();
        return current == State::Idle || current == State::Admitted;
    }

private:
    bool transition(State from, State to) { return m_state.compare_exchange_strong(from, to); }
    std::atomic<State> m_state{State::Idle};
};

// Process lifetime, independent of the persisted preference and GL contexts.
inline PaintPrewarm paint_prewarm;

} // namespace Slic3r::GUI
