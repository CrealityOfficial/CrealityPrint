#pragma once

// TEST ONLY. This header is included solely by generated experimental copies.
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <cstdio>
#include <functional>
#include <map>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace receiver_export_experiment {
struct Counters {
    std::atomic<unsigned long long> requests{0}, full_passes{0}, layer_visits{0}, hits{0}, fences{0};
    void reset() { requests = 0; full_passes = 0; layer_visits = 0; hits = 0; fences = 0; }
};
inline Counters counters;
inline bool enabled()
{
    const char* value = std::getenv("RECEIVER_EXPERIMENT_REUSE");
    return value && *value == '1';
}

// The source object and its native receipt must outlive this synchronous call.
// Only a successful whole-stack observation is shared; no production scope is
// retained. Every layer/member/dispatch check still runs in the original code.
class Batch {
    using Key = std::pair<const void*, const void*>;
    struct Less {
        bool operator()(const Key& a, const Key& b) const noexcept {
            const std::less<const void*> less;
            return less(a.first, b.first) || (a.first == b.first && less(a.second, b.second));
        }
    };
    inline static thread_local Batch* current = nullptr;
    Batch* previous = current;
    const bool reuse = enabled();
    std::map<Key, std::function<bool()>, Less> closing_checks;

    Batch() { current = this; }
    ~Batch() { current = previous; }
    Batch(const Batch&) = delete;
    Batch& operator=(const Batch&) = delete;

    void finish() {
        for (const auto& entry : closing_checks) {
            ++counters.fences;
            if (!entry.second())
                throw std::logic_error("Experimental layer batch source changed before publication.");
        }
    }
public:
    template<class Work> static auto run(Work&& work) {
        Batch batch;
        if constexpr (std::is_void_v<std::invoke_result_t<Work>>) {
            std::forward<Work>(work)();
            batch.finish();
        } else {
            auto result = std::forward<Work>(work)();
            batch.finish(); // Throws before a LayerResult can leave process_layer.
            return result;
        }
    }

    template<class Verify, class Fence>
    static bool check(const void* owner, const void* receipt, Verify&& verify, Fence&& fence) {
        ++counters.requests;
        if (!current || !current->reuse) return std::forward<Verify>(verify)();
        const Key key{owner, receipt};
        if (current->closing_checks.find(key) != current->closing_checks.end()) {
            ++counters.hits;
            return true;
        }
        if (!std::forward<Verify>(verify)()) return false;
        current->closing_checks.emplace(key, std::forward<Fence>(fence));
        return true;
    }
};

template<class Verify, class Fence>
bool checked_stack(const void* owner, const void* receipt, Verify&& verify, Fence&& fence)
{
    return Batch::check(owner, receipt, std::forward<Verify>(verify), std::forward<Fence>(fence));
}

struct ExportMeasurement {
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    ExportMeasurement() { counters.reset(); }
    ~ExportMeasurement() {
        const char* path = std::getenv("RECEIVER_EXPERIMENT_METRICS");
        if (!path) return;
        if (auto* file = std::fopen(path, "wb")) {
            const double milliseconds = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - started).count();
            std::fprintf(file, "{\"reuse\":%s,\"export_ms\":%.6f,\"requests\":%llu,"
                "\"full_passes\":%llu,\"layer_visits\":%llu,\"hits\":%llu,\"fences\":%llu}\n",
                enabled() ? "true" : "false", milliseconds, counters.requests.load(),
                counters.full_passes.load(), counters.layer_visits.load(), counters.hits.load(), counters.fences.load());
            std::fclose(file);
        }
    }
};
}
