#include "libslic3r/SurfacePaint/SurfacePaintBackgroundWork.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include "test_async_callbacks.ipp"

void test_backup_callback_lifetime();

namespace {
using namespace std::chrono_literals;
using Slic3r::SurfacePaintBackgroundWorkControl;

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

// Always wake and join the real worker, including assertion paths. The control
// and cancellation flag outlive every access made by that worker.
class WaitingWorker {
public:
    explicit WaitingWorker(SurfacePaintBackgroundWorkControl& control)
        : m_control(control), m_started(m_entered.get_future()), m_result(m_finished.get_future()),
          m_thread([this] {
              m_entered.set_value();
              m_finished.set_value(m_control.wait(&m_cancelled));
          })
    {}

    ~WaitingWorker()
    {
        m_cancelled.store(true, std::memory_order_relaxed);
        m_control.resume();
        m_thread.join();
    }

    void entered()
    {
        require(m_started.wait_for(1s) == std::future_status::ready,
            "background worker did not start");
    }

    void still_waiting()
    {
        require(m_result.wait_for(8ms) == std::future_status::timeout,
            "paused background work proceeded before resume/cancellation");
    }

    void cancel() { m_cancelled.store(true, std::memory_order_relaxed); }

    bool result()
    {
        require(m_result.wait_for(250ms) == std::future_status::ready,
            "background wait did not react promptly to resume/cancellation");
        return m_result.get();
    }

private:
    SurfacePaintBackgroundWorkControl& m_control;
    std::atomic<bool> m_cancelled{false};
    std::promise<void> m_entered;
    std::future<void> m_started;
    std::promise<bool> m_finished;
    std::future<bool> m_result;
    std::thread m_thread;
};

void test_unpaused_fast_path()
{
    SurfacePaintBackgroundWorkControl control;
    require(!control.paused(), "a fresh control unexpectedly paused work");
    const auto begin = std::chrono::steady_clock::now();
    for (unsigned i = 0; i != 512; ++i)
        require(control.wait(), "unpaused work did not proceed");
    require(std::chrono::steady_clock::now() - begin < 250ms,
        "unpaused work repeatedly slept instead of taking the fast path");

    std::atomic<bool> cancelled{true};
    require(!control.wait(&cancelled), "pre-cancelled work took the fast path");
}

void test_pause_resume()
{
    SurfacePaintBackgroundWorkControl control;
    control.pause_for_ms(10'000);
    require(control.paused(), "pause did not become visible");
    WaitingWorker worker(control);
    worker.entered();
    worker.still_waiting();
    control.resume();
    require(worker.result(), "resumed work was reported as cancelled");
    require(!control.paused() && control.wait(), "resume left a stale pause deadline");
}

void test_async_cancellation()
{
    SurfacePaintBackgroundWorkControl control;
    control.pause_for_ms(10'000);
    WaitingWorker worker(control);
    worker.entered();
    worker.still_waiting();
    worker.cancel();
    require(!worker.result(), "asynchronous cancellation admitted background work");
    require(control.paused(), "cancellation unexpectedly changed the GUI pause deadline");
}

void test_later_deadline_survives_shorter_requests()
{
    SurfacePaintBackgroundWorkControl control;
    control.pause_for_ms(10'000);
    // Short/no-delay requests must not revoke another caller's longer quiet
    // window. No test waits for that long deadline to expire.
    std::thread short_request([&] {
        for (unsigned i = 0; i != 512; ++i) control.pause_for_ms(i % 2);
    });
    short_request.join();
    require(control.paused(), "a shorter request replaced a later deadline");
    WaitingWorker worker(control);
    worker.entered();
    worker.still_waiting();
    control.resume();
    require(worker.result(), "explicit resume did not revoke the retained deadline");
}

void test_overflow_pause_can_be_resumed()
{
    SurfacePaintBackgroundWorkControl control;
    control.pause_for_ms(std::numeric_limits<uint64_t>::max());
    control.pause_for_ms(0);
    require(control.paused(), "an overflowing pause wrapped into an expired deadline");
    control.resume();
    require(control.wait(), "an overflow-safe pause could not be resumed");
}
} // namespace

int main()
{
    try {
        test_async_callback_registry_regression::run();
        test_backup_callback_lifetime();
        test_unpaused_fast_path();
        test_pause_resume();
        test_async_cancellation();
        test_later_deadline_survives_shorter_requests();
        test_overflow_pause_can_be_resumed();
        std::cout << "background work pause/resume/cancellation regressions passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
