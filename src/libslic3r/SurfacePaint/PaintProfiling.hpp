#ifndef libslic3r_PaintProfiling_hpp_
#define libslic3r_PaintProfiling_hpp_

#include <boost/log/trivial.hpp>
#include <boost/filesystem.hpp>
#include <boost/system/error_code.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace Slic3r::PaintProfiling {

#ifndef ENABLE_MODEL_PAINT_PROFILING
#define ENABLE_MODEL_PAINT_PROFILING 1
#endif

inline bool compile_time_enabled()
{
    return ENABLE_MODEL_PAINT_PROFILING != 0;
}

inline bool runtime_enabled()
{
    static const bool enabled = []() {
        // Temporary local override: keep paint profiling always on for this workspace build.
        // We still allow an explicit environment variable to turn it off if needed.
        if (const char *value = std::getenv("CREALITY_PAINT_PROFILE"); value != nullptr) {
            const std::string env_value(value);
            if (env_value == "0" || env_value == "false" || env_value == "FALSE" || env_value == "off" || env_value == "OFF")
                return false;
        }

        return true;
    }();

    return enabled;
}

inline std::string default_log_file_path()
{
    namespace fs = boost::filesystem;

    const char *base_dir_env = nullptr;
    for (const char *candidate : { "LOCALAPPDATA", "APPDATA", "TEMP", "TMP" }) {
        if (const char *value = std::getenv(candidate); value != nullptr && *value != '\0') {
            base_dir_env = value;
            break;
        }
    }

    boost::system::error_code ec;
    fs::path base_dir = base_dir_env != nullptr ? fs::path(base_dir_env) : fs::temp_directory_path(ec);
    if (base_dir.empty())
        return std::string();

    fs::path log_dir = base_dir / "CrealityPrint" / "paint_profile";
    fs::create_directories(log_dir, ec);
    return (log_dir / "paint_profile.log").make_preferred().string();
}

inline bool enabled()
{
    return compile_time_enabled() && runtime_enabled();
}

// P3-W6 display-only AA switch. It is sampled once per process so a live
// renderer cannot change its lookup semantics mid-frame. The switch affects
// only fragment color filtering; label textures, dirty deltas, and committed
// state hashes remain untouched. Absent or unrecognized values keep AA enabled.
inline bool gpu_paint_sparse_preview_display_aa_enabled()
{
    static const bool enabled = []() {
        const char *value = std::getenv("CREALITY_GPU_PAINT_SPARSE_PREVIEW_AA");
        if (value == nullptr)
            return true;
        const std::string text(value);
        return !(text == "0" || text == "false" || text == "FALSE" ||
                 text == "off" || text == "OFF" || text == "no" || text == "NO");
    }();
    return enabled;
}

// Stable FNV-1a diagnostic hash for committed categorical paint values. This
// identifies state for Observe A/B comparisons only; it is not a persistent
// object identity, serialization checksum, or synchronization primitive.
inline uint64_t committed_paint_state_hash(const std::vector<uint32_t> &source_facet_states,
                                           const std::vector<uint32_t> &domain_cell_states)
{
    uint64_t hash = 1469598103934665603ull;
    const auto append = [&](uint32_t value) {
        for (unsigned int shift = 0; shift < 32; shift += 8) {
            hash ^= static_cast<uint8_t>((value >> shift) & 0xffu);
            hash *= 1099511628211ull;
        }
    };
    append(static_cast<uint32_t>(source_facet_states.size()));
    for (uint32_t value : source_facet_states)
        append(value);
    append(0xffffffffu);
    append(static_cast<uint32_t>(domain_cell_states.size()));
    for (uint32_t value : domain_cell_states)
        append(value);
    return hash;
}

// Hashes a strictly validated dirty delta in publication order. Matching base
// state and delta hashes prove that Observe supplied identical input to the
// existing deterministic commit transaction, without letting diagnostics read
// or modify selector internals.
inline uint64_t validated_paint_delta_hash(const std::vector<uint32_t> &dirty_facet_ids,
                                           const std::vector<uint32_t> &dirty_cell_ids,
                                           const std::vector<uint32_t> &dirty_cell_states)
{
    uint64_t hash = committed_paint_state_hash(dirty_facet_ids, dirty_cell_ids);
    for (uint32_t value : dirty_cell_states) {
        for (unsigned int shift = 0; shift < 32; shift += 8) {
            hash ^= static_cast<uint8_t>((value >> shift) & 0xffu);
            hash *= 1099511628211ull;
        }
    }
    return hash;
}

inline constexpr uint64_t kRaycastThresholdUs      = 500;
inline constexpr uint64_t kSelectPatchThresholdUs  = 1000;
inline constexpr uint64_t kPatchRebuildThresholdUs = 2000;
inline constexpr uint64_t kCommitThresholdUs       = 1000;
inline constexpr uint64_t kAnnotationThresholdUs   = 1000;

inline const char *bool_flag(bool value)
{
    return value ? "1" : "0";
}

inline uint64_t timestamp_us()
{
    using clock = std::chrono::steady_clock;
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(clock::now().time_since_epoch()).count());
}

inline uint64_t sequence_id()
{
    static std::atomic<uint64_t> sequence { 0 };
    return ++ sequence;
}

inline uint64_t thread_id()
{
    return uint64_t(std::hash<std::thread::id>{}(std::this_thread::get_id()));
}

inline uint64_t process_id()
{
#ifdef _WIN32
    return static_cast<uint64_t>(::GetCurrentProcessId());
#else
    return static_cast<uint64_t>(::getpid());
#endif
}

inline std::string env_or_empty(const char *name)
{
    if (const char *value = std::getenv(name); value != nullptr)
        return std::string(value);
    return std::string();
}

inline std::string sanitize_value(std::string value)
{
    for (char &ch : value) {
        switch (ch) {
        case ' ':
            ch = '_';
            break;
        case '\t':
            ch = '_';
            break;
        case '\r':
            ch = '_';
            break;
        case '\n':
            ch = '_';
            break;
        default:
            break;
        }
    }

    return value;
}

inline std::string current_working_directory()
{
    boost::system::error_code ec;
    boost::filesystem::path path = boost::filesystem::current_path(ec);
    if (ec)
        return std::string();
    return path.make_preferred().string();
}

inline std::string current_executable_path()
{
#ifdef _WIN32
    std::vector<char> buffer(MAX_PATH, '\0');
    for (;;) {
        const DWORD size = ::GetModuleFileNameA(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (size == 0)
            return std::string();
        if (size < buffer.size() - 1)
            return boost::filesystem::path(std::string(buffer.data(), size)).make_preferred().string();
        buffer.resize(buffer.size() * 2, '\0');
    }
#else
    std::vector<char> buffer(1024, '\0');
    for (;;) {
        const ssize_t size = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
        if (size < 0)
            return std::string();
        if (static_cast<size_t>(size) < buffer.size() - 1)
            return boost::filesystem::path(std::string(buffer.data(), static_cast<size_t>(size))).make_preferred().string();
        buffer.resize(buffer.size() * 2, '\0');
    }
#endif
}

inline std::string build_sibling_log_file_path()
{
    namespace fs = boost::filesystem;

    const fs::path executable(current_executable_path());
    // Development presets place the executable at <preset>/build/src/<config>/.
    // Keep the profiling log beside build, matching the prototype layout.
    const fs::path build_dir = executable.parent_path().parent_path().parent_path();
    if (executable.empty() || build_dir.filename() != "build" ||
        build_dir.parent_path().empty())
        return std::string();

    return (build_dir.parent_path() / "paint_profile.log").make_preferred().string();
}

inline std::string log_file_path()
{
    static const std::string path = []() {
        namespace fs = boost::filesystem;

        if (const char *override_file = std::getenv("CREALITY_PAINT_PROFILE_FILE"); override_file != nullptr && *override_file != '\0') {
            fs::path file_path(override_file);
            boost::system::error_code ec;
            if (!file_path.parent_path().empty())
                fs::create_directories(file_path.parent_path(), ec);
            return file_path.make_preferred().string();
        }

        if (const std::string build_sibling_path = build_sibling_log_file_path();
            !build_sibling_path.empty()) {
            fs::path file_path(build_sibling_path);
            boost::system::error_code ec;
            if (!file_path.parent_path().empty())
                fs::create_directories(file_path.parent_path(), ec);
            return file_path.make_preferred().string();
        }

        return default_log_file_path();
    }();

    return path;
}

// Per-thread counters allow a callback to separate its own telemetry cost
// without logging recursively or attributing another worker's I/O to the GUI.
struct ThreadLogCost {
    uint64_t calls = 0u, wall_us = 0u, file_us = 0u, sink_us = 0u;
};
inline ThreadLogCost& thread_log_cost()
{
    static thread_local ThreadLogCost cost;
    return cost;
}
struct ScopedLogCost {
    uint64_t start = timestamp_us();
    ~ScopedLogCost() {
        ++thread_log_cost().calls;
        thread_log_cost().wall_us += timestamp_us() - start;
    }
};

inline void append_log_file_line(const std::string &line, bool flush = true)
{
    static std::mutex file_mutex;

    const std::string &path = log_file_path();
    if (path.empty())
        return;

    const uint64_t started = timestamp_us();
    std::lock_guard<std::mutex> lock(file_mutex);

    static std::ofstream stream(path, std::ios::out | std::ios::app);
    if (!stream.is_open())
        return;

    stream << "[paint_prof] " << line << '\n';
    if (flush) stream.flush();
    thread_log_cost().file_us += timestamp_us() - started;
}

inline uint64_t session_id()
{
    static const uint64_t value = []() {
        return timestamp_us() ^ (thread_id() << 1) ^ (process_id() << 32);
    }();
    return value;
}

template <typename Builder> inline void build_log_line(std::ostringstream &oss, Builder &&builder)
{
    oss << "fmt=kv"
        << " trace=paint"
        << " clock=steady_us"
        << " seq=" << sequence_id()
        << " ts_us=" << timestamp_us()
        << " pid=" << process_id()
        << " tid=" << thread_id()
        << " ";
    builder(oss);
}

// Diagnostics must never become part of a paint transaction's failure
// surface. In particular, Authority publication has allocation-free commit
// points followed by telemetry; an ostringstream/file/logger allocation after
// that point may be dropped, but must not unwind across the published state.
template <typename Builder> inline void log_debug_if(uint64_t elapsed_us, uint64_t threshold_us, Builder &&builder) noexcept
{
    try {
        if (!enabled() || elapsed_us < threshold_us)
            return;
        const ScopedLogCost cost;
        std::ostringstream oss;
        build_log_line(oss, std::forward<Builder>(builder));
        append_log_file_line(oss.str());
        const uint64_t sink_started = timestamp_us();
        BOOST_LOG_TRIVIAL(debug) << "[paint_prof] " << oss.str();
        thread_log_cost().sink_us += timestamp_us() - sink_started;
    } catch (...) {
        // Paint remains authoritative; only optional telemetry is lost.
    }
}

template <typename Builder> inline void log_info(Builder &&builder) noexcept
{
    try {
        if (!enabled())
            return;
        const ScopedLogCost cost;
        std::ostringstream oss;
        build_log_line(oss, std::forward<Builder>(builder));
        append_log_file_line(oss.str());
        const uint64_t sink_started = timestamp_us();
        BOOST_LOG_TRIVIAL(info) << "[paint_prof] " << oss.str();
        thread_log_cost().sink_us += timestamp_us() - sink_started;
    } catch (...) {
        // Never let diagnostics split Store/registry/selector publication.
    }
}

// High-frequency timeline evidence uses the existing bounded stream buffer.
// Ordinary status/commit records still flush it; no extra log worker or queue.
template <typename Builder> inline void log_timing(Builder &&builder) noexcept
{
    try {
        if (!enabled()) return;
        const ScopedLogCost cost;
        std::ostringstream oss;
        build_log_line(oss, std::forward<Builder>(builder));
        append_log_file_line(oss.str(), false);
    } catch (...) {}
}

// Owner-thread wait diagnostics. Fixed state, no worker/queue and no per-event
// heap storage. Nested event/render/idle spans overlap and must not be summed.
inline bool wait_trace_enabled()
{
    static const bool requested = [] {
        const char* value = std::getenv("CREALITY_GPU_PAINT_WAIT_TRACE");
        return !value || std::string(value) != "0";
    }();
    return requested && enabled();
}
inline uint64_t native_thread_id()
{
#ifdef _WIN32
    return ::GetCurrentThreadId();
#else
    return thread_id();
#endif
}
inline int debugger_attached()
{
#ifdef _WIN32
    return ::IsDebuggerPresent() ? 1 : 0;
#else
    return -1; // Unknown, not an assertion that no debugger is attached.
#endif
}
struct GuiWaitTraceState {
    uint64_t stroke = 0u, last_stroke = 0u, generation = 0u;
    uint64_t spans = 0u, dropped = 0u;
};
inline GuiWaitTraceState& gui_wait_trace_state()
{
    static thread_local GuiWaitTraceState state;
    return state;
}
inline void begin_gui_wait_trace(uint64_t stroke)
{
    auto& state = gui_wait_trace_state();
    if (!wait_trace_enabled() || !stroke || state.stroke == stroke) return;
    ++state.generation;
    state.stroke = state.last_stroke = stroke;
    state.spans = state.dropped = 0u;
}
inline void end_gui_wait_trace(uint64_t stroke)
{
    auto& state = gui_wait_trace_state();
    if (state.stroke == stroke) state.stroke = 0u;
}
struct GuiWaitScope {
    const char* operation;
    int event_type, event_id;
    uintptr_t handler;
    uint64_t start = 0u, stroke = 0u, generation = 0u;
    explicit GuiWaitScope(const char* name, int type = 0, int id = 0, uintptr_t target = 0u)
        : operation(name), event_type(type), event_id(id), handler(target)
    {
        if (!wait_trace_enabled()) return;
        start = timestamp_us();
        const auto& state = gui_wait_trace_state();
        stroke = state.stroke; generation = state.generation;
    }
    ~GuiWaitScope()
    {
        if (!start) return;
        auto& state = gui_wait_trace_state();
        // Also cover the input event which started a stroke inside this scope.
        const uint64_t owner = stroke ? stroke :
            (state.generation != generation ? state.last_stroke : state.stroke);
        if (!owner) return;
        const uint64_t finished = timestamp_us();
        if (finished - start < 2000u) return;
        if (state.spans >= 512u) { ++state.dropped; return; }
        ++state.spans;
        log_timing([&](auto& log) {
            log << "phase=gpu_paint_gui_span stroke_id=" << owner
                << " operation=" << operation << " begin_us=" << start
                << " end_us=" << finished << " wall_us=" << finished - start
                << " event_type=" << event_type << " event_id=" << event_id
                << " handler=" << handler << " native_tid=" << native_thread_id()
                << " debugger_attached=" << debugger_attached()
                << " overlapping_scopes=1 long_span_limit=512 dropped=" << state.dropped;
        });
    }
    GuiWaitScope(const GuiWaitScope&) = delete;
    GuiWaitScope& operator=(const GuiWaitScope&) = delete;
};

inline void log_session_end_atexit();

inline void log_session_begin(const std::string &exe_path, const std::string &cwd)
{
    if (!enabled())
        return;

    static std::atomic<bool> logged { false };
    bool expected = false;
    if (!logged.compare_exchange_strong(expected, true))
        return;

    log_info([&](auto &log) {
        log << "phase=session_begin"
            << " session_id=" << session_id()
            << " compile_enabled=" << bool_flag(compile_time_enabled())
            << " runtime_enabled=" << bool_flag(runtime_enabled())
            << " log_file=" << sanitize_value(log_file_path())
            << " exe_path=" << sanitize_value(exe_path)
            << " cwd=" << sanitize_value(cwd)
            << " env_CREALITY_PAINT_PROFILE=" << sanitize_value(env_or_empty("CREALITY_PAINT_PROFILE"))
            << " env_CREALITY_PAINT_PROFILE_FILE=" << sanitize_value(env_or_empty("CREALITY_PAINT_PROFILE_FILE"))
            << " env_CREALITY_GPU_PAINT_OBSERVE=" << sanitize_value(env_or_empty("CREALITY_GPU_PAINT_OBSERVE"))
            << " env_CREALITY_GPU_PAINT_NATIVE_PROGRESS=" << sanitize_value(env_or_empty("CREALITY_GPU_PAINT_NATIVE_PROGRESS"))
            << " env_CREALITY_GPU_PAINT_WAIT_TRACE=" << sanitize_value(env_or_empty("CREALITY_GPU_PAINT_WAIT_TRACE"))
            << " debugger_attached=" << debugger_attached()
            << " env_CREALITY_GPU_PAINT_HIERARCHY_LOD_HEATMAP=" << sanitize_value(env_or_empty("CREALITY_GPU_PAINT_HIERARCHY_LOD_HEATMAP"))
            << " env_CREALITY_GPU_PAINT_HIERARCHY_ERROR_COLOR=" << sanitize_value(env_or_empty("CREALITY_GPU_PAINT_HIERARCHY_ERROR_COLOR"))
            << " env_CREALITY_GPU_PAINT_SPARSE_PREVIEW_AA=" << sanitize_value(env_or_empty("CREALITY_GPU_PAINT_SPARSE_PREVIEW_AA"))
            << " env_SLIC3R_RESOURCES_DIR=" << sanitize_value(env_or_empty("SLIC3R_RESOURCES_DIR"));
    });
    // Register after the first log initializes its function-local statics and
    // Boost.Log core. Exit callbacks run in reverse order; session_end must
    // run before those dependencies are destroyed (also in standalone tests).
    std::atexit(&log_session_end_atexit);
}

inline void log_session_end(const char *reason)
{
    if (!enabled())
        return;

    log_info([&](auto &log) {
        log << "phase=session_end"
            << " session_id=" << session_id()
            << " reason=" << sanitize_value(reason != nullptr ? std::string(reason) : std::string("unknown"));
    });
}

inline void log_session_end_atexit()
{
    log_session_end("atexit");
}

struct SessionAutoLogger {
    SessionAutoLogger()
    {
        if (!compile_time_enabled() || !runtime_enabled())
            return;
        log_session_begin(current_executable_path(), current_working_directory());
    }
};

inline const SessionAutoLogger g_session_auto_logger {};

} // namespace Slic3r::PaintProfiling

#endif // libslic3r_PaintProfiling_hpp_
