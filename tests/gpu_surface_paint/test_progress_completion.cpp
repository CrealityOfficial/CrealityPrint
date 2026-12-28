#include "slic3r/GUI/GpuSurfacePaint/Integration/ProgressWakeup.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/ConversionDisplay.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/ArchiveWorkerResult.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
using namespace Slic3r::GUI;
using namespace std::chrono_literals;
static void require(bool ok, const char* text) { if (!ok) throw std::runtime_error(text); }
static void check_archive_result_consumption()
{
    using Value = std::shared_ptr<int>;
    std::promise<std::unique_ptr<Value>> promise;
    auto pending = promise.get_future().share();
    auto readiness_observer = pending;
    auto value = std::make_shared<int>(7);
    std::weak_ptr<int> lifetime = value;
    promise.set_value(std::make_unique<Value>(std::move(value)));
    auto consumed = gpu_paint_take_archive_worker_result(pending);
    require(!pending.valid() && consumed && *consumed == 7,
            "successful archive consumption must re-enable checkpoint replay");
    consumed.reset();
    require(readiness_observer.valid() && lifetime.expired(),
            "a late completion notification must not pin a consumed archive");
    std::promise<std::unique_ptr<Value>> failed;
    pending = failed.get_future().share();
    readiness_observer = pending;
    std::thread worker([promise=std::move(failed)]() mutable {
        promise.set_exception_at_thread_exit(std::make_exception_ptr(Slic3r::SurfacePaintHostMemoryExceeded()));
    });
    worker.join();
    bool threw = false;
    try { (void)gpu_paint_take_archive_worker_result(pending); }
    catch (const Slic3r::SurfacePaintHostMemoryExceeded&) { threw = true; }
    require(threw && !pending.valid() && readiness_observer.valid(),
            "worker memory failure must invalidate checkpoint future before retry");
}
static void check_conversion_display()
{
    using Stage = GpuPaintConversionDisplay::Stage;
    GpuPaintConversionDisplay entry;
    require(!entry.reveal(0ms) && !entry.reveal(299ms), "fast painting should not flash a progress window");
    require(entry.reveal(300ms) && !entry.reveal(800ms), "only one reveal per conversion");
    require(entry.advance(2, 4, Stage::Prepare) == 500 &&
            entry.advance(1, 10, Stage::Prepare) == 500, "stage changes must not move backwards");
    require(entry.advance(10, 10, Stage::Prepare) == 999, "only successful completion can fill the bar");

    GpuPaintConversionDisplay remap;
    require(remap.advance(1, 1, Stage::RemapOut) == 500 && !remap.reveal(250ms) &&
            remap.advance(0, 1, Stage::RemapIn) == 500 && remap.reveal(310ms) &&
            remap.advance(1, 2, Stage::RemapIn) == 750, "palette changes share one clock and both stages");
    GpuPaintConversionDisplay exit;
    require(exit.advance(0, 0, Stage::Finish) == 0 &&
            exit.advance(1, 1, Stage::Finish) == 900 &&
            exit.advance(95, 100, Stage::Publish) == 950, "exit reserves room for scene publication");
}
static void check_exit_scene_wait()
{
    using Wait = GpuPaintSceneWait;
    using Result = Wait::Result;
    const auto start = std::chrono::steady_clock::time_point{};
    Wait exit;
    require(exit.poll(false, true, false, start) == Result::Waiting &&
            exit.poll(false, false, false, start + 1min) == Result::Waiting,
            "no receipt or timeout may release a live painter");
    require(exit.poll(true, false, false, start + 2min) == Result::Waiting &&
            exit.poll(true, false, true, start + 2min + 500ms) == Result::Waiting &&
            exit.poll(true, false, false, start + 2min + 1s) == Result::Waiting,
            "brief visibility changes must not accumulate hidden time");
    require(exit.poll(true, false, false, start + 2min + 3s) == Result::Hidden,
            "a hidden canvas must not trap the close dialog");

    Wait stalled;
    require(stalled.poll(true, false, true, start) == Result::Waiting &&
            stalled.poll(true, false, true, start + 5s) == Result::Waiting &&
            stalled.poll(true, false, true, start + 20s) == Result::TimedOut,
            "a visible canvas without a complete frame needs a bounded wait");
    Wait late;
    require(late.poll(true, false, true, start) == Result::Waiting &&
            late.poll(true, true, false, start + 1min) == Result::Presented,
            "a real presentation takes precedence over the display deadline");
}

int main() try {
    check_exit_scene_wait();
    check_conversion_display();
    check_archive_result_consumption();
    GpuPaintProgressWakeup::CompletionNotification retired;
    for (bool notify_before_arm : {false, true}) {
        std::promise<GpuPaintProgressDelivery> delivered;
        auto result = delivered.get_future();
        std::atomic<unsigned> calls {0};
        std::promise<void> prepared;
        auto ready = prepared.get_future().share();
        GpuPaintProgressWakeup wake([&](const auto& receipt) {
            if (calls.fetch_add(1) == 0) delivered.set_value(receipt);
        });
        auto complete = wake.CompletionNotifier();
        retired = complete;
        if (!notify_before_arm) require(wake.StartOnce(60000), "arm failed");
        complete([ready] { return ready.wait_for(0s) == std::future_status::ready; });
        if (notify_before_arm) require(wake.StartOnce(60000), "late arm failed");
        require(result.wait_for(25ms) == std::future_status::timeout,
                "completion fired before worker result became ready");
        std::thread worker([promise=std::move(prepared)]() mutable {
            promise.set_value_at_thread_exit();
            std::this_thread::sleep_for(25ms);
        });
        require(result.wait_for(5s) == std::future_status::ready,
                "completion did not replace long polling deadline");
        auto receipt = result.get();
        worker.join();
        require(std::string(receipt.wake_backend) == "worker_completion", "wrong wake source");
        require(calls == 1, "completion must remain one shot");
    }
    retired([] { return true; }); // old workers cannot access a destroyed GUI helper
    {
        std::atomic<unsigned> calls{0};
        std::weak_ptr<int> retained_result;
        const auto started = std::chrono::steady_clock::now();
        {
            GpuPaintProgressWakeup wake([&](const auto&) { ++calls; });
            auto result_owner = std::make_shared<int>(1);
            retained_result = result_owner;
            retired = wake.CompletionNotifier();
            retired([result_owner] { return false; });
            require(wake.StartOnce(60000), "cancelled worker deadline failed");
        }
        retired([] { return true; });
        require(retained_result.expired() && calls == 0 &&
                std::chrono::steady_clock::now() - started < 5s,
                "cancellation must release the unready result and revoke its notifier");
    }
    {
        std::promise<void> delivered; auto result=delivered.get_future();
        GpuPaintProgressWakeup wake([&](const auto&) { delivered.set_value(); });
        wake.CompletionNotifier()([] { return false; });
        require(wake.StartOnce(20) && result.wait_for(5s)==std::future_status::ready,
                "an unready result must not disable the fallback deadline");
    }
    {
        std::atomic<unsigned> calls{0}; std::promise<void> delivered; auto result=delivered.get_future();
        GpuPaintProgressWakeup wake([&](const auto&) {
            if (calls.fetch_add(1)==0) throw std::bad_alloc();
            delivered.set_value();
        });
        wake.CompletionNotifier()([] { return true; });
        require(wake.StartOnce(60000) && result.wait_for(5s)==std::future_status::ready,
                "failed completion delivery must retain cancellable retry");
    }
    std::cout << "progress completion lifecycle passed\n"; return 0;
} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
