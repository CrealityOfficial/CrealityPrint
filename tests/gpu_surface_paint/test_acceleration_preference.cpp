#include "slic3r/GUI/GpuSurfacePaint/Policy/PaintPrewarm.hpp"
#include "libslic3r/AppConfig.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/Acceleration.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/CpuModeAdmission.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/WindowsPaintSupport.hpp"
#include "libslic3r/Thread.hpp"
#include "libslic3r/Utils.hpp"
#include <chrono>
#include <string>
#include <filesystem>
#include <iostream>
#include <stdexcept>

static void require(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

int main(int argc, char** argv)
{
    try {
        require(argc == 2 || argc == 3, "Pass the repository resources directory");
        Slic3r::set_resources_dir(argv[1]);
        const bool environment_disabled = argc == 3 && std::string(argv[2]) == "--environment-disabled";
        using Slic3r::GUI::gpu_paint_driver_blocked;
        constexpr auto p1000 = "Quadro P1000/PCIe/SSE2";
        constexpr auto driver = "4.5.0 NVIDIA 385.69";
        static_assert(gpu_paint_driver_blocked("NVIDIA Corporation", p1000, driver));
        static_assert(!gpu_paint_driver_blocked("NVIDIA Corporation", "Quadro P1000X", driver));
        static_assert(!gpu_paint_driver_blocked("NVIDIA Corporation", p1000, "4.5.0 NVIDIA 385.690"));
        static_assert(!gpu_paint_driver_blocked("NVIDIA Corporation", p1000, "4.6.0 NVIDIA 552.22"));
        static_assert(!gpu_paint_driver_blocked("Other", p1000, driver));
        using Slic3r::GUI::WindowsPaintIssue;
        using Slic3r::GUI::windows_paint_issue;
        static_assert(windows_paint_issue(false, "no_current_context") == WindowsPaintIssue::Environment);
        static_assert(windows_paint_issue(true, "no_current_context") == WindowsPaintIssue::NoContext);
        static_assert(windows_paint_issue(true, "compute_backend_unavailable") == WindowsPaintIssue::OpenGLVersion);
        static_assert(windows_paint_issue(true, "nvidia_p1000_385_69_shader_link_hang") == WindowsPaintIssue::BlockedDriver);
        static_assert(windows_paint_issue(true, "missing_gl_entry_point") == WindowsPaintIssue::MissingInterface);
        static_assert(windows_paint_issue(true, "insufficient_compute_resources") == WindowsPaintIssue::ComputeLimits);
        static_assert(windows_paint_issue(true, "supported") == WindowsPaintIssue::None);
        static_assert(windows_paint_issue(true, "future_gate_failure") == WindowsPaintIssue::Unknown);
        constexpr uint64_t gib = 1ull << 30;
        const Slic3r::SurfacePaintHostMemoryTelemetry ample{64u * gib, 24u * gib, true};
        Slic3r::SurfacePaintHostMemoryStats ledger;
        ledger.used_bytes = gib;
        ledger.limit_bytes = 16u * gib;
        const auto admit = [&](uint64_t facets, uint64_t vertices, uint64_t nibbles, uint64_t device) {
            return Slic3r::GUI::gpu_paint_admit_cpu_mode(ample, ledger, facets, vertices, nibbles, device);
        };
        require(admit(8'461'756u, 4'230'878u, 600'000u, 8u * gib).admitted,
                "Explicit CPU switch incorrectly inherited the emergency fallback's small task cap");
        require(admit(2'000'000, 1'000'000, 0, 8u * gib).gpu_bytes >= 2'000'000ull * 2u * 84u,
                "CPU mode estimate omitted the original P3N3 scene/painter render images");
        require(!admit(722, 362, UINT64_MAX, 8u * gib).admitted,
                "CPU mode admitted an overflowing encoded-work estimate");
        require(!admit(722, 362, 2000, 0).admitted,
                "CPU mode ignored exhausted device headroom for original color rendering");
        require(!Slic3r::GUI::gpu_paint_admit_cpu_mode({64u*gib, 0, true}, ledger, 722, 362, 2000, 8u*gib).admitted,
                "CPU mode ignored physical-memory pressure");
        require(!Slic3r::GUI::gpu_paint_admit_cpu_mode({}, ledger, 722, 362, 2000, 8u*gib).admitted,
                "CPU mode treated unavailable memory telemetry as unlimited");
        // Recorded production sample: an older low-water mark must not pin a
        // later explicit CPU recovery below the current OS allowance.
        const Slic3r::SurfacePaintHostMemoryTelemetry recovered_memory{50'544'685'056ull, 17'481'678'848ull, true};
        Slic3r::SurfacePaintHostMemoryStats stale;
        stale.limit_bytes = 10'211'541'744ull;
        require(Slic3r::GUI::gpu_paint_admit_cpu_mode(recovered_memory, stale,
                8'461'756, 4'244'886, 5'927'248, 16'436'012'544ull).admitted,
                "CPU recovery reused stale host budget after rejected GPU conversion");
        // Actual post-conversion sample: keep the OS reserve, but an explicit
        // CPU recovery must not inherit the optional GPU work's extra 25% margin.
        const Slic3r::SurfacePaintHostMemoryTelemetry converted_memory{50'544'685'056ull, 15'273'267'200ull, true};
        stale.used_bytes = 669'299'754ull;
        const auto converted = Slic3r::GUI::gpu_paint_admit_cpu_mode(converted_memory, stale,
            8'461'756, 4'244'886, 21'263'228, 16'624'350'720ull);
        require(converted.admitted, "Optional GPU headroom margin stranded a converted project in GPU mode");
        const auto boundary = [&](uint64_t available) {
            return Slic3r::GUI::gpu_paint_admit_cpu_mode({converted_memory.total_bytes, available, true}, stale,
                8'461'756, 4'244'886, 21'263'228, 16'624'350'720ull);
        };
        require(boundary(converted.host_bytes + 2u*gib).admitted &&
                !boundary(converted.host_bytes + 2u*gib - 1u).admitted,
                "Explicit CPU recovery must preserve its complete OS reserve");
        ledger.used_bytes = 32u * gib;
        ledger.limit_bytes = ledger.used_bytes;
        require(!admit(722, 362, 2000, 8u * gib).admitted,
                "CPU mode ignored the retained native owners' host ledger");
        require(admit(0, 0, 0, 0).admitted, "Empty projects should not require a conversion allocation");
        require(!admit(722, 362, UINT64_MAX, 8u*gib).insufficient_headroom(),
                "Overflow must not be treated as a recoverable display budget limit");
        require(Slic3r::GUI::gpu_paint_admit_cpu_mode(ample, {}, 722, 362, 2000, 0).insufficient_headroom(),
                "Device headroom must allow retaining existing compact display");
        const Slic3r::SurfacePaintHostMemoryTelemetry limited{16u*gib, 4u*gib, true};
        Slic3r::SurfacePaintHostMemoryStats retained;
        retained.used_bytes = gib;
        require(Slic3r::GUI::gpu_paint_admit_cpu_mode(limited, retained, 722, 362, 2000, gib).admitted &&
                !Slic3r::GUI::gpu_paint_admit_cpu_mode(limited, retained, 8'461'756, 4'244'886, 21'263'228, gib).admitted,
                "Selected small object must remain affordable when whole-scene expansion is not");
        Slic3r::GUI::gpu_paint_initialize_acceleration(false);
        require(!Slic3r::GUI::gpu_paint_shaders_requested(), "CPU mode requested GPU paint shaders");
        Slic3r::GUI::gpu_paint_retain_compact_scene(42u);
        require(Slic3r::GUI::gpu_paint_shaders_requested() == !environment_disabled,
                "Retained scene must keep its display shaders unless disabled by the environment");
        require(!Slic3r::GUI::gpu_paint_acceleration_enabled(),
                "Retaining scene display enabled GPU editing");
        require(Slic3r::GUI::gpu_paint_scene_acceleration_enabled(42u) == !environment_disabled &&
                !Slic3r::GUI::gpu_paint_scene_acceleration_enabled(43u) &&
                !Slic3r::GUI::gpu_paint_scene_acceleration_enabled(0u),
                "Display permission leaked to another project or overrode the environment");
        Slic3r::GUI::gpu_paint_initialize_acceleration(false);
        require(!Slic3r::GUI::gpu_paint_scene_acceleration_enabled(42u),
                "Initialization retained a previous session's compact scene permission");
        Slic3r::save_main_thread_id();
        const auto directory = std::filesystem::temp_directory_path() /
            ("gpu-paint-preference-" + std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(directory);
        Slic3r::set_data_dir(directory.string(), true);
        Slic3r::AppConfig config;
        require(!config.get_bool("enable_gpu_paint"),
                "New profiles must use CPU painting until the user enables GPU painting");
        Slic3r::GUI::gpu_paint_initialize_acceleration(config.get_bool("enable_gpu_paint"));
        require(!Slic3r::GUI::gpu_paint_acceleration_enabled(),
                "Startup did not respect the default preference and diagnostic environment");
        for (const bool enabled : {false, true, false}) {
            config.set_bool("enable_gpu_paint", enabled);
            config.set_defaults();
            require(config.get_bool("enable_gpu_paint") == enabled,
                    "Defaults overwrote the user's painting mode");
            config.save();
            Slic3r::AppConfig reopened;
            require(reopened.load().empty(), "Saved application preferences did not load");
            require(reopened.get_bool("enable_gpu_paint") == enabled,
                    "Configuration loading changed the stored painting mode");
            Slic3r::GUI::gpu_paint_initialize_acceleration(enabled);
            require(Slic3r::GUI::gpu_paint_shaders_requested() == (enabled && !environment_disabled),
                    "Paint shader demand ignored switching or retained a previous scene");
            require(Slic3r::GUI::gpu_paint_acceleration_enabled() == (enabled && !environment_disabled),
                    "Session switch ignored the explicit selection or diagnostic disable");
        }
        using namespace Slic3r::GUI;
        PaintPrewarm successful;
        require(successful.begin() && !successful.allows_gpu(), "GPU admitted before prewarm completed");
        require(successful.finish(true) && !successful.allows_gpu(), "Helper switched the active CPU tool");
        require(successful.admit() && successful.allows_gpu() && !successful.begin(),
                "Safe editor admission failed or prewarm started twice");

        config.set_bool("enable_gpu_paint", true);
        gpu_paint_initialize_acceleration(true);
        require(paint_prewarm.begin() && !gpu_paint_acceleration_enabled(), "Painting raced the helper");
        require(paint_prewarm.finish(false), "Helper failure was ignored");
        require(!paint_prewarm.finish(true) && !paint_prewarm.admit() && !paint_prewarm.begin(),
                "Late completion or retry unlocked GPU painting after timeout");
        gpu_paint_initialize_acceleration(true);
        gpu_paint_retain_compact_scene(42u);
        require(!gpu_paint_acceleration_enabled() && !gpu_paint_scene_acceleration_enabled(42u) &&
                !gpu_paint_shaders_requested(), "GPU painting or shaders bypassed session fallback");
        require(config.get_bool("enable_gpu_paint"), "Fallback modified the saved preference");

        std::cout << "GPU painting default, stored configuration and session switching passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
