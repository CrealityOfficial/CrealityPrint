#ifndef slic3r_Diagnostics_CliProfiler_hpp_
#define slic3r_Diagnostics_CliProfiler_hpp_

#include <cstdlib>
#include <cstdio>

#if defined(SLIC3R_DIAGNOSTICS_PERFORMANCE_ENABLED)
#include <chrono>
#include <thread>
#include <tracy/Tracy.hpp>
#endif

namespace Slic3r::Diagnostics {

// Drain CLI captures while worker threads are alive, not in DLL_PROCESS_DETACH.
class CliProfiler
{
public:
    explicit CliProfiler(bool cli_mode) noexcept : m_enabled(cli_mode) {}
    CliProfiler(const CliProfiler &) = delete;
    CliProfiler &operator=(const CliProfiler &) = delete;
    ~CliProfiler() noexcept { finish(); }

    bool wait_for_capture(unsigned timeout_ms = 10000) const noexcept
    {
        const char *required = std::getenv("CP_DIAGNOSTICS_TRACY_CAPTURE");
        if (!m_enabled || required == nullptr || required[0] != '1')
            return true; // Warmups and ordinary CLI calls need no collector.
#if defined(SLIC3R_DIAGNOSTICS_PERFORMANCE_ENABLED)
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!tracy::GetProfiler().IsConnected()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                std::fputs("DIAGNOSTICS_TRACY_CONNECT_TIMEOUT\n", stderr);
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::fputs("DIAGNOSTICS_TRACY_CONNECTED\n", stderr);
        return true;
#else
        std::fputs("DIAGNOSTICS_TRACY_UNAVAILABLE\n", stderr);
        return false;
#endif
    }

    bool finish(unsigned timeout_ms = 10000) noexcept
    {
        if (!m_enabled || m_finished)
            return m_ok;
        m_finished = true;
#if defined(SLIC3R_DIAGNOSTICS_PERFORMANCE_ENABLED)
        auto &profiler = tracy::GetProfiler();
        profiler.RequestShutdown();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!profiler.HasShutdownFinished()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                std::fputs("DIAGNOSTICS_TRACY_SHUTDOWN_TIMEOUT\n", stderr);
                return m_ok = false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::fputs("DIAGNOSTICS_TRACY_CLOSED\n", stderr);
#endif
        return m_ok;
    }

private:
    bool m_enabled;
    bool m_finished {false};
    bool m_ok {true};
};

} // namespace Slic3r::Diagnostics

#endif
