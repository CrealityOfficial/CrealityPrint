#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace Slic3r::GUI::PageFill::cpu_sparse {

class GeometryCheckpoint {
public:
    template<class Cancel, class Validate>
    void step(Cancel&& cancel, Validate&& validate)
    {
        cancel();
        if (m_since_check < 256u) ++m_since_check;
        if (m_since_check == 256u) {
            validate();
            m_since_check = 0u;
        }
    }
private:
    // Only bounded geometry work uses this batch; Page reads retain their
    // own version, deadline and pressure checks. Cancellation is never batched.
    uint32_t m_since_check = 0u;
};

class QueryDeadline {
public:
    using Clock = std::chrono::steady_clock;
    explicit QueryDeadline(Clock::time_point started,
        Clock::time_point absolute_deadline = Clock::time_point::max()) noexcept
        : m_deadline(std::min(started + std::chrono::seconds(30), absolute_deadline))
    {}
    bool expired(Clock::time_point now) const noexcept { return now >= m_deadline; }
private:
    Clock::time_point m_deadline;
};

} // namespace Slic3r::GUI::PageFill::cpu_sparse
