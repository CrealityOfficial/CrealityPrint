#ifndef slic3r_GUI_GpuPaintAcceleration_hpp_
#define slic3r_GUI_GpuPaintAcceleration_hpp_

#include <cstdint>
#include <string_view>

namespace Slic3r::GUI {

// Application master switch. Change only between paint sessions, after exact
// compatibility materialization and resource release. CREALITY_GPU_PAINT=0
// disables acceleration at startup; enabling never overrides device admission.
// Apply at startup, or at the closed-project editing boundary after publication.
// A diagnostic environment disable still takes precedence over the preference.
void gpu_paint_initialize_acceleration(bool user_enabled);
void gpu_paint_set_acceleration_enabled(bool enabled);
bool gpu_paint_acceleration_enabled();
bool gpu_paint_environment_allows_acceleration();

// A closed, exactly published project may retain compact scene display when
// expanding it for the original renderer would exceed the current budget.
// This permission never enables painting. It cannot apply to another project,
// and any explicit acceleration initialization clears it.
void gpu_paint_retain_compact_scene(uint64_t project_identity);
bool gpu_paint_scene_acceleration_enabled(uint64_t project_identity);

// CPU painting can still require the compact display shaders for a retained scene.
bool gpu_paint_shaders_requested();

// Quadro P1000 on NVIDIA 385.69 hangs inside glLinkProgram for gpu_paint_gouraud.
// Match the GL strings, including the model boundary, without excluding newer drivers.
constexpr bool gpu_paint_driver_blocked(std::string_view vendor, std::string_view renderer,
                                        std::string_view version)
{
    constexpr std::string_view driver = " NVIDIA 385.69";
    return vendor == "NVIDIA Corporation" &&
           renderer.substr(0, renderer.find('/')) == "Quadro P1000" &&
           version.size() >= driver.size() && version.substr(version.size() - driver.size()) == driver;
}
bool gpu_paint_current_driver_blocked();

// Owned by the GL resource lifecycle, not a process-wide device cache. Call on
// the current render context; reset when that context/resources are released.
class GpuPaintAccelerationGate {
public:
    bool available() const;
    // Device admission is independent of the user's mode (for Preferences).
    bool device_supported() const;
    const char* device_reason() const { device_supported(); return m_reason; }
    const char* reason() const { available(); return gpu_paint_acceleration_enabled() ? m_reason : "disabled_by_master_switch"; }
    void reset() { m_probed = false; m_supported = false; m_reason = "no_current_context"; }
private:
    mutable bool m_disabled_logged = false;
    mutable bool m_probed = false;
    mutable bool m_supported = false;
    mutable const char* m_reason = "no_current_context";
};

} // namespace Slic3r::GUI
#endif
