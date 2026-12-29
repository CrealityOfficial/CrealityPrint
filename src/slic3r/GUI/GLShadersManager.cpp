#include "libslic3r/libslic3r.h"
#include "libslic3r/Platform.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "GLShadersManager.hpp"
#include "GpuSurfacePaint/Policy/Acceleration.hpp"
#include "3DScene.hpp"
#include "GUI_App.hpp"

#include <cassert>
#include <algorithm>
#include <string_view>
using namespace std::literals;

#include <glad/gl.h>
#if defined(_WIN32) || defined(__linux__)
#include "GUI_Init.hpp"
#include "GpuSurfacePaint/Policy/PaintPrewarm.hpp"
#include "LinuxDisplayBackend.hpp"
#include <wx/glcanvas.h>
#include <wx/frame.h>
#include <thread>
#include <chrono>
#if defined(__WXGTK__) && defined(wxHAS_EGL) && wxHAS_EGL
#include <EGL/egl.h>
#endif
#endif

namespace Slic3r {

std::pair<bool, std::string> GLShadersManager::init()
{
    std::string error;

    auto append_shader = [this, &error](const std::string& name, const GLShaderProgram::ShaderFilenames& filenames,
        const std::initializer_list<std::string_view> &defines = {}, unsigned glsl_version = 0u) {
        m_shaders.push_back(std::make_unique<GLShaderProgram>());
        if (!m_shaders.back()->init_from_files(name, filenames, defines, glsl_version)) {
            error += name + "\n";
            // if any error happens while initializating the shader, we remove it from the list
            m_shaders.pop_back();
            return false;
        }
        return true;
    };

    assert(m_shaders.empty());
    assert(m_lazy_shaders.empty());

    bool valid = true;

    bool gl31 = GUI::wxGetApp().is_gl_version_greater_or_equal_to(3, 1);
    const std::string prefix = gl31 ? "140/" : "110/";

    // ImageTexture preview is isolated from startup and the ordinary render
    // path: constructing this descriptor does not create an OpenGL program.
    m_lazy_shaders.push_back({
        "surface_texture_preview",
        { prefix + "surface_texture_preview.vs", prefix + "surface_texture_preview.fs" },
        false
    });

	// imgui shader
    valid &= append_shader("imgui", { prefix + "imgui.vs", prefix + "imgui.fs" });
    // basic shader, used to render all what was previously rendered using the immediate mode
    valid &= append_shader("flat", { prefix + "flat.vs", prefix + "flat.fs" });
    valid &= append_shader("plate_surface", { prefix + "flat.vs", prefix + "flat.fs" }, {"PLATE_SURFACE"});
    valid &= append_shader("bed_frame", { prefix + "flat.vs", prefix + "flat.fs" }, {"BED_FRAME"});
    // basic shader with plane clipping, used to render volumes in picking pass
    valid &= append_shader("flat_clip", { prefix + "flat_clip.vs", prefix + "flat_clip.fs" });
    // basic shader for textures, used to render textures
    valid &= append_shader("flat_texture", { prefix + "flat_texture.vs", prefix + "flat_texture.fs" });
    valid &= append_shader("prepare_glass", { prefix + "flat_texture.vs", prefix + "prepare_glass.fs" });
    // used to render 3D scene background
    valid &= append_shader("background", { prefix + "background.vs", prefix + "background.fs" });
    // used to render bed axes and model, selection hints, gcode sequential view marker model, preview shells, options in gcode preview
    valid &= append_shader("gouraud_light", { prefix + "gouraud_light.vs", prefix + "gouraud_light.fs" });
    // used to render bed axes and model, selection hints, gcode sequential view marker model, preview shells, options in gcode preview
    valid &= append_shader("gouraud_preview", { prefix + "gouraud_preview.vs", prefix + "gouraud_preview.fs" });
    // used to render ImageMap surface colors stored per vertex
    valid &= append_shader("surface_color_preview", { prefix + "surface_color_preview.vs", prefix + "surface_color_preview.fs" });
    //used to render thumbnail
    valid &= append_shader("thumbnail", { prefix + "thumbnail.vs", prefix + "thumbnail.fs"});
    // Used to recolor thumbnail (lit + no-light mask) in GUI preview on easy_mode.
    valid &= append_shader("thumbnail_recolor_no_light", { prefix + "thumbnail_recolor_no_light.vs", prefix + "thumbnail_recolor_no_light.fs" });
    // used to render printbed
    valid &= append_shader("printbed", { prefix + "printbed.vs", prefix + "printbed.fs" });
    // used to render options in gcode preview
    if (GUI::wxGetApp().is_gl_version_greater_or_equal_to(3, 3)) {
        valid &= append_shader("gouraud_light_instanced", { prefix + "gouraud_light_instanced.vs", prefix + "gouraud_light_instanced.fs" });
    }

    // used to render objects in 3d editor
    valid &= append_shader("gouraud", { prefix + "gouraud.vs", prefix + "gouraud.fs" }
#if ENABLE_ENVIRONMENT_MAP
        , { "ENABLE_ENVIRONMENT_MAP"sv }
#endif // ENABLE_ENVIRONMENT_MAP
        );

    if (GUI::wxGetApp().is_gl_version_greater_or_equal_to(3, 3)) {
        // used to render clone shells
        valid &= append_shader("clone_preview_instance", { prefix + "clone_preview_instance.vs", prefix + "clone_preview_instance.fs" });
    }
    else
    {
        valid &= append_shader("clone_preview", { prefix + "clone_preview.vs", prefix + "clone_preview.fs" });
    }

    // used to render variable layers heights in 3d editor
    valid &= append_shader("variable_layer_height", { prefix + "variable_layer_height.vs", prefix + "variable_layer_height.fs" });
    // used to render highlight contour around selected triangles inside the multi-material gizmo
    valid &= append_shader("mm_contour", { prefix + "mm_contour.vs", prefix + "mm_contour.fs" });
    // Used to render painted triangles inside the multi-material gizmo. Triangle normals are computed inside fragment shader.
    // For Apple's on Arm CPU computed triangle normals inside fragment shader using dFdx and dFdy has the opposite direction.
    // Because of this, objects had darker colors inside the multi-material gizmo.
    // Based on https://stackoverflow.com/a/66206648, the similar behavior was also spotted on some other devices with Arm CPU.
    // Since macOS 12 (Monterey), this issue with the opposite direction on Apple's Arm CPU seems to be fixed, and computed
    // triangle normals inside fragment shader have the right direction.
    if (platform_flavor() == PlatformFlavor::OSXOnArm && wxPlatformInfo::Get().GetOSMajorVersion() < 12)
        valid &= append_shader("mm_gouraud", { prefix + "mm_gouraud.vs", prefix + "mm_gouraud.fs" }, { "FLIP_TRIANGLE_NORMALS"sv });
    else
        valid &= append_shader("mm_gouraud", { prefix + "mm_gouraud.vs", prefix + "mm_gouraud.fs" });

    // A preference change can enable painting without restarting the application.
    // Register descriptors only. Never enter the affected driver even on a direct lookup.
    if (gl31 && !GUI::gpu_paint_current_driver_blocked()) {
        m_lazy_shaders.push_back({
            "gpu_paint_gouraud",
            { "140/surface_paint/gpu_paint_gouraud.vs", "140/surface_paint/gpu_paint_gouraud.fs" }
        });
        if (GUI::wxGetApp().is_gl_version_greater_or_equal_to(3, 2))
            m_lazy_shaders.push_back({
                "gpu_paint_source_body",
                { "140/surface_paint/gpu_paint_source_body.vs", "140/surface_paint/gpu_paint_source_body.fs" }
            });
    }

    valid &= append_shader("silhouette", { prefix + "silhouette.vs", prefix + "silhouette.fs" });
    valid &= append_shader("silhouette_composite", { prefix + "silhouette_composite.vs", prefix + "silhouette_composite.fs" });
    valid &= append_shader("mainframe_composite", { prefix + "mainframe_composite.vs", prefix + "mainframe_composite.fs" });
    valid &= append_shader("fxaa", { prefix + "fxaa.vs", prefix + "fxaa.fs" });
    valid &= append_shader("gaussian_blur33", { prefix + "gaussian_blur33.vs", prefix + "gaussian_blur33.fs" });

	valid &= append_shader("gcode_gouraud_light", {prefix + "gcode_gouraud_light.vs", prefix + "gcode_gouraud_light.fs"});
    valid &= append_shader("color_band", {prefix + "gouraud_light.vs", prefix + "color_band.fs"}, {"COLOR_BAND_LOD"sv});
    valid &= append_shader("gcode_color_band", {prefix + "gcode_gouraud_light.vs", prefix + "color_band.fs"}, {"COLOR_BAND_LOD"sv});
    valid &= append_shader("gcode_flat", {prefix + "gcode_flat.vs", prefix + "gcode_flat.fs"});
    
	if (gl31) {
        valid &= append_shader("gcode", {prefix + "gcode.vs", prefix + "gcode.fs"});
        valid &= append_shader("advanced_color_band", {prefix + "gcode.vs", prefix + "color_band.fs"}, {"ADVANCED_COLOR_BAND_LOD"sv});
        valid &= append_shader("gcode_options", {prefix + "gcode_options.vs", prefix + "gcode_options.fs"});
        valid &= append_shader("gcode_custom_effect", {prefix + "gcode.vs", prefix + "gcode_custom_effect.fs"});
    }


    return { valid, error };
}

void GLShadersManager::shutdown()
{
    m_shaders.clear();
    m_lazy_shaders.clear();
}

bool GLShadersManager::has_valid_programs() const
{
    if (m_shaders.empty())
        return false;

    return std::all_of(m_shaders.begin(), m_shaders.end(), [](const std::unique_ptr<GLShaderProgram>& shader) {
        return shader && shader->get_id() > 0 && ::glIsProgram(shader->get_id()) == GL_TRUE;
    });
}

static std::unique_ptr<GLShaderProgram> load_paint_gouraud(
    const std::string& name, const GLShaderProgram::ShaderFilenames& filenames)
{
    auto shader = std::make_unique<GLShaderProgram>();
    // The diagnostic SSBO requires native GLSL 4.30 in both stages. Older
    // contexts and incomplete resource sets keep the read-only GLSL 1.40 path.
    const bool diagnostic = GLAD_GL_VERSION_4_3 &&
        shader->init_from_files(name, filenames, { "GPU_PAINT_ENABLE_FAULT_DETAILS"sv }, 430u) &&
        shader->get_uniform_location("gpu_paint_fault_details_enabled") >= 0;
    if (!diagnostic) {
        // A linked program with a missing uniform must be released before retrying.
        shader = std::make_unique<GLShaderProgram>();
#ifdef __APPLE__
        if (!shader->init_from_files(name, filenames, { "GPU_PAINT_MACOS_CENTER_REPAIR"sv }))
#else
        if (!shader->init_from_files(name, filenames))
#endif
            shader.reset();
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_lookup_diagnostics"
            << " gl43_supported=" << bool(GLAD_GL_VERSION_4_3)
            << " diagnostic_enabled=" << diagnostic
            << " renderer_ready=" << bool(shader)
            << " renderer_glsl=" << (diagnostic ? 430u : 140u)
            << " detail_layout=std140_uvec4_128bytes";
    });
    return shader;
}

#if defined(_WIN32) || defined(__linux__)
// Helper process only. Never create a second context in the editor or pass GL
// objects between processes. The driver decides whether to reuse compiled code.
int GUI::run_gl_paint_prewarm(int argc, char** argv)
{
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(kGlPaintPrewarmTimeoutMs));
        std::_Exit(124);
    }).detach();
    if (!gpu_paint_environment_allows_acceleration()) return 1;
    wxApp::SetInstance(new wxApp);
    if (!wxEntryStart(argc, argv)) return 1;
    wxLogNull quiet;
    wxFrame frame(nullptr, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(8, 8),
                  wxFRAME_NO_TASKBAR | wxBORDER_NONE);
    int attributes[] = {WX_GL_RGBA, WX_GL_DOUBLEBUFFER, 0};
    wxGLCanvas canvas(&frame, wxID_ANY, attributes);
#ifdef __WXGTK__
    // GTK realizes the GL drawable only after its top-level is mapped.
    frame.SetTransparent(0);
    frame.ShowWithoutActivating();
    wxYield();
#endif
    wxGLContextAttrs attrs;
    attrs.PlatformDefaults().CompatibilityProfile().EndList();
    wxGLContext context(&canvas, nullptr, &attrs);
    if (!context.IsOK() || !canvas.SetCurrent(context)) return 1;
    int version = 0;
#if defined(__WXGTK__) && defined(wxHAS_EGL) && wxHAS_EGL
    if (is_running_on_wayland())
        version = gladLoadGL(reinterpret_cast<GLADloadfunc>(eglGetProcAddress));
    else
#endif
        version = gladLoaderLoadGL();
    if (!version || !GLAD_GL_VERSION_4_3 || gpu_paint_current_driver_blocked()) return 1;

    if (!load_paint_gouraud("gpu_paint_gouraud",
            {"140/surface_paint/gpu_paint_gouraud.vs", "140/surface_paint/gpu_paint_gouraud.fs"}))
        return 1;
    GLShaderProgram body;
    if (!body.init_from_files("gpu_paint_source_body",
            {"140/surface_paint/gpu_paint_source_body.vs", "140/surface_paint/gpu_paint_source_body.fs"}))
        return 1;
    for (const std::string name : {"gpu_surface_paint_persistent_hierarchy_work",
                                   "gpu_surface_paint_persistent_hierarchy_publish",
                                   "gpu_surface_paint_fill_components"}) {
        GLShaderProgram program;
        GLShaderProgram::ShaderFilenames files{};
        files[static_cast<size_t>(GLShaderProgram::EShaderType::Compute)] = "140/surface_paint/" + name + ".cs";
        if (!program.init_from_files(name, files)) return 1;
    }
    return 0;
}
#endif

GLShaderProgram* GLShadersManager::get_shader(const std::string& shader_name)
{
    auto it = std::find_if(m_shaders.begin(), m_shaders.end(), [&shader_name](std::unique_ptr<GLShaderProgram>& p) { return p->get_name() == shader_name; });
    if (it != m_shaders.end())
        return it->get();

    auto lazy_it = std::find_if(m_lazy_shaders.begin(), m_lazy_shaders.end(),
        [&shader_name](const LazyShaderProgram &shader) { return shader.name == shader_name; });
    if (lazy_it == m_lazy_shaders.end() || lazy_it->initialization_failed)
        return nullptr;

    // Some CPU painter paths also query the registry. A disabled preference is
    // temporary, so don't mark the descriptor failed when skipping such a lookup.
    const bool paint_gouraud = shader_name == "gpu_paint_gouraud";
    if ((paint_gouraud || shader_name == "gpu_paint_source_body") && !GUI::gpu_paint_shaders_requested())
        return nullptr;

    std::unique_ptr<GLShaderProgram> shader;
    if (paint_gouraud) {
        shader = load_paint_gouraud(shader_name, lazy_it->filenames);
    } else {
        shader = std::make_unique<GLShaderProgram>();
        if (!shader->init_from_files(shader_name, lazy_it->filenames))
            shader.reset();
    }
    if (!shader) {
        // A deterministic source/driver failure is not retried every frame.
        lazy_it->initialization_failed = true;
        return nullptr;
    }

    GLShaderProgram *result = shader.get();
    m_shaders.emplace_back(std::move(shader));
    return result;
}

GLShaderProgram* GLShadersManager::get_current_shader()
{
    GLint id = 0;
    glsafe(::glGetIntegerv(GL_CURRENT_PROGRAM, &id));
    if (id == 0)
        return nullptr;

    auto it = std::find_if(m_shaders.begin(), m_shaders.end(), [id](std::unique_ptr<GLShaderProgram>& p) { return static_cast<GLint>(p->get_id()) == id; });
    return (it != m_shaders.end()) ? it->get() : nullptr;
}

void GLShadersManager::bind_shader(const GLShaderProgram* p_shader)
{
    if (p_shader) {
        p_shader->start_using();
    } else {
        glsafe(::glUseProgram(0));
    }
}

void GLShadersManager::unbind_shader()
{
    glsafe(::glUseProgram(0));
}

} // namespace Slic3r

