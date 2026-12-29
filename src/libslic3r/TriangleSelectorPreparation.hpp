#pragma once

#include <cstdint>
#include <functional>
#include <stdexcept>

namespace Slic3r {

struct TriangleSelectorPreparationCancelled : std::runtime_error {
    TriangleSelectorPreparationCancelled() : std::runtime_error("CPU painting preparation cancelled") {}
};

// Only a detached, disposable CPU candidate opts into cancellation. Existing
// live CPU editing has no scope and therefore cannot acquire a partial state.
// Scope follows the same thread as the sequential geometry/paint preparation.
class TriangleSelectorPreparationScope {
public:
    enum class Phase { Geometry, Validation, Materialization, Verification };
    explicit TriangleSelectorPreparationScope(const std::function<bool()>& cancelled)
        : m_cancelled(cancelled), m_previous(current)
    {
        if (m_cancelled && m_cancelled()) throw TriangleSelectorPreparationCancelled();
        current = this;
    }
    ~TriangleSelectorPreparationScope() { current = m_previous; }
    TriangleSelectorPreparationScope(const TriangleSelectorPreparationScope&) = delete;
    TriangleSelectorPreparationScope& operator=(const TriangleSelectorPreparationScope&) = delete;
    static Phase phase() noexcept { return current ? current->m_phase : Phase::Geometry; }
    static void checkpoint(Phase phase)
    {
        if (!current) return;
        current->m_phase = phase;
        if ((current->m_steps++ & 1023u) == 0u && current->m_cancelled && current->m_cancelled())
            throw TriangleSelectorPreparationCancelled();
    }
private:
    inline static thread_local TriangleSelectorPreparationScope* current = nullptr;
    const std::function<bool()> m_cancelled;
    TriangleSelectorPreparationScope* m_previous;
    uint64_t m_steps = 0u;
    Phase m_phase = Phase::Geometry;
};
}
