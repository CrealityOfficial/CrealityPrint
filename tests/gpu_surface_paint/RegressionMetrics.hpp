#ifndef GPU_PAINT_TEST_REGRESSION_METRICS_HPP
#define GPU_PAINT_TEST_REGRESSION_METRICS_HPP

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#endif

// Test-side telemetry: real CPU process counters and separately named queue
// accounting. OS high-water counters are process lifetime peaks, not measured
// per-operation peaks. Checkpoint peaks may miss allocations between samples.
// There is deliberately no fabricated GPU/GL memory or hardware timing data.
namespace GpuPaintTest {

struct ProcessMemory {
    std::optional<uint64_t> resident_bytes;
    std::optional<uint64_t> private_bytes;
    std::optional<uint64_t> lifetime_peak_resident_bytes;
};

inline ProcessMemory process_memory()
{
    ProcessMemory result;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters))) {
        result.resident_bytes = uint64_t(counters.WorkingSetSize);
        result.private_bytes = uint64_t(counters.PrivateUsage);
        result.lifetime_peak_resident_bytes = uint64_t(counters.PeakWorkingSetSize);
    }
#elif defined(__linux__)
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        const auto read_kib = [&line](const char* prefix) -> std::optional<uint64_t> {
            if (line.compare(0, std::char_traits<char>::length(prefix), prefix) != 0)
                return {};
            const auto start = line.find_first_of("0123456789");
            if (start == std::string::npos) return {};
            return uint64_t(std::stoull(line.substr(start))) * 1024u;
        };
        if (const auto value = read_kib("VmRSS:")) result.resident_bytes = value;
        if (const auto value = read_kib("VmHWM:")) result.lifetime_peak_resident_bytes = value;
    }
#endif
    return result;
}

inline void json_string(std::ostream& out, const std::string& value)
{
    out << '"';
    for (const unsigned char character : value) {
        switch (character) {
        case '"': out << "\\\""; break;
        case '\\': out << "\\\\"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (character < 0x20u)
                out << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                    << unsigned(character) << std::dec << std::setfill(' ');
            else
                out << character;
        }
    }
    out << '"';
}

inline void json_optional(std::ostream& out, const std::optional<uint64_t>& value)
{
    if (value) out << *value; else out << "null";
}

inline void json_memory(std::ostream& out, const ProcessMemory& memory)
{
    out << "{\"resident_bytes\":";
    json_optional(out, memory.resident_bytes);
    out << ",\"private_bytes\":";
    json_optional(out, memory.private_bytes);
    out << ",\"lifetime_peak_resident_bytes\":";
    json_optional(out, memory.lifetime_peak_resident_bytes);
    out << '}';
}

struct Checkpoint {
    std::string phase;
    double elapsed_ms = 0.0;
    ProcessMemory process;
    uint64_t queue_accounted_bytes = 0u;
    uint64_t queue_pending_count = 0u;
    std::optional<uint64_t> paint_host_accounted_bytes;
};

struct CaseMetrics {
    using Clock = std::chrono::steady_clock;
    std::string name;
    bool passed = false;
    std::string failure;
    Clock::time_point start = Clock::now();
    double elapsed_ms = 0.0;
    std::vector<Checkpoint> checkpoints;

    void sample(const char* phase, uint64_t queue_bytes = 0u, uint64_t pending_count = 0u)
    {
        const auto now = Clock::now();
        checkpoints.push_back({phase,
            std::chrono::duration<double, std::milli>(now - start).count(),
            process_memory(), queue_bytes, pending_count, {}});
    }

    void sample_host(const char* phase, uint64_t paint_host_bytes)
    {
        sample(phase);
        checkpoints.back().paint_host_accounted_bytes = paint_host_bytes;
    }
};

class RegressionMetrics {
public:
    explicit RegressionMetrics(std::string suite,
        std::string scope = "CPU input-policy and real queue; no wx events, GL execution, GPU memory or model benchmark")
        : m_suite(std::move(suite)), m_scope(std::move(scope)) {}

    template<class Function>
    void run(const char* name, Function&& function)
    {
        CaseMetrics result;
        result.name = name;
        result.sample("before");
        try {
            function(result);
            result.passed = true;
        } catch (const std::exception& error) {
            result.failure = error.what();
        } catch (...) {
            result.failure = "unknown exception";
        }
        result.sample("after");
        result.elapsed_ms = std::chrono::duration<double, std::milli>(
            CaseMetrics::Clock::now() - result.start).count();
        std::cout << (result.passed ? "PASS " : "FAIL ") << result.name
            << " (" << result.elapsed_ms << " ms)";
        if (!result.passed) std::cout << ": " << result.failure;
        std::cout << '\n';
        m_cases.push_back(std::move(result));
    }

    bool passed() const
    {
        return !m_cases.empty() && std::all_of(m_cases.begin(), m_cases.end(),
            [](const CaseMetrics& result) { return result.passed; });
    }

    void write(const std::filesystem::path& path) const
    {
        if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path, std::ios::trunc);
        if (!out) throw std::runtime_error("cannot write regression metrics: " + path.string());
        out << std::setprecision(12) << "{\n  \"schema_version\":1,\n  \"suite\":";
        json_string(out, m_suite);
        out << ",\n  \"scope\":";
        json_string(out, m_scope);
        out << ',';
        out << "\n  \"timing_method\":\"steady_clock wall time including checkpoint instrumentation\",";
        out << "\n  \"memory_method\":\"OS CPU process counters at explicit checkpoints; lifetime peaks are not per-case peaks\",";
        out << "\n  \"performance_baseline\":null,\n  \"performance_threshold_enforced\":false,";
#ifdef _WIN32
        out << "\n  \"platform\":\"windows\",\n  \"process_memory_api\":\"GetProcessMemoryInfo\",";
#elif defined(__linux__)
        out << "\n  \"platform\":\"linux\",\n  \"process_memory_api\":\"/proc/self/status\",";
#else
        out << "\n  \"platform\":\"other\",\n  \"process_memory_api\":null,";
#endif
#ifdef GPU_PAINT_TEST_BUILD_CONFIG
        out << "\n  \"build_configuration\":";
        json_string(out, GPU_PAINT_TEST_BUILD_CONFIG);
        out << ',';
#endif
        out << "\n  \"passed\":" << (passed() ? "true" : "false") << ",\n  \"cases\":[";
        for (size_t index = 0; index < m_cases.size(); ++index) {
            const auto& result = m_cases[index];
            if (index) out << ',';
            out << "\n    {\"name\":";
            json_string(out, result.name);
            out << ",\"passed\":" << (result.passed ? "true" : "false")
                << ",\"elapsed_ms\":" << result.elapsed_ms << ",\"failure\":";
            json_string(out, result.failure);
            uint64_t queue_peak = 0u, pending_peak = 0u;
            std::optional<uint64_t> sampled_resident_peak;
            std::optional<uint64_t> paint_host_peak;
            for (const auto& checkpoint : result.checkpoints) {
                queue_peak = std::max(queue_peak, checkpoint.queue_accounted_bytes);
                pending_peak = std::max(pending_peak, checkpoint.queue_pending_count);
                if (checkpoint.paint_host_accounted_bytes)
                    paint_host_peak = std::max(paint_host_peak.value_or(0u), *checkpoint.paint_host_accounted_bytes);
                if (checkpoint.process.resident_bytes)
                    sampled_resident_peak = std::max(sampled_resident_peak.value_or(0u),
                        *checkpoint.process.resident_bytes);
            }
            out << ",\"queue_peak_accounted_bytes\":" << queue_peak
                << ",\"queue_peak_pending_count\":" << pending_peak
                << ",\"sampled_peak_resident_bytes\":";
            json_optional(out, sampled_resident_peak);
            out << ",\"paint_host_peak_accounted_bytes\":";
            json_optional(out, paint_host_peak);
            out << ",\"checkpoints\":[";
            for (size_t point = 0; point < result.checkpoints.size(); ++point) {
                const auto& checkpoint = result.checkpoints[point];
                if (point) out << ',';
                out << "{\"phase\":";
                json_string(out, checkpoint.phase);
                out << ",\"elapsed_ms\":" << checkpoint.elapsed_ms
                    << ",\"queue_accounted_bytes\":" << checkpoint.queue_accounted_bytes
                    << ",\"queue_pending_count\":" << checkpoint.queue_pending_count
                    << ",\"paint_host_accounted_bytes\":";
                json_optional(out, checkpoint.paint_host_accounted_bytes);
                out << ",\"process\":";
                json_memory(out, checkpoint.process);
                out << '}';
            }
            out << "]}";
        }
        out << "\n  ]\n}\n";
        if (!out) throw std::runtime_error("failed to write regression metrics: " + path.string());
    }

private:
    std::string m_suite;
    std::string m_scope;
    std::vector<CaseMetrics> m_cases;
};

} // namespace GpuPaintTest
#endif
