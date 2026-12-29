#include "slic3r/Utils/TestAsyncCallbacks.hpp"
#include <array>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

namespace test_async_callback_registry_regression {
using Registry = Test::AsyncCallbackRegistry<std::function<void()>>;

inline void check(bool value, const char* reason)
{
    if (!value) throw std::runtime_error(reason);
}

inline void run()
{
    // The production registry, not a policy mirror. A burst of the exact same
    // command must keep every callback, irrespective of wall-clock resolution.
    Registry registry;
    std::vector<std::string> keys;
    std::vector<unsigned> delivered(2048u, 0u);
    for (size_t i = 0; i != delivered.size(); ++i)
        keys.push_back(registry.add("gpu_paint_test", [&, i] { ++delivered[i]; }));
    check(std::set<std::string>(keys.begin(), keys.end()).size() == keys.size() &&
          keys.front() == "gpu_paint_test#1" && keys.back() == "gpu_paint_test#2048",
          "same-command callbacks need unique monotonic identities");
    for (auto it = keys.rbegin(); it != keys.rend(); ++it) {
        auto callback = registry.take(*it);
        check(bool(callback), "a same-command callback was overwritten");
        callback();
        check(!registry.take(*it), "a callback was claimed twice");
    }
    for (unsigned count : delivered) check(count == 1u, "same-command delivery changed payload or lost a callback");
    check(registry.size() == 0u && !registry.take("unknown callback"), "registry failed to retire exact callback identities");

    unsigned reentered = 0u;
    const auto outer = registry.add("gpu_paint_test", [&] {
        const auto inner = registry.add("gpu_paint_test", [&] { ++reentered; });
        auto callback = registry.take(inner);
        check(bool(callback), "reentrant callback was deleted by the previous request");
        callback();
    });
    auto callback = registry.take(outer);
    check(registry.size() == 0u, "callback must be removed before invoking code that can send the next request");
    callback();
    check(reentered == 1u && registry.size() == 0u, "registry invoked application code while holding its mutex");

    auto capture = std::make_shared<unsigned>(7u);
    std::weak_ptr<unsigned> weak = capture;
    const auto retained = registry.add("state", [capture] { check(*capture == 7u, "callback capture changed"); });
    capture.reset();
    auto retained_callback = registry.take(retained);
    check(!weak.expired() && registry.size() == 0u, "claiming destroyed a callback before invocation");
    retained_callback(); retained_callback = {};
    check(weak.expired(), "retired callback retained its application captures");

    const auto throwing = registry.add("state", [] { throw std::runtime_error("expected callback exception"); });
    try { registry.take(throwing)(); check(false, "exception callback unexpectedly succeeded"); }
    catch (const std::runtime_error& error) {
        check(std::string(error.what()) == "expected callback exception", "unexpected callback exception");
    }
    check(registry.size() == 0u && !registry.take(throwing), "throwing callback remained claimable");

    constexpr size_t producers = 4u, per_producer = 256u, total = producers * per_producer;
    Registry concurrent;
    std::array<std::atomic<unsigned>, total> calls{};
    std::atomic<size_t> finished{0u};
    std::mutex queue_mutex;
    std::condition_variable changed;
    std::deque<std::string> pending;
    std::vector<std::thread> threads;
    for (size_t worker = 0u; worker != producers; ++worker)
        threads.emplace_back([&, worker] {
            for (size_t i = 0u; i != per_producer; ++i) {
                const size_t index = worker * per_producer + i;
                const auto key = concurrent.add("gpu_paint_test", [&, index] { calls[index].fetch_add(1u); });
                {
                    std::lock_guard<std::mutex> lock(queue_mutex);
                    // Duplicate delivery races another consumer for the exact
                    // same key. It must never claim another request's callback.
                    pending.push_back(key); pending.push_back(key);
                }
                changed.notify_all();
            }
            finished.fetch_add(1u); changed.notify_all();
        });
    for (size_t consumer = 0u; consumer != 2u; ++consumer)
        threads.emplace_back([&] {
            for (;;) {
                std::string key;
                {
                    std::unique_lock<std::mutex> lock(queue_mutex);
                    changed.wait(lock, [&] { return !pending.empty() || finished.load() == producers; });
                    if (pending.empty()) break;
                    key = std::move(pending.front()); pending.pop_front();
                }
                if (auto callback = concurrent.take(key)) callback();
            }
        });
    for (auto& thread : threads) thread.join();
    check(concurrent.size() == 0u, "concurrent callback registry leaked an outstanding GUI request");
    for (const auto& count : calls) check(count.load() == 1u, "cross-thread callback registration/claim was not exactly once");
}
} // namespace test_async_callback_registry_regression
