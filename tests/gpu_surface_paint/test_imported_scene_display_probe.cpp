// Optional real-asset display/memory diagnostic. Hidden WGL + shader registry;
// no Plater, GLVolume::simple_render, gizmo entry, wx OnInit or input automation.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <glad/gl.h>
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/Thread.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/GLModel.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GLShader.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/OpenGLManager.hpp"
#include "slic3r/GUI/Widgets/WebView.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityReloadImport.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityRuntimeRestore.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/StrokePipeline.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/MemoryBudget.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Diagnostics/MemoryDiagnostics.hpp"
#include "RegressionMetrics.hpp"
#include "page_hover/hierarchy/NativeWindowDriver.hpp"
#include "page_hover/hierarchy/NativeComponentDriver.hpp"
#include "page_hover/hierarchy/NativeGroupCensusDriver.hpp"
#include "page_hover/hierarchy/OwnerRetirementWait.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <clocale>
#include <iterator>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace {
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
GLADapiproc load_gl(const char* name)
{
    auto value = wglGetProcAddress(name);
    if (!value || value == reinterpret_cast<PROC>(1) || value == reinterpret_cast<PROC>(2) ||
        value == reinterpret_cast<PROC>(3) || value == reinterpret_cast<PROC>(-1))
        value = GetProcAddress(GetModuleHandleA("opengl32.dll"), name);
    return reinterpret_cast<GLADapiproc>(value);
}
struct HiddenContext {
    HWND window = nullptr; HDC dc = nullptr; HGLRC context = nullptr;
    HiddenContext()
    {
        WNDCLASSA klass{}; klass.style = CS_OWNDC; klass.lpfnWndProc = DefWindowProcA;
        klass.hInstance = GetModuleHandleA(nullptr); klass.lpszClassName = "ImportedSceneDisplayDiagnostic";
        check(RegisterClassA(&klass) != 0, "hidden WGL class");
        window = CreateWindowA(klass.lpszClassName, "", WS_OVERLAPPED, 0, 0, 128, 96,
            nullptr, nullptr, klass.hInstance, nullptr);
        check(window && !IsWindowVisible(window), "diagnostic window must remain hidden");
        dc = GetDC(window);
        PIXELFORMATDESCRIPTOR format{}; format.nSize = sizeof(format); format.nVersion = 1;
        format.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL;
        format.iPixelType = PFD_TYPE_RGBA; format.cColorBits = 24; format.cDepthBits = 24; format.cStencilBits = 8;
        check(SetPixelFormat(dc, ChoosePixelFormat(dc, &format), &format) != 0, "hidden pixel format");
        context = wglCreateContext(dc);
        check(context && wglMakeCurrent(dc, context), "hidden WGL current context");
        check(gladLoadGL(load_gl) && GLAD_GL_VERSION_4_3, "real OpenGL 4.3 required");
        std::cout << "ActualSceneDisplayGl version=" << glGetString(GL_VERSION)
            << " renderer=" << glGetString(GL_RENDERER) << " hidden_context=1 actual_vram_unmeasured=1\n";
    }
    ~HiddenContext()
    {
        wglMakeCurrent(nullptr, nullptr); if (context) wglDeleteContext(context);
        if (window) { ReleaseDC(window, dc); DestroyWindow(window); }
    }
};
// Same bootstrap as HeightTriangleHiddenApp, without including its brush,
// topology, full-snapshot or 2M-node reference fixtures.
struct HiddenApp {
    bool started = false;
    HiddenApp(const char* resources, const std::filesystem::path& data)
    {
        check(WebView::CheckWebViewRuntime(), "WebView prerequisite; refuse install prompts");
        std::filesystem::create_directories(data);
        Slic3r::set_resources_dir(resources); Slic3r::set_data_dir(data.string(), true);
        Slic3r::save_main_thread_id();
        int count = 1; char name[] = "imported_scene_display_diagnostic"; char* args[]{name, nullptr};
        check(wxEntryStart(count, args), "wxEntryStart without OnInit"); started = true;
        check(wxGetApp().GetTopWindow() == nullptr && wxGetApp().get_opengl_manager().init_gl(false),
            "real shader registry must initialize without an application frame");
    }
    ~HiddenApp() { if (started) wxEntryCleanup(); }
};
struct Target {
    static constexpr int width = 128, height = 96;
    GLuint fbo = 0, color = 0, depth = 0;
    Target()
    {
        glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glGenRenderbuffers(1, &color); glBindRenderbuffer(GL_RENDERBUFFER, color);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
        glGenRenderbuffers(1, &depth); glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
        check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "real diagnostic FBO");
    }
    void clear()
    {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo); glViewport(0, 0, width, height);
        glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE);
        glClearColor(0.04f, 0.05f, 0.06f, 1.f); glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }
    std::vector<float> depths() const
    {
        std::vector<float> out(width * height);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
        glReadPixels(0, 0, width, height, GL_DEPTH_COMPONENT, GL_FLOAT, out.data());
        check(glGetError() == GL_NO_ERROR, "actual framebuffer depth readback"); return out;
    }
    std::vector<uint8_t> colors() const
    {
        std::vector<uint8_t> out(width * height * 4u);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo); glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, out.data());
        check(glGetError() == GL_NO_ERROR, "actual framebuffer color readback");
        return out;
    }
    uint64_t color_hash() const
    {
        uint64_t hash = 1469598103934665603ull;
        for (uint8_t value : colors()) { hash ^= value; hash *= 1099511628211ull; } return hash;
    }
    ~Target() { glDeleteRenderbuffers(1, &depth); glDeleteRenderbuffers(1, &color); glDeleteFramebuffers(1, &fbo); }
};
struct Extras {
    PlateDataPtrs plates; std::vector<Preset*> presets;
    ~Extras() { release_PlateData_list(plates); for (auto* preset : presets) delete preset; }
};
struct LedgerLimitGuard {
    uint64_t previous = surface_paint_host_memory().stats().limit_bytes;
    explicit LedgerLimitGuard(uint64_t limit) { surface_paint_host_memory().set_limit(limit); }
    ~LedgerLimitGuard() { surface_paint_host_memory().set_limit(previous); }
};
using Sample = GpuPaintTest::CaseMetrics;
void sample(Sample& metrics, const char* phase)
{
    metrics.sample_host(phase, surface_paint_host_memory().stats().used_bytes);
    const auto host = surface_paint_query_host_memory(); const auto ledger = surface_paint_host_memory().stats();
    std::cout << "ActualSceneDisplayMemory phase=" << phase << " host_total_bytes=" << host.total_bytes
        << " host_available_bytes=" << host.available_bytes << " host_available_valid=" << host.available_valid
        << " paint_owned_bytes=" << ledger.used_bytes << " paint_limit_bytes=" << ledger.limit_bytes
        << " accounting_domains_overlap=1 driver_residency_unmeasured=1\n";
}
uint64_t buffer_bytes(GLuint buffer)
{
    if (!buffer) return 0u;
    check(glIsBuffer(buffer) == GL_TRUE, "inventory must name a live real GL buffer");
    GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
    glBindBuffer(GL_COPY_READ_BUFFER, buffer); GLint64 bytes = 0;
    glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &bytes);
    glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
    check(bytes > 0 && glGetError() == GL_NO_ERROR, "actual GL buffer capacity query"); return uint64_t(bytes);
}
uint64_t inventory(const std::set<GLuint>& buffers)
{
    uint64_t bytes = 0u; for (GLuint buffer : buffers) bytes += buffer_bytes(buffer); return bytes;
}
void require_deleted(const std::set<GLuint>& buffers)
{
    for (GLuint buffer : buffers) check(glIsBuffer(buffer) == GL_FALSE, "owned GL buffer survived explicit cleanup");
    check(glGetError() == GL_NO_ERROR, "GL cleanup error");
}
size_t coverage(const std::vector<float>& depth)
{
    size_t count = 0u; for (float value : depth) { check(std::isfinite(value), "finite FBO depth"); count += value < 1.f; }
    return count;
}
template<class T> std::array<T, 3> read_three(GLuint buffer, size_t element_offset)
{
    GLint previous = 0; glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
    glBindBuffer(GL_COPY_READ_BUFFER, buffer); std::array<T, 3> values{};
    glGetBufferSubData(GL_COPY_READ_BUFFER, GLintptr(element_offset * sizeof(T)), sizeof(values), values.data());
    glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
    check(glGetError() == GL_NO_ERROR, "actual indexed source readback"); return values;
}
void check_source_bytes(const GpuPaintMeshResources& resources, const TriangleMesh& mesh)
{
    check(buffer_bytes(resources.source_position_buffer) == mesh.its.vertices.size() * sizeof(Vec3f) &&
        buffer_bytes(resources.source_facet_index_buffer) == mesh.its.indices.size() * sizeof(Vec3i32) &&
        buffer_bytes(resources.source_facet_normal_ssbo) == mesh.its.indices.size() * 3u * sizeof(float),
        "direct source uploads must preserve original position/index/normal GPU byte counts");
    for (size_t index : {size_t(0u), mesh.its.vertices.size() - 1u}) {
        const auto actual = read_three<float>(resources.source_position_buffer, index * 3u);
        for (size_t axis = 0u; axis < 3u; ++axis)
            check(actual[axis] == mesh.its.vertices[index][axis], "first/last actual source positions changed during direct upload");
    }
    for (size_t facet : {size_t(0u), mesh.its.indices.size() - 1u}) {
        const auto actual = read_three<uint32_t>(resources.source_facet_index_buffer, facet * 3u);
        for (size_t axis = 0u; axis < 3u; ++axis)
            check(actual[axis] == uint32_t(mesh.its.indices[facet][axis]), "first/last actual source indices changed during direct upload");
    }
    std::cout << "ActualSourceUploadReadback position_samples=6 index_samples=6 gpu_bytes_unchanged=1 real_readback=1\n";
}
void save_image(const std::filesystem::path& path, const std::vector<uint8_t>& rgba)
{
    check(rgba.size() == Target::width * Target::height * 4u, "complete image artifact");
    if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary); check(bool(stream), "open actual FBO image artifact");
    stream << "P6\n" << Target::width << ' ' << Target::height << "\n255\n";
    for (int y = Target::height - 1; y >= 0; --y) for (int x = 0; x < Target::width; ++x)
        stream.write(reinterpret_cast<const char*>(rgba.data() + size_t(y * Target::width + x) * 4u), 3);
    check(bool(stream), "write actual FBO image artifact");
}
void material_pixels(const char* phase, const std::vector<uint8_t>& rgba,
    const std::vector<float>& depths, const std::vector<ColorRGBA>& palette)
{
    std::array<size_t, 5> counts{};
    for (size_t pixel = 0u; pixel < depths.size(); ++pixel) if (depths[pixel] < 1.f) {
        const double sum = double(rgba[pixel * 4u]) + rgba[pixel * 4u + 1u] + rgba[pixel * 4u + 2u];
        double best = std::numeric_limits<double>::max(); size_t nearest = 0u;
        for (size_t material = 0u; material < palette.size(); ++material) {
            const auto color = adjust_color_for_rendering(palette[material]);
            const double color_sum = double(color[0]) + color[1] + color[2]; double distance = 0.0;
            for (size_t axis = 0u; axis < 3u; ++axis) {
                const double difference = double(rgba[pixel * 4u + axis]) / std::max(1.0, sum) -
                    double(color[axis]) / std::max(1.e-12, color_sum); distance += difference * difference;
            }
            if (distance < best) { best = distance; nearest = material; }
        }
        ++counts[nearest];
    }
    std::cout << "ActualSceneMaterialPixels phase=" << phase;
    for (size_t material = 0u; material < counts.size(); ++material)
        std::cout << " nearest_palette_" << material << '=' << counts[material];
    std::cout << " nearest_chromaticity_diagnostic=1 base_and_material1_shared_rgb=1 exact_material_oracle=0\n";
}
Transform3d camera_for(const TriangleMesh& mesh)
{
    const auto box = mesh.bounding_box(); const double diagonal = box.size().norm();
    check(std::isfinite(diagonal) && diagonal > 0.0, "positive real source extent");
    Transform3d camera = Transform3d::Identity();
    camera.linear() = (Eigen::AngleAxisd(-0.55, Vec3d::UnitX()) *
        Eigen::AngleAxisd(0.35, Vec3d::UnitZ())).toRotationMatrix() * (1.6 / diagonal);
    camera.translation() = -camera.linear() * box.center(); return camera;
}
void guides(GLShaderProgram& shader, const Transform3d& view)
{
    shader.set_uniform("view_model_matrix", view); shader.set_uniform("projection_matrix", Transform3d::Identity());
    shader.set_uniform("volume_world_matrix", Transform3d::Identity());
    shader.set_uniform("view_normal_matrix", Matrix3d(view.linear()));
    shader.set_uniform("z_range", std::array<float, 2>{{-std::numeric_limits<float>::max(), std::numeric_limits<float>::max()}});
    shader.set_uniform("clipping_plane", std::array<float, 4>{{0.f, 0.f, 0.f, 1.f}});
    shader.set_uniform("slope.actived", false); shader.set_uniform("use_color_clip_plane", false);
    shader.set_uniform("is_outline", false); shader.set_uniform("show_wireframe", false);
    shader.set_uniform("gpu_height_preview_enabled", false);
    shader.set_uniform("print_volume.type", 3); shader.set_uniform("color_bed_exclude_area.enable", 0);
}
struct MeshOwner {
    GpuPaintRenderer renderer; GpuPaintMeshResources resources;
    ~MeshOwner() { renderer.release_mesh_resources(resources); }
};
std::set<GLuint> compact_buffers(const GpuPaintMeshResources& mesh)
{
    std::set<GLuint> result;
    for (GLuint id : {mesh.source_position_buffer, mesh.source_facet_index_buffer,
        mesh.source_facet_normal_ssbo, mesh.legacy_compact_root_buffer,
        mesh.legacy_compact_group_buffer, mesh.legacy_compact_group_tail_buffer}) if (id) result.insert(id);
    return result;
}
struct EntryChainResources {
    GpuPaintRenderer renderer;
    GpuPaintMeshResources render;
    GpuPaintStrokePipeline pipeline;
    GpuPaintStrokeMeshResources stroke;
    ~EntryChainResources()
    {
        pipeline.release_mesh_resources(stroke);
        renderer.release_mesh_resources(render);
    }
};
struct EntryImportDrain {
    GpuPaintAuthorityRuntimeRestoreRequest& request;
    const TriangleSelector::TriangleSplittingData& annotation;
    EntryImportDrain(GpuPaintAuthorityRuntimeRestoreRequest& r,
        const TriangleSelector::TriangleSplittingData& a) : request(r), annotation(a) {}
    ~EntryImportDrain()
    {
        if (!request.entry_import) return;
        request.entry_import->cancel();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!request.entry_import->advance(annotation) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        request.entry_import.reset();
    }
};
std::set<GLuint> entry_chain_buffers(const GpuPaintMeshResources& mesh,
    const GpuPaintPersistentHierarchyGlView& view)
{
    std::set<GLuint> result;
    for (GLuint id : {mesh.vertex_vbo, mesh.index_ibo, mesh.source_position_buffer,
        mesh.source_facet_index_buffer, mesh.source_chunk_facet_buffer, mesh.source_facet_normal_ssbo,
        mesh.facet_neighbor_ssbo, mesh.facet_state_tbo_buffer, mesh.domain_facet_desc_ssbo,
        mesh.domain_page_desc_ssbo, mesh.domain_cell_desc_ssbo, mesh.domain_neighbor_ssbo,
        mesh.domain_cell_state_tbo_buffer, mesh.sparse_domain.root_link_ssbo,
        mesh.sparse_domain.child_block_pool_ssbo, mesh.sparse_domain.pool_metadata_ssbo,
        mesh.root_display_buffer, mesh.compact_mixed_root_buffer, mesh.compact_mixed_group_buffer,
        mesh.compact_mixed_group_tail_buffer, mesh.committed_active_root_buffer,
        mesh.hierarchy_lookup_fault_query.detail_buffer, view.header_ssbo, view.root_ssbo,
        view.child_block_ssbo, view.pool_slot_ssbo, view.cow_override_ssbo, view.cow_parent_override_ssbo})
        if (id) result.insert(id);
    return result;
}
PFNGLSHADERSOURCEPROC preflight_original_shader_source = nullptr;
const char* preflight_shader_method = "none";
std::filesystem::path preflight_shader_directory;
size_t preflight_shader_capture_count = 0u;
uint64_t preflight_source_hash(const std::string& source)
{
    uint64_t value = 1469598103934665603ull;
    for (unsigned char byte : source) { value ^= byte; value *= 1099511628211ull; }
    return value;
}
void APIENTRY preflight_observe_shader_source(GLuint shader, GLsizei count,
    const GLchar* const* strings, const GLint* lengths)
{
    std::string source;
    for (GLsizei i = 0; i < count; ++i) if (strings && strings[i]) {
        if (lengths && lengths[i] >= 0) source.append(strings[i], size_t(lengths[i]));
        else source.append(strings[i]);
    }
    GLint type = 0; glGetShaderiv(shader, GL_SHADER_TYPE, &type);
    std::string first_line = source.substr(0u, std::min<size_t>(64u, source.find('\n')));
    for (auto& byte : first_line) if (static_cast<unsigned char>(byte) < 32u ||
        static_cast<unsigned char>(byte) >= 127u) byte = '?';
    ++preflight_shader_capture_count;
    std::cout << "NativeStageShaderSource method=" << preflight_shader_method << " stage=" << type
        << " bytes=" << source.size() << " fnv64=" << preflight_source_hash(source)
        << " first_line=" << first_line << " arguments_forwarded_unchanged=1\n";
    std::ofstream captured(preflight_shader_directory /
        (std::string("native-preflight-") + preflight_shader_method + ".captured.glsl"), std::ios::binary);
    captured.write(source.data(), std::streamsize(source.size())); captured.close();
    // Observe the exact production arguments, then forward them without
    // editing dialect, length, bytes, shader stage, or compiler state.
    preflight_original_shader_source(shader, count, strings, lengths);
}
struct NativePreflightShaderCapture {
    explicit NativePreflightShaderCapture(const std::filesystem::path& directory)
    {
        preflight_shader_directory = directory;
        preflight_shader_capture_count = 0u;
        preflight_original_shader_source = glad_glShaderSource;
        glad_glShaderSource = preflight_observe_shader_source;
    }
    ~NativePreflightShaderCapture()
    {
        glad_glShaderSource = preflight_original_shader_source;
        preflight_original_shader_source = nullptr;
    }
};
bool native_preflight_raw_compute(const std::string& source)
{
    const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    const char* text = source.c_str(); glShaderSource(shader, 1, &text, nullptr); glCompileShader(shader);
    GLint compiled = 0, length = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled); glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &length);
    if (length > 1) {
        std::vector<char> log(size_t(length), '\0'); glGetShaderInfoLog(shader, length, nullptr, log.data());
        std::cout << "NativeStageShaderCompiler method=raw_compute log=" << log.data() << '\n';
    }
    GLuint program = 0u; GLint linked = 0;
    if (compiled) {
        program = glCreateProgram(); glAttachShader(program, shader); glLinkProgram(program);
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        glGetProgramiv(program, GL_INFO_LOG_LENGTH, &length);
        if (length > 1) {
            std::vector<char> log(size_t(length), '\0'); glGetProgramInfoLog(program, length, nullptr, log.data());
            std::cout << "NativeStageShaderLink method=raw_compute log=" << log.data() << '\n';
        }
    }
    if (program) glDeleteProgram(program); glDeleteShader(shader);
    return compiled && linked;
}
void native_preflight_before_wx(const char* resources, const std::filesystem::path& directory)
{
    GLint profile_mask = 0; glGetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile_mask);
    std::cout << "NativeStagePreflightBeforeWx gl=" << glGetString(GL_VERSION)
        << " glsl=" << glGetString(GL_SHADING_LANGUAGE_VERSION) << " context_profile_mask=" << profile_mask
        << " locale_numeric=" << std::setlocale(LC_NUMERIC, nullptr)
        << " explicit_full_runner_raw_compute_bootstrap=1 source_bytes_changed=0\n";
    NativePreflightShaderCapture capture(directory);
    for (const char* kernel : {"work", "publish"}) {
        const auto path = std::filesystem::path(resources) / "shaders/140/surface_paint" /
            (std::string("gpu_surface_paint_persistent_hierarchy_") + kernel + ".cs");
        std::ifstream input(path, std::ios::binary); check(bool(input), "before-wx production compute input");
        const std::string source{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        const std::string method = std::string("before_wx_") + kernel;
        preflight_shader_method = method.c_str();
        check(native_preflight_raw_compute(source), "before-wx actual production compute compile/link");
    }
    preflight_shader_method = "none";
}
void native_stage_preflight(const std::filesystem::path& output_directory, Sample& metrics)
{
    GLint profile_mask = 0; glGetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile_mask);
    std::cout << "NativeStagePreflightEnvironment context_profile_mask=" << profile_mask
        << " locale_numeric=" << std::setlocale(LC_NUMERIC, nullptr) << " gl=" << glGetString(GL_VERSION)
        << " glsl=" << glGetString(GL_SHADING_LANGUAGE_VERSION)
        << " renderer=" << glGetString(GL_RENDERER) << " resources=" << resources_dir()
        << " large_asset_load_count=0 production_shader_bytes_unchanged=1\n";
    const auto source_path = std::filesystem::path(resources_dir()) /
        "shaders/140/surface_paint/gpu_surface_paint_persistent_hierarchy_publish.cs";
    std::ifstream input(source_path, std::ios::binary);
    check(bool(input), "native preflight publish shader input");
    const std::string source{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    std::string source_prefix_hex;
    const char* hex_digits = "0123456789ABCDEF";
    for (size_t i = 0u; i < std::min<size_t>(64u, source.size()); ++i) {
        const auto byte = static_cast<unsigned char>(source[i]);
        source_prefix_hex.push_back(hex_digits[byte >> 4u]);
        source_prefix_hex.push_back(hex_digits[byte & 15u]);
    }
    std::string first_line = source.substr(0u, std::min<size_t>(64u, source.find('\n')));
    for (auto& byte : first_line) if (static_cast<unsigned char>(byte) < 32u ||
        static_cast<unsigned char>(byte) >= 127u) byte = '?';
    std::cout << "NativeStagePreflightInput path=" << source_path.string() << " bytes=" << source.size()
        << " fnv64=" << preflight_source_hash(source) << " expected_shader_stage=" << GL_COMPUTE_SHADER
        << " reader_bad=" << input.bad() << " first_line_ascii=" << first_line
        << " first64_hex=" << source_prefix_hex << " header_not_assumed=1 payload_forwarded_unchanged=1\n";
    std::ofstream reader_capture(output_directory / "native-preflight-std_reader.captured.glsl", std::ios::binary);
    reader_capture.write(source.data(), std::streamsize(source.size())); reader_capture.close();
    NativePreflightShaderCapture capture(output_directory);
    // File first reproduces the failing cold native entry without a raw
    // compute compile quietly prewarming the driver's built-in cache.
    GLShaderProgram::ShaderFilenames files{};
    files[static_cast<size_t>(GLShaderProgram::EShaderType::Compute)] =
        "140/surface_paint/gpu_surface_paint_persistent_hierarchy_publish.cs";
    preflight_shader_method = "production_file";
    GLShaderProgram file_program;
    const bool file = file_program.init_from_files("native_preflight_publish_file", files);
    GLShaderProgram::ShaderSources text_sources{};
    text_sources[static_cast<size_t>(GLShaderProgram::EShaderType::Compute)] = source;
    preflight_shader_method = "production_text";
    GLShaderProgram text_program;
    const bool text = text_program.init_from_texts("native_preflight_publish_text", text_sources);
    preflight_shader_method = "raw_compute";
    const bool raw = native_preflight_raw_compute(source);
    std::cout << "NativeStagePreflightCompile raw=" << raw << " production_text=" << text
        << " production_file=" << file << " captured_calls=" << preflight_shader_capture_count
        << " actual_gl=1 source_or_dialect_rewritten=0\n";

    // Exercise the exact new-entry stage hook on a real twelve-facet cube,
    // without importing or copying the external large asset.
    const uint64_t initial_ledger = surface_paint_host_memory().stats().used_bytes;
    {
        Model source_model;
        auto* source_volume = source_model.add_object()->add_volume(make_cube(10., 10., 10.));
        const TriangleMesh& source_mesh = source_volume->mesh();
        auto& annotation = source_volume->mmu_segmentation_facets;
        EntryChainResources mesh;
        mesh.renderer.init_mesh_resources(mesh.render, 0, source_mesh, 1u, nullptr);
        mesh.pipeline.init_mesh_resources(mesh.stroke, 0, source_mesh, nullptr, 1u, &mesh.render);
        GpuPaintAuthorityProjectRegistry registry; GpuPaintAuthorityProjectReport project_report;
        check(registry.reset_project(source_model.id().id, project_report) == GpuPaintAuthorityProjectStatus::Applied,
            "native small preflight project registry");
        GpuPaintAuthorityRuntimeRestoreRequest request;
        request.rollout_stage = gpu_paint_requested_hierarchy_rollout_stage();
        request.key.project_identity = source_model.id().id;
        request.key.object_id = source_volume->get_object()->id().id;
        request.key.volume_id = source_volume->id().id;
        check(gpu_paint_hierarchy_compatibility_mesh_hash(source_mesh, request.key.mesh_hash), "native small preflight mesh identity");
        request.facet_count = uint32_t(source_mesh.facets_count()); request.new_epoch_revision = {1u, 1u, 1u, 0u};
        request.structural_node_budget = gpu_paint_sparse_hierarchy_node_budget();
        request.compatibility_budget = gpu_paint_hierarchy_compatibility_default_budget();
        request.allow_empty_annotation_import = true; request.prepare_import_async = true;
        request.import_refresh_host_budget = true;
        request.import_gpu_headroom_bytes = gpu_paint_query_memory_budget(0u).gpu_limit_bytes;
        GpuPaintAuthorityRuntimeRestoreCandidate candidate; GpuPaintAuthorityRuntimeRestoreReport report;
        const auto status = gpu_paint_prepare_authority_runtime_restore(registry, source_mesh, annotation, request, candidate, report);
        check(status == GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported && candidate.ready &&
            candidate.store.initialized && candidate.private_registry && report.published_registry_proof,
            "native small preflight actual empty runtime import");
        registry.swap(*candidate.private_registry); candidate.private_registry.reset();
        mesh.stroke.sparse_hierarchy_store = candidate.store;
        mesh.stroke.hierarchy_compatibility = std::move(candidate.compatibility);
        preflight_shader_method = "pipeline_publish";
        const bool staged = mesh.pipeline.stage_persistent_hierarchy_preview(mesh.render, mesh.stroke,
            candidate.store.store.revision().commit_revision);
        std::cout << "NativeStagePreflightStage staged=" << staged << " residency_created=" << bool(mesh.render.paged_store_residency)
            << " source_facets=" << request.facet_count << " actual_runtime_import=1 manual_page_seed=0\n";
        check(staged && mesh.render.paged_store_residency, "native small preflight real pipeline Store-to-Page stage");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (mesh.render.paged_store_residency->poll() == GpuPaintPagedStoreResidencyStatus::Pending) {
            check(std::chrono::steady_clock::now() < deadline, "finite native small preflight publication");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const auto view = mesh.render.paged_store_residency->view();
        check(mesh.render.paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
            view.resident && view.publication_verified, "native small preflight actual GPU verified Ready");
        std::cout << "NativeStagePreflightReady actual_gpu_verified=1 status=ready source_facets=" << view.root_count << '\n';
        sample(metrics, "native_small_preflight_actual_page_ready");
    }
    check(surface_paint_host_memory().stats().used_bytes == initial_ledger, "native small preflight owner cleanup");
    check(raw && text && file, "raw/text/file production shader compilation must all succeed without source changes");
}
} // namespace

int main(int argc, char** argv)
{
    std::cout << std::unitbuf;
    if(argc==2 && std::string(argv[1])=="--block-self-test") {
        try {PageHoverTest::check_borrowed_facet_neighbors();
            const auto w=PageHoverTest::BlockWindow::bounded(1000,768,232,64,30000);
            check(w.batch_limit(63,16)==1 && w.processed(1000)==232,"native window bounds self-test");
            std::cout<<"{\"schema\":\"gpu_fill_native_window_v1\",\"self_test_passed\":true}\n";return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc==3 && std::string(argv[1])=="--block-config-check") {
        try {(void)PageHoverTest::NativeWindowConfig::load(argv[2]);
            std::cout<<"{\"schema\":\"gpu_fill_native_window_v1\",\"config_valid\":true}\n";return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 2;}
    }
    if(argc==3 && std::string(argv[1])=="--component-config-check") {
        try {(void)PageHoverTest::NativeComponentConfig::load(argv[2]);
            std::cout<<"{\"schema\":\"gpu_fill_native_component_v1\",\"config_valid\":true}\n";return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 2;}
    }
    if(argc==3 && std::string(argv[1])=="--complete-groups-config-check") {
        try {(void)PageHoverTest::NativeComponentConfig::load(argv[2],true);
            std::cout<<"{\"schema\":\"gpu_fill_native_component_v1\",\"config_valid\":true}\n";return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 2;}
    }
    if(argc==3 && std::string(argv[1])=="--group-census-config-check") {
        try {(void)PageHoverTest::NativeGroupCensusConfig::load(argv[2]);
            std::cout<<"{\"schema\":\"gpu_fill_group_census_v1\",\"config_valid\":true}\n";return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 2;}
    }
    if(argc==3 && std::string(argv[1])=="--cpu-sparse-config-check") {
        try {(void)PageHoverTest::NativeComponentConfig::load(argv[2],false,true);
            std::cout<<"{\"schema\":\"gpu_fill_native_component_v1\",\"config_valid\":true}\n";return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 2;}
    }
    if(argc==2 && std::string(argv[1])=="--cpu-sparse-core-self-test") {
        try {std::cout<<PageHoverTest::cpu_sparse_core_self_test().dump()<<'\n';return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc==3 && std::string(argv[1])=="--cpu-sparse-core-fixture") {
        try {std::ifstream input(argv[2],std::ios::binary);
            if(!input)throw std::invalid_argument("CPU sparse core fixture missing");
            const auto fixture=nlohmann::json::parse(input);
            std::cout<<PageHoverTest::cpu_sparse_core_fixture(fixture).dump()<<'\n';return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc==3 && std::string(argv[1])=="--cpu-sparse-gpu-self-test") {
        try {HiddenContext context;
            std::cout<<PageHoverTest::cpu_sparse_gpu_self_test(argv[2]).dump()<<'\n';return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    bool legacy = false, entry_chain = false, native_preflight = false, preflight_before_wx = false;
    std::string block_config_path,component_config_path,census_config_path,complete_groups_config_path,cpu_sparse_config_path;
    bool arguments_valid = argc >= 5 && argc <= 9;
    for (int i = 5; arguments_valid && i < argc; ++i) {
        const std::string option(argv[i]);
        if (option == "--legacy-baseline" && !legacy) legacy = true;
        else if (option == "--entry-chain" && !entry_chain) entry_chain = true;
        else if (option == "--native-stage-preflight" && !native_preflight) native_preflight = true;
        else if (option == "--preflight-before-wx" && !preflight_before_wx) preflight_before_wx = true;
        else if(option=="--block-window" && block_config_path.empty() && i+1<argc) {
            block_config_path=argv[++i];entry_chain=true;
        }
        else if(option=="--component" && component_config_path.empty() && i+1<argc) {
            component_config_path=argv[++i];entry_chain=true;
        }
        else if(option=="--complete-groups" && complete_groups_config_path.empty() && i+1<argc) {
            complete_groups_config_path=argv[++i];entry_chain=true;
        }
        else if(option=="--cpu-sparse" && cpu_sparse_config_path.empty() && i+1<argc) {
            cpu_sparse_config_path=argv[++i];entry_chain=true;
        }
        else if(option=="--group-census" && census_config_path.empty() && i+1<argc) {
            census_config_path=argv[++i];entry_chain=true;
        }
        else arguments_valid = false;
    }
    if ((preflight_before_wx && !native_preflight) || (native_preflight && (legacy || entry_chain))) arguments_valid = false;
    if(!block_config_path.empty() && (legacy || native_preflight || preflight_before_wx))arguments_valid=false;
    if(!component_config_path.empty() && (!block_config_path.empty() || legacy || native_preflight || preflight_before_wx))arguments_valid=false;
    if(!census_config_path.empty() && (!block_config_path.empty() || !component_config_path.empty() || legacy || native_preflight || preflight_before_wx))arguments_valid=false;
    if(!complete_groups_config_path.empty() && (!block_config_path.empty() || !component_config_path.empty() || !census_config_path.empty() || legacy || native_preflight || preflight_before_wx))arguments_valid=false;
    if(!cpu_sparse_config_path.empty() && (!block_config_path.empty() || !component_config_path.empty() || !census_config_path.empty() || !complete_groups_config_path.empty() || legacy || native_preflight || preflight_before_wx))arguments_valid=false;
    if (!arguments_valid) {
        std::cerr << "Usage: gpu_paint_imported_scene_display_probe resources isolated_app_data asset.3mf metrics.json [--legacy-baseline] [--entry-chain | --block-window config.json | --component config.json | --group-census config.json | --complete-groups config.json | --cpu-sparse config.json] | --cpu-sparse-core-self-test | --cpu-sparse-core-fixture fixture.json | --cpu-sparse-gpu-self-test shader_directory | --cpu-sparse-config-check config.json | --block-self-test | --block-config-check config.json | --component-config-check config.json | --group-census-config-check config.json | --complete-groups-config-check config.json | --native-stage-preflight [--preflight-before-wx] (asset argument is unused in preflight)\n";
        return 2;
    }
    std::optional<PageHoverTest::NativeWindowConfig> block_config;
    if(!block_config_path.empty())try {
        block_config=PageHoverTest::NativeWindowConfig::load(block_config_path);
        check(std::filesystem::weakly_canonical(block_config->output.parent_path())==
            std::filesystem::weakly_canonical(std::filesystem::path(argv[4]).parent_path()),"native output must share owned metrics directory");
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 2;}
    std::optional<PageHoverTest::NativeComponentConfig> component_config;
    if(!component_config_path.empty() || !complete_groups_config_path.empty() || !cpu_sparse_config_path.empty())try {
        const bool complete_groups=!complete_groups_config_path.empty(),cpu_sparse=!cpu_sparse_config_path.empty();
        component_config=PageHoverTest::NativeComponentConfig::load(cpu_sparse ? cpu_sparse_config_path :
            (complete_groups ? complete_groups_config_path : component_config_path),complete_groups,cpu_sparse);
        check(std::filesystem::weakly_canonical(component_config->output.parent_path())==
            std::filesystem::weakly_canonical(std::filesystem::path(argv[4]).parent_path()),"component output must share owned metrics directory");
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 2;}
    std::optional<PageHoverTest::NativeGroupCensusConfig> census_config;
    if(!census_config_path.empty())try {
        census_config=PageHoverTest::NativeGroupCensusConfig::load(census_config_path);
        check(std::filesystem::weakly_canonical(census_config->output.parent_path())==
            std::filesystem::weakly_canonical(std::filesystem::path(argv[4]).parent_path()),"census output must share owned metrics directory");
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 2;}
    try {
        GpuPaintTest::RegressionMetrics report("actual_imported_scene_display_diagnostic",
            "Exact original3MF loaded once; optional real FacetsAnnotation::get_facets + per-color GLModel build/upload/draw/release, then actual indexed-source/legacy-compact renderer with real framebuffer readback and capacity inventory. Hidden WGL and wx shader registry, no OnInit/Plater/GLVolume::simple_render/gizmo entry or full GUI coverage. Nonempty depth/color readback is a draw witness, not a full independent paint pixel oracle. Optional --entry-chain additionally performs real fresh-budget async RuntimeRestore/registry import, canonical Page bootstrap and native compact upload/draw with source/stroke overlap. No copied99M snapshot, full GUI pressure reproduction, GPU VRAM, low-RAM-machine or click-latency claim.");
        {
            HiddenContext context;
            if (native_preflight && preflight_before_wx)
                native_preflight_before_wx(argv[1], std::filesystem::path(argv[4]).parent_path());
            HiddenApp app(argv[1], argv[2]); Target target;
            if (native_preflight) {
                report.run("optional_native_small_cube_stage_shader_preflight", [&](auto& metrics) {
                    native_stage_preflight(std::filesystem::path(argv[4]).parent_path(), metrics);
                });
                report.write(argv[4]); std::cout << "Metrics: " << argv[4] << '\n'; return report.passed() ? 0 : 1;
            }
            auto model = std::make_shared<Model>(); Extras extras; ModelVolume* volume = nullptr;
            uint64_t original_token = 0u, original_timestamp = 0u;
            std::shared_ptr<const TriangleSelector::TriangleSplittingData> annotation;
            const std::vector<ColorRGBA> palette{{0.f, 1.f, 0.f, 1.f}, {0.f, 1.f, 0.f, 1.f},
                {0.f, 0.3f, 1.f, 1.f}, {1.f, 0.f, 0.5f, 1.f}, {1.f, 0.4f, 0.f, 1.f}};
            Transform3d camera = Transform3d::Identity(); std::vector<float> legacy_depth;
            std::vector<uint8_t> legacy_colors;
            const auto unchanged = [&] {
                uint64_t token = 0u;
                check(volume && gpu_paint_authority_annotation_token(volume->mmu_segmentation_facets.get_data(), token) &&
                    token == original_token && volume->mmu_segmentation_facets.timestamp() == original_timestamp &&
                    annotation.get() == &volume->mmu_segmentation_facets.get_data(), "original aliased paint/token/epoch must remain unchanged");
            };
            report.run("single_production_load_preserves_original_paint", [&](auto& metrics) {
                check(std::filesystem::file_size(argv[3]) == 163589588u, "require the exact original new-save-8 asset size");
                sample(metrics, "before_single_source_load"); DynamicPrintConfig config;
                ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
                bool is_bbl = false; Semver version;
                check(load_bbs_3mf(argv[3], &config, &substitutions, model.get(), &extras.plates, &extras.presets,
                    &is_bbl, &version, nullptr, LoadStrategy::LoadModel | LoadStrategy::Silence), "production 3MF load");
                for (auto* object : model->objects) for (auto* candidate : object->volumes)
                    if (candidate->is_model_part() && candidate->mesh().facets_count() == 8461756u) {
                        check(!volume, "ambiguous actual source volume"); volume = candidate;
                    }
                check(volume && volume->mesh().its.vertices.size() == 4244886u && volume->is_mm_painted(), "exact actual source mesh");
                check(volume->mmu_segmentation_facets.get_data().triangles_to_split.size() == 2420040u &&
                    gpu_paint_authority_annotation_token(volume->mmu_segmentation_facets.get_data(), original_token) &&
                    original_token == 15439889346104766820ull, "full original persisted paint token/roots");
                original_timestamp = volume->mmu_segmentation_facets.timestamp(); camera = camera_for(volume->mesh());
                // The shared Model owns this address for the whole detached producer lifetime.
                annotation = std::shared_ptr<const TriangleSelector::TriangleSplittingData>(model,
                    &volume->mmu_segmentation_facets.get_data()); unchanged();
                sample(metrics, "single_source_loaded_no_annotation_copy");
                std::cout << "ActualSceneDisplayAsset source_load_count=1 annotation_alias=1 annotation_copy_bytes=0"
                    << " source_facets=8461756 vertices=4244886 painted_roots=2420040 annotation_token=" << original_token
                    << " actual_gui_entry=0 actual_simple_render=0 actual_gl=1\n";
            });
            if (legacy) report.run("optional_real_legacy_facets_glmodel_upload_draw_release", [&](auto& metrics) {
                unchanged(); const uint64_t initial_ledger = surface_paint_host_memory().stats().used_bytes;
                sample(metrics, "legacy_before_real_get_facets");
                std::vector<indexed_triangle_set> parts;
                volume->mmu_segmentation_facets.get_facets(*volume, parts);
                uint64_t triangles = 0u, part_capacity = 0u;
                for (const auto& part : parts) triangles += part.indices.size();
                for (const auto& part : parts) part_capacity += uint64_t(part.vertices.capacity()) * sizeof(Vec3f) +
                    uint64_t(part.indices.capacity()) * sizeof(Vec3i32);
                check(triangles == 81250912u, "real original get_facets expanded leaf count");
                sample(metrics, "legacy_real_facets_ready");
                std::vector<GLModel> models(parts.size());
                for (size_t i = 0u; i < parts.size(); ++i) if (!parts[i].indices.empty()) {
                    models[i].init_from(parts[i]); sample(metrics, "legacy_one_color_cpu_model_ready");
                }
                uint64_t model_capacity = 0u;
                for (const auto& object : models) model_capacity += uint64_t(object.get_geometry().vertices.capacity()) * sizeof(float) +
                    uint64_t(object.get_geometry().indices.capacity()) * sizeof(unsigned int);
                sample(metrics, "legacy_all_cpu_models_overlap_facets");
                std::vector<indexed_triangle_set>().swap(parts); sample(metrics, "legacy_facets_released_models_retained");
                target.clear(); auto* shader = wxGetApp().get_shader("gouraud"); check(shader, "real legacy shader registry");
                shader->start_using(); guides(*shader, camera); std::set<GLuint> buffers;
                for (size_t i = 0u; i < models.size(); ++i) if (models[i].is_initialized()) {
                    models[i].set_color(adjust_color_for_rendering(palette[std::min(i, palette.size() - 1u)]));
                    sample(metrics, "legacy_color_before_real_upload_draw"); models[i].render();
                    const auto data = models[i].get_render_data();
                    check(data && data->vbo_id && data->ibo_id, "real GLModel uploaded both buffers");
                    buffers.insert(data->vbo_id); buffers.insert(data->ibo_id);
                    sample(metrics, "legacy_color_after_real_upload_draw");
                }
                shader->stop_using(); glFinish(); check(glGetError() == GL_NO_ERROR, "actual legacy GLModel draw");
                legacy_depth = target.depths(); check(coverage(legacy_depth) > 64u, "legacy draw must populate real depth pixels");
                legacy_colors = target.colors(); material_pixels("legacy", legacy_colors, legacy_depth, palette);
                save_image(std::filesystem::path(argv[4]).parent_path() / "actual_scene_legacy.ppm", legacy_colors);
                const uint64_t gpu_bytes = inventory(buffers);
                std::cout << "ActualSceneLegacy expanded_triangles=" << triangles << " facets_capacity_bytes=" << part_capacity
                    << " glmodel_preupload_capacity_bytes=" << model_capacity << " requested_gl_buffer_bytes=" << gpu_bytes
                    << " unique_gl_buffers=" << buffers.size() << " covered_pixels=" << coverage(legacy_depth)
                    << " rgba_hash=" << target.color_hash() << " actual_get_facets=1 actual_glmodel_upload_draw=1"
                    << " actual_simple_render=0 actual_plater=0 actual_vram_unmeasured=1\n";
                for (auto& object : models) object.reset(); models.clear(); require_deleted(buffers);
                check(surface_paint_host_memory().stats().used_bytes == initial_ledger, "legacy selector owners leaked paint ledger");
                unchanged(); sample(metrics, "legacy_models_and_owned_gl_buffers_released");
            });
            if(!block_config) report.run("real_indexed_legacy_compact_render_capacity_and_release", [&](auto& metrics) {
                unchanged(); const uint64_t initial_ledger = surface_paint_host_memory().stats().used_bytes;
                MeshOwner mesh; sample(metrics, "compact_before_indexed_source_resources");
                mesh.renderer.init_committed_scene_indexed_resources(mesh.resources, 0, volume->mesh(), 1u, 1u);
                check(mesh.resources.initialized && mesh.resources.lightweight_overlay &&
                    mesh.resources.source_facet_count == 8461756u && mesh.resources.index_count == GLsizei(8461756u * 3u),
                    "actual complete indexed scene source resources");
                sample(metrics, "compact_indexed_source_ready");
                auto* shader = wxGetApp().get_shader("gpu_paint_gouraud"); check(shader, "actual compact shader registry");
                GpuPaintIndexedBodyGuides body_guides;
                body_guides.z_range = {{-std::numeric_limits<float>::max(), std::numeric_limits<float>::max()}};
                check_source_bytes(mesh.resources, volume->mesh());
                const uint64_t source_ledger = surface_paint_host_memory().stats().used_bytes;
                const auto source_buffers = compact_buffers(mesh.resources);
                const uint64_t source_gpu_bytes = inventory(source_buffers);
                {
                    const uint64_t finite_limit = source_ledger + (1u << 20u);
                    LedgerLimitGuard quota(finite_limit);
                    const auto refused = mesh.renderer.prepare_legacy_compact_baseline(mesh.resources, *annotation);
                    check(refused == GpuPaintSceneCompactStatus::Unsupported &&
                        !mesh.resources.legacy_compact_projection &&
                        surface_paint_host_memory().stats().used_bytes == source_ledger &&
                        surface_paint_host_memory().stats().limit_bytes == finite_limit,
                        "real80MiB cold input must reject under1MiB extra ledger room before immutable capture or policy-cap mutation");
                }
                std::cout << "ActualSceneColdQuotaDenied actual_annotation=1 finite_added_bytes=1048576"
                    << " status=unsupported new_projection=0 ledger_delta=0 original_limit_restored=1 fake_os=0\n";
                const auto reject_unsupported = [&](const char* reason,
                    const std::shared_ptr<const TriangleSelector::TriangleSplittingData>& input,
                    const std::vector<ColorRGBA>& colors, bool wireframe) {
                    check(!mesh.resources.legacy_compact_projection, "old bool negative starts without derivative");
                    shader->start_using(); guides(*shader, camera);
                    const bool result = mesh.renderer.render_legacy_compact_baseline(mesh.resources, input, colors,
                        Transform3d::Identity(), camera, Transform3d::Identity(), {{0.f, 0.f, 0.f, 1.f}}, body_guides, wireframe);
                    shader->stop_using();
                    check(!result && !mesh.resources.legacy_compact_projection &&
                        !mesh.resources.legacy_compact_ready && !mesh.resources.legacy_compact_root_buffer &&
                        !mesh.resources.legacy_compact_group_buffer && !mesh.resources.legacy_compact_group_tail_buffer &&
                        surface_paint_host_memory().stats().used_bytes == source_ledger &&
                        compact_buffers(mesh.resources) == source_buffers && inventory(source_buffers) == source_gpu_bytes,
                        "old bool unsupported display must reject before creating CPU or GL derivative resources");
                    std::cout << "ActualSceneOldBoolDenied reason=" << reason
                        << " new_projection=0 ledger_delta=0 new_gl_derivative_buffers=0\n";
                };
                reject_unsupported("wireframe", annotation, palette, true);
                auto transparent = palette; transparent[2] = ColorRGBA(0.f, 0.3f, 1.f, 0.5f);
                reject_unsupported("transparent_palette", annotation, transparent, false);
                reject_unsupported("empty_palette", annotation, {}, false);
                reject_unsupported("palette_over128", annotation, std::vector<ColorRGBA>(129u, palette.front()), false);
                reject_unsupported("null_annotation", {}, palette, false);
                unchanged(); sample(metrics, "compact_real_quota_and_unsupported_api_negatives_preserved_source");

                // Start the genuine large owned capture, then abandon it through
                // the public release operation. Weak ownership observes worker
                // retirement without accidentally retaining its input payload.
                const auto started = mesh.renderer.prepare_legacy_compact_baseline(mesh.resources, *annotation);
                auto abandoned = mesh.resources.legacy_compact_projection;
                check(started == GpuPaintSceneCompactStatus::Pending && abandoned && abandoned->snapshot &&
                    abandoned->snapshot_host_bytes > (1u << 20u) &&
                    !abandoned->ready.load(std::memory_order_acquire),
                    "actual large capture must really start and remain pending before cancellation");
                const uint64_t cancelled_capture_bytes = abandoned->snapshot_host_bytes;
                std::weak_ptr<GpuPaintLegacyCompactProjection> retired = abandoned;
                gpu_paint_release_legacy_compact_projection(mesh.resources);
                check(!mesh.resources.legacy_compact_projection && abandoned->cancelled.load(std::memory_order_relaxed),
                    "public release must detach and cancel the actual captured worker");
                abandoned.reset(); const auto cancelled_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                check(PageHoverTest::wait_for_owner_retirement(retired,
                    [] { return surface_paint_host_memory().stats().used_bytes; }, source_ledger, cancelled_deadline),
                    "cancelled actual producer and capture metadata must retire within their finite deadline");
                check(surface_paint_host_memory().stats().used_bytes == source_ledger &&
                    compact_buffers(mesh.resources) == source_buffers,
                    "cancelled capture/control metadata must release to the source-only baseline before re-entry");
                std::cout << "ActualSceneColdCancel pending_capture=1 snapshot_host_bytes=" << cancelled_capture_bytes
                    << " public_release=1 cancelled_owner_expired=1 ledger_delta=0 actual_worker_terminated=1\n";
                unchanged(); sample(metrics, "compact_cancelled_actual_capture_retired_before_reentry");
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
                bool drawn = false; size_t polls = 0u;
                do {
                    check(std::chrono::steady_clock::now() < deadline, "finite real compact parser/upload deadline");
                    const auto prepared = mesh.renderer.prepare_legacy_compact_baseline(mesh.resources, *annotation);
                    check(prepared != GpuPaintSceneCompactStatus::Unsupported, "actual cold scene preparation rejected");
                    target.clear(); shader->start_using(); guides(*shader, camera);
                    if (prepared == GpuPaintSceneCompactStatus::Ready)
                        drawn = mesh.renderer.render_prepared_legacy_compact_baseline(mesh.resources, palette,
                            Transform3d::Identity(), camera, Transform3d::Identity(), {{0.f, 0.f, 0.f, 1.f}}, body_guides, false);
                    shader->stop_using(); ++polls;
                    const auto candidate = mesh.resources.legacy_compact_projection;
                    check(!candidate || !candidate->failed.load(std::memory_order_acquire), "actual compact producer/upload rejected");
                    if (!drawn) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                } while (!drawn);
                glFinish(); check(glGetError() == GL_NO_ERROR, "actual compact draw GL status");
                const auto depth = target.depths(); check(coverage(depth) > 64u, "compact draw must populate real depth pixels");
                const auto first_colors = target.colors(); material_pixels("compact", first_colors, depth, palette);
                save_image(std::filesystem::path(argv[4]).parent_path() / "actual_scene_compact.ppm", first_colors);
                auto candidate = mesh.resources.legacy_compact_projection;
                check(candidate && candidate->ready.load(std::memory_order_acquire) && candidate->draw_count != 0u &&
                    candidate->source_facets == 8461756u && candidate->planned_groups == 24263052u &&
                    candidate->cpu_limit_bytes != 0u && candidate->cpu_peak_bytes != 0u &&
                    candidate->cpu_peak_bytes <= candidate->cpu_limit_bytes &&
                    candidate->planned_gpu_bytes <= candidate->gpu_limit_bytes &&
                    candidate->max_material < palette.size(), "complete immutable real compact derivative");
                check(!candidate->snapshot && candidate->root_tokens.capacity() == 0u &&
                    candidate->group_words.capacity() == 0u,
                    "new cold producer must retire the tracked snapshot and CPU upload vectors after real upload");
                const auto buffers = compact_buffers(mesh.resources); const uint64_t gpu_bytes = inventory(buffers);
                const uint64_t ready_ledger = surface_paint_host_memory().stats().used_bytes;
                const uint64_t first_draw_count = candidate->draw_count;
                check(mesh.renderer.prepare_legacy_compact_baseline(mesh.resources, *annotation) == GpuPaintSceneCompactStatus::Ready,
                    "same completed derivative must remain Ready without recapture");
                target.clear(); shader->start_using(); guides(*shader, camera);
                const bool redrawn = mesh.renderer.render_prepared_legacy_compact_baseline(mesh.resources, palette,
                    Transform3d::Identity(), camera, Transform3d::Identity(), {{0.f, 0.f, 0.f, 1.f}}, body_guides, false);
                shader->stop_using(); glFinish();
                check(redrawn && mesh.resources.legacy_compact_projection == candidate &&
                    candidate->draw_count == first_draw_count + 1u && target.depths() == depth && target.colors() == first_colors &&
                    surface_paint_host_memory().stats().used_bytes == ready_ledger && compact_buffers(mesh.resources) == buffers,
                    "same prepared draw must reproduce exact fixed-camera color/depth without new capture or GL owners");
                std::cout << "ActualScenePreparedRedraw same_owner=1 rgba_equal=1 depth_equal=1"
                    << " ledger_delta=0 gl_names_preserved=1 fixed_camera_palette=1 cancelled_lane_reentered_ready=1\n";
                check(buffer_bytes(mesh.resources.legacy_compact_root_buffer) == uint64_t(candidate->source_facets) * sizeof(uint32_t),
                    "actual uploaded root buffer covers every source facet");
                check(buffer_bytes(mesh.resources.legacy_compact_group_buffer) +
                    buffer_bytes(mesh.resources.legacy_compact_group_tail_buffer) == candidate->planned_groups * 16u,
                    "actual uploaded group buffers cover the complete ready derivative");
                size_t silhouette_difference = 0u;
                if (!legacy_depth.empty()) for (size_t i = 0u; i < depth.size(); ++i)
                    silhouette_difference += (depth[i] < 1.f) != (legacy_depth[i] < 1.f);
                if (!legacy_colors.empty()) {
                    size_t changed_pixels = 0u; uint64_t absolute_difference = 0u;
                    for (size_t pixel = 0u; pixel < depth.size(); ++pixel) {
                        bool different = false;
                        for (size_t axis = 0u; axis < 3u; ++axis) {
                            const auto offset = pixel * 4u + axis;
                            const int delta = int(first_colors[offset]) - int(legacy_colors[offset]);
                            absolute_difference += uint64_t(std::abs(delta)); different = different || delta != 0;
                        }
                        changed_pixels += different;
                    }
                    std::cout << "ActualSceneLegacyCompactPixelDiff changed_rgb_pixels=" << changed_pixels
                        << " absolute_rgb_difference=" << absolute_difference
                        << " silhouette_different_pixels=" << silhouette_difference
                        << " lighting_may_differ=1 geometry_oracle=0 color_byte_equivalence_required=0\n";
                }
                sample(metrics, "compact_ready_cpu_derivative_retired_real_gl_retained");
                std::cout << "ActualSceneCompact root_capacity_bytes=" << candidate->root_tokens.capacity() * sizeof(uint32_t)
                    << " group_capacity_bytes=" << candidate->group_words.capacity() * sizeof(uint32_t)
                    << " root_cpu_size=" << candidate->root_tokens.size() << " group_cpu_size=" << candidate->group_words.size()
                    << " source_facets=" << candidate->source_facets << " planned_groups=" << candidate->planned_groups
                    << " planned_gpu_bytes=" << candidate->planned_gpu_bytes
                    << " snapshot_host_bytes=" << candidate->snapshot_host_bytes
                    << " cpu_limit_bytes=" << candidate->cpu_limit_bytes << " cpu_peak_bytes=" << candidate->cpu_peak_bytes
                    << " gpu_limit_bytes=" << candidate->gpu_limit_bytes
                    << " requested_gl_buffer_bytes=" << gpu_bytes << " unique_gl_buffers=" << buffers.size()
                    << " covered_pixels=" << coverage(depth) << " rgba_hash=" << target.color_hash() << " polls=" << polls
                    << " legacy_depth_comparison_available=" << !legacy_depth.empty()
                    << " silhouette_different_pixels=" << silhouette_difference
                    << " pixel_readback_nonempty_only=1 full_independent_pixel_oracle=0 actual_gui_entry=0 actual_gl=1"
                    << " probe_annotation_copy_bytes=0 production_snapshot_measured=1 production_cpu_upload_vectors_retired=1"
                    << " canonical_store_built=0 full_99M_snapshot_copied=0 actual_vram_unmeasured=1\n";
                // Ready publishes completed data before the worker lambda drops
                // its final owner/lane. Observe that real retirement finitely,
                // including allocate_shared's weak-held control metadata.
                std::weak_ptr<GpuPaintLegacyCompactProjection> final_owner = candidate;
                candidate.reset(); mesh.renderer.release_mesh_resources(mesh.resources); require_deleted(buffers);
                const auto final_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                while (!final_owner.expired() && std::chrono::steady_clock::now() < final_deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                check(final_owner.expired(), "released ready producer must retire every strong owner within its finite deadline");
                final_owner.reset();
                unchanged(); sample(metrics, "compact_source_and_renderer_gl_resources_released");
                check(surface_paint_host_memory().stats().used_bytes == initial_ledger, "compact cleanup leaked paint-ledger bytes");
            });
            if (entry_chain) report.run("actual_native_entry_chain_full_import_page_compact_draw_and_release", [&](auto& metrics) {
                unchanged();
                const uint64_t initial_ledger = surface_paint_host_memory().stats().used_bytes;
                std::set<GLuint> owned_buffers;
                std::weak_ptr<GpuPaintRootDisplayProjection> final_projection;
                std::weak_ptr<const SurfacePaintSparseHierarchy> final_store;
                sample(metrics, "entry_chain_before_source_and_native_resources");
                std::cout << "ActualEntryChainAsset source_load_count=1 source_facets=8461756 vertices=4244886"
                    << " painted_roots=2420040 expected_explicit_nodes=99472248 annotation_token=" << original_token
                    << " annotation_timestamp=" << original_timestamp << " actual_gui_entry=0 full_gui_pressure_replayed=0"
                    << " full_99M_snapshot_copied=0 actual_vram_unmeasured=1\n";
                {
                    EntryChainResources mesh;
                    // Match Page-authority GUI layout and its real source/topology
                    // overlap with decode. Never copy the mesh or seed Page data.
                    mesh.renderer.init_mesh_resources(mesh.render, 0, volume->mesh(), 1u, nullptr);
                    check(mesh.render.initialized && mesh.render.page_native_resources && mesh.render.lightweight_overlay &&
                        mesh.render.source_facet_count == 8461756u, "actual GUI Page-native indexed source layout");
                    mesh.pipeline.init_mesh_resources(mesh.stroke, 0, volume->mesh(), nullptr, 1u, &mesh.render);
                    check(mesh.stroke.initialized && mesh.stroke.page_native_resources &&
                        mesh.stroke.page_resource_admission_supported, "actual native stroke resource admission");
                    check_source_bytes(mesh.render, volume->mesh());
                    sample(metrics, "entry_chain_actual_source_and_stroke_before_decode");
                    gpu_paint_log_memory_snapshot(&mesh.render, &mesh.stroke, "actual_entry_chain_before_import");

                    GpuPaintAuthorityProjectRegistry registry;
                    GpuPaintAuthorityProjectReport registry_report;
                    const uint64_t project_id = model->id().id;
                    check(registry.reset_project(project_id, registry_report) == GpuPaintAuthorityProjectStatus::Applied,
                        "real fresh project registry");
                    GpuPaintAuthorityRuntimeRestoreRequest request;
                    request.rollout_stage = gpu_paint_requested_hierarchy_rollout_stage();
                    request.key.project_identity = project_id;
                    request.key.object_id = volume->get_object()->id().id;
                    request.key.volume_id = volume->id().id;
                    check(gpu_paint_hierarchy_compatibility_mesh_hash(volume->mesh(), request.key.mesh_hash),
                        "real complete mesh identity");
                    request.facet_count = 8461756u;
                    request.new_epoch_revision = {1u, 1u, 1u, 0u};
                    request.structural_node_budget = gpu_paint_sparse_hierarchy_node_budget();
                    request.compatibility_budget = gpu_paint_hierarchy_compatibility_default_budget();
                    request.prepare_import_async = true;
                    request.import_refresh_host_budget = true;
                    const auto observed_budget = gpu_paint_query_memory_budget(0u);
                    gpu_paint_log_memory_budget(observed_budget, "actual_entry_chain_before_import");
                    check(observed_budget.selected && observed_budget.telemetry.compute_supported &&
                        observed_budget.gpu_limit_bytes != 0u, "actual current-context device telemetry/admission");
                    request.import_gpu_headroom_bytes = observed_budget.gpu_limit_bytes;
                    EntryImportDrain drain(request, *annotation);
                    GpuPaintAuthorityRuntimeRestoreCandidate candidate;
                    GpuPaintAuthorityRuntimeRestoreReport restore_report;
                    GpuPaintAuthorityRuntimeRestoreStatus restore_status = GpuPaintAuthorityRuntimeRestoreStatus::InvalidInput;
                    const auto import_start = std::chrono::steady_clock::now();
                    const auto import_deadline = import_start + std::chrono::seconds(300);
                    size_t import_polls = 0u;
                    bool observed_deferred = false;
                    for (;;) {
                        restore_status = gpu_paint_prepare_authority_runtime_restore(registry, volume->mesh(),
                            volume->mmu_segmentation_facets, request, candidate, restore_report);
                        ++import_polls;
                        if (restore_status != GpuPaintAuthorityRuntimeRestoreStatus::DeferredImport) break;
                        observed_deferred = true;
                        request.entry_import = candidate.entry_import;
                        check(request.entry_import != nullptr, "actual async producer ticket retained between polls");
                        check(surface_paint_host_memory().stats().limit_bytes != UINT64_MAX,
                            "production fresh OS host publisher must install a finite ledger cap");
                        check(std::chrono::steady_clock::now() < import_deadline, "finite native async import deadline");
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                    std::cout << "ActualEntryChainRestore status=" << gpu_paint_authority_runtime_restore_status_name(restore_status)
                        << " actual_native_async=1 import_refresh_host_budget=1 observed_deferred=" << observed_deferred
                        << " published_registry_proof=" << restore_report.published_registry_proof
                        << " imported_new_epoch=" << restore_report.imported_new_epoch
                        << " annotation_unchanged=" << restore_report.annotation_unchanged
                        << " annotation_token=" << restore_report.annotation_token
                        << " semantic_verified=" << restore_report.legacy_semantic_equivalence_verified
                        << " exact_value_validated=" << restore_report.legacy_exact_value_validated
                        << " import_failure=" << static_cast<unsigned>(restore_report.import_failure)
                        << " polls=" << import_polls
                        << " elapsed_ms=" << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - import_start).count()
                        << " ledger_limit_bytes=" << surface_paint_host_memory().stats().limit_bytes << '\n';
                    check(restore_status == GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported && candidate.ready &&
                        candidate.imported_new_epoch && candidate.store.initialized && candidate.private_registry &&
                        restore_report.published_registry_proof && restore_report.annotation_unchanged &&
                        restore_report.annotation_token == original_token && restore_report.legacy_semantic_equivalence_verified &&
                        restore_report.legacy_exact_value_validated, "complete exact production runtime import and registry seal");
                    registry.swap(*candidate.private_registry); candidate.private_registry.reset();
                    // A completed producer is not retained through downstream consumers.
                    request.entry_import.reset(); candidate.entry_import.reset();
                    const auto receipt = candidate.store.store.snapshot_receipt();
                    check(receipt.valid() && receipt.identity().explicit_node_count == 99472248u &&
                        receipt.snapshot().nodes.size() == 99472248u &&
                        receipt.hierarchy_shared() == candidate.store.store.hierarchy_shared() &&
                        candidate.store.store.undo_depth() == 0u && candidate.store.store.redo_depth() == 0u,
                        "full canonical original node count/history-free immutable receipt without snapshot copy");
                    GpuPaintAuthorityModelVolumeKey leased_key;
                    GpuPaintSparseHierarchyStoreOwner leased_store;
                    check(registry.lease_canonical_store_for_scene_render(project_id, request.key.object_id,
                        request.key.volume_id, request.facet_count, leased_key, leased_store, registry_report, true, original_token) ==
                        GpuPaintAuthorityProjectStatus::Ready && leased_key.mesh_hash == request.key.mesh_hash &&
                        leased_store.store.hierarchy_shared() == receipt.hierarchy_shared(), "real installed registry exact token/mesh Store lease");
                    mesh.stroke.sparse_hierarchy_store = candidate.store;
                    mesh.stroke.hierarchy_compatibility = std::move(candidate.compatibility);
                    final_store = receipt.hierarchy_shared();
                    unchanged(); sample(metrics, "entry_chain_full_store_published_before_canonical_source");
                    gpu_paint_log_memory_snapshot(&mesh.render, &mesh.stroke, "actual_entry_chain_store_published");
                    std::cout << "ActualEntryChainStore explicit_nodes=" << receipt.identity().explicit_node_count
                        << " visible_hash=" << receipt.identity().visible_hash << " structure_hash=" << receipt.identity().structure_hash
                        << " history0=1 registry_lease_exact=1 annotation_token=" << original_token
                        << " retained_painted_roots=" << annotation->triangles_to_split.size()
                        << " receipt_shared_owner=1 full_snapshot_copy=0\n";

                    const auto page_start = std::chrono::steady_clock::now();
                    const auto page_deadline = page_start + std::chrono::seconds(180);
                    check(mesh.pipeline.stage_persistent_hierarchy_preview(mesh.render, mesh.stroke,
                        candidate.store.store.revision().commit_revision) && mesh.render.paged_store_residency,
                        "real production Store-to-Page stage without manual seed or trusted snapshot");
                    auto residency = mesh.render.paged_store_residency;
                    size_t page_polls = 0u;
                    while (residency->poll() == GpuPaintPagedStoreResidencyStatus::Pending) {
                        ++page_polls;
                        check(std::chrono::steady_clock::now() < page_deadline, "finite canonical source/Page publication deadline");
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                    const auto view = residency->view();
                    auto owner = residency->canonical_store_owner();
                    const auto baseline = residency->page_baseline();
                    const auto semantic = residency->semantic_identity();
                    check(residency->status() == GpuPaintPagedStoreResidencyStatus::Ready && view.resident && view.publication_verified &&
                        view.root_count == request.facet_count && owner && owner->initialized() && owner->history_size() == 0u &&
                        owner->history_cursor() == 0u && owner->current() &&
                        owner->current()->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
                        owner->current()->cpu_hierarchy_owner() == receipt.hierarchy_shared() && baseline.valid() && baseline.receipt &&
                        baseline.archive && baseline.archive->canonical_source && baseline.receipt->compatibility_identity_available() &&
                        baseline.receipt->identity() == receipt.identity() &&
                        baseline.archive->canonical_source->receipt().hierarchy_shared() == receipt.hierarchy_shared() &&
                        semantic.valid() && baseline.semantic_identity == semantic,
                        "actual GPU-verified Page and canonical source must preserve exact Store owner/identity/semantics");
                    mesh.render.enabled_for_mesh = true;
                    // PainterIntegration sets this for one selected selector.
                    // It grants cache scope, never authority or readiness.
                    mesh.render.canonical_frame_cache_scope_isolated = true;
                    sample(metrics, "entry_chain_actual_page_ready_before_root_display");
                    gpu_paint_log_memory_snapshot(&mesh.render, &mesh.stroke, "actual_entry_chain_page_ready");
                    std::cout << "ActualEntryChainResidency status=ready actual_pipeline_bootstrap=1 manual_page_seed=0"
                        << " gpu_verified=" << view.publication_verified << " source_root_count=" << view.root_count
                        << " canonical_owner_matches=1 store_receipt_matches=1 history0=1"
                        << " semantic_visible_hash=" << semantic.visible_hash << " semantic_structure_hash=" << semantic.structure_hash
                        << " semantic_logical_nodes=" << semantic.logical_node_count
                        << " canonical_source_retained_bytes=" << baseline.archive->canonical_source->retained_bytes()
                        << " staged_budget_bytes=" << residency->staged_budget_bytes() << " resident_bytes=" << residency->resident_bytes()
                        << " polls=" << page_polls
                        << " elapsed_ms=" << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - page_start).count() << '\n';

                    // StoreProjection keeps the original Store compatibility
                    // hash in its GPU view; Page semantic coverage is a separate
                    // identity. The Page-edit cache-key API intentionally rejects
                    // this origin. Match the production draw-coverage contract
                    // instead, without relabeling either exact identity.
                    const auto store_projection_compact_complete = [&]() {
                        const auto& src = mesh.render;
                        const auto current_view = residency->view();
                        const auto current_baseline = residency->page_baseline();
                        const auto current_owner = residency->canonical_store_owner();
                        const auto display = src.root_display_projection;
                        const auto& archive = baseline.archive;
                        return display && display->ready.load(std::memory_order_acquire) &&
                            !display->failed.load(std::memory_order_acquire) &&
                            !display->cancelled.load(std::memory_order_relaxed) &&
                            display->compact_build_complete && !display->compact_build_failed &&
                            src.paged_store_residency == residency &&
                            residency->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
                            residency->matches(baseline.revision, receipt.identity()) &&
                            residency->matches(baseline.revision, semantic) && current_owner == owner &&
                            current_owner && current_owner->current() &&
                            current_owner->current()->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
                            current_owner->current()->cpu_hierarchy_owner() == receipt.hierarchy_shared() &&
                            current_owner->current()->identity() == receipt.identity() &&
                            current_owner->current()->logical_revision() == baseline.revision &&
                            !baseline.page_authority && baseline.compatibility_identity_available &&
                            baseline.compatibility_identity == receipt.identity() &&
                            current_baseline.valid() && !current_baseline.page_authority &&
                            current_baseline.archive == archive && current_baseline.receipt == baseline.receipt &&
                            current_baseline.canonical_source == baseline.canonical_source &&
                            current_baseline.revision == baseline.revision &&
                            current_baseline.semantic_identity == semantic &&
                            current_baseline.compatibility_identity_available &&
                            current_baseline.compatibility_identity == receipt.identity() &&
                            residency->identity() == receipt.identity() && residency->semantic_identity() == semantic &&
                            archive && display->archive == archive && archive->page_semantic_tree &&
                            archive->page_semantic_tree->identity == semantic &&
                            archive->canonical_source == baseline.canonical_source &&
                            archive->canonical_source->receipt().hierarchy_shared() == receipt.hierarchy_shared() &&
                            current_view.resident && current_view.publication_verified &&
                            current_view.cow_root_override_count == 0u &&
                            current_view.root_count == archive->source_root_count &&
                            current_view.root_count == baseline.root_count &&
                            archive->source_root_count == src.source_facet_count &&
                            current_view.cow_parent_page_cache && current_view.cow_parent_page_cache->archive == archive &&
                            current_view.working_revision == baseline.revision.commit_revision &&
                            current_view.logical_hash == receipt.identity().visible_hash &&
                            display->publication_serial == current_view.publication_serial &&
                            display->working_revision == current_view.working_revision &&
                            display->logical_hash == current_view.logical_hash &&
                            display->uniform_roots == display->coverage.uniform_roots &&
                            display->mixed_roots == display->coverage.mixed_roots &&
                            display->compact_build_actual_groups == display->coverage.groups &&
                            display->compact_build_actual_mixed_roots == display->coverage.mixed_roots &&
                            src.compact_mixed_ready && src.root_display_buffer && src.root_display_texture &&
                            (display->coverage.mixed_roots == 0u ||
                                (src.compact_mixed_root_buffer && src.compact_mixed_root_texture &&
                                 src.compact_mixed_group_buffer && src.compact_mixed_group_texture)) &&
                            src.compact_mixed_group_split_bytes <= src.compact_mixed_uploaded_bytes &&
                            src.compact_mixed_group_split_bytes % 16u == 0u &&
                            (src.compact_mixed_group_split_bytes == src.compact_mixed_uploaded_bytes ||
                                (src.compact_mixed_group_tail_buffer && src.compact_mixed_group_tail_texture)) &&
                            src.root_display_publication_serial == display->publication_serial &&
                            src.root_display_working_revision == display->working_revision &&
                            src.root_display_logical_hash == display->logical_hash &&
                            src.compact_mixed_publication_serial == display->publication_serial &&
                            src.compact_mixed_working_revision == display->working_revision &&
                            src.compact_mixed_logical_hash == display->logical_hash &&
                            display->labels.empty() && display->compact_mixed_roots.empty() &&
                            display->compact_group_words.empty() &&
                            display->coverage.covers_draw(semantic, baseline.root_count, display->mixed_roots,
                                src.root_display_uploaded_bytes, src.compact_mixed_roots_uploaded_bytes,
                                src.compact_mixed_uploaded_bytes);
                    };
                    auto* shader = wxGetApp().get_shader("gpu_paint_gouraud");
                    check(shader && wxGetApp().get_shader("gpu_paint_source_body"), "real native compact and indexed source shaders");
                    GpuPaintIndexedBodyGuides body_guides;
                    body_guides.z_range = {{-std::numeric_limits<float>::max(), std::numeric_limits<float>::max()}};
                    const auto compact_start = std::chrono::steady_clock::now();
                    const auto compact_deadline = compact_start + std::chrono::seconds(300);
                    size_t compact_polls = 0u, provisional_frames = 0u;
                    // StoreProjection is not Page edit authority: drive the
                    // actual GUI renderer instead of the Page-commit preflight.
                    // Idle Pending frames may be visibly provisional, but only
                    // exact complete compact coverage can end this loop.
                    for (;;) {
                        target.clear(); shader->start_using(); guides(*shader, camera);
                        const bool frame_drawn = mesh.renderer.render_mesh(mesh.render, palette, Transform3d::Identity(), camera,
                            Transform3d::Identity(), {{0.f, 0.f, 0.f, 1.f}}, false, RenderBackend::SparsePreview, false,
                            false, 0u, nullptr, false, 0u, false, nullptr, false, false, nullptr, false, &body_guides, true);
                        shader->stop_using(); glFinish(); ++compact_polls;
                        check(glGetError() == GL_NO_ERROR, "actual native RootDisplay progress draw GL status");
                        provisional_frames += mesh.render.last_render_provisional;
                        const auto progress = mesh.render.root_display_projection;
                        if (progress && (progress->failed.load(std::memory_order_acquire) ||
                            (progress->ready.load(std::memory_order_acquire) && progress->compact_build_failed))) {
                            std::cout << "ActualEntryChainCompact status=rejected reason=" << progress->compact_build_failure_reason
                                << " planned_host_peak_bytes=" << progress->compact_build_planned_host_peak_bytes
                                << " compact_host_limit_bytes=" << progress->compact_build_host_limit_bytes << '\n';
                            check(false, "actual native RootDisplay budget/format producer rejected");
                        }
                        if (frame_drawn && mesh.render.last_render_used_gpu && mesh.render.last_render_compact_display &&
                            !mesh.render.last_render_provisional &&
                            store_projection_compact_complete()) break;
                        check(std::chrono::steady_clock::now() < compact_deadline,
                            "finite native GUI-render-driven compact preparation/upload deadline");
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    auto projection = mesh.render.root_display_projection;
                    check(projection && projection->ready.load(std::memory_order_acquire) && projection->compact_build_complete &&
                        !projection->failed.load(std::memory_order_acquire) && !projection->compact_build_failed &&
                        mesh.render.compact_mixed_ready && mesh.render.root_display_buffer &&
                        mesh.render.compact_mixed_root_buffer && mesh.render.compact_mixed_group_buffer &&
                        projection->compact_build_actual_groups != 0u && projection->compact_build_actual_mixed_roots != 0u &&
                        projection->compact_build_host_limit_bytes != 0u && projection->compact_build_gpu_limit_bytes != 0u &&
                        projection->archive == baseline.archive && projection->coverage.valid() &&
                        store_projection_compact_complete(),
                        "complete actual current-Page exact RootDisplay coverage/upload, not Page-body fallback");
                    check(buffer_bytes(mesh.render.root_display_buffer) == baseline.root_count &&
                        buffer_bytes(mesh.render.compact_mixed_root_buffer) ==
                        projection->compact_build_actual_mixed_roots * 2u * sizeof(uint32_t) &&
                        buffer_bytes(mesh.render.compact_mixed_group_buffer) +
                        buffer_bytes(mesh.render.compact_mixed_group_tail_buffer) ==
                        projection->compact_build_actual_groups * 4u * sizeof(uint32_t),
                        "actual native GL uploads cover every exact compact root/group");
                    // A real camera change invalidates the just-captured FBO
                    // signature. Require a fresh strict exact draw without
                    // idle-preview consent, rather than accepting a cache blit.
                    Transform3d strict_camera = camera;
                    strict_camera.translation().x() += 0.01;
                    target.clear(); shader->start_using(); guides(*shader, strict_camera);
                    const bool drawn = mesh.renderer.render_mesh(mesh.render, palette, Transform3d::Identity(), strict_camera,
                        Transform3d::Identity(), {{0.f, 0.f, 0.f, 1.f}}, false, RenderBackend::SparsePreview, false,
                        false, 0u, nullptr, false, 0u, false, nullptr, false, false, nullptr, false, &body_guides, false);
                    shader->stop_using(); glFinish();
                    check(drawn && mesh.render.last_render_used_gpu && mesh.render.last_render_compact_display &&
                        !mesh.render.last_render_provisional && store_projection_compact_complete() &&
                        glGetError() == GL_NO_ERROR,
                        "actual indexed source plus complete native compact first draw");
                    const auto depth = target.depths(); const auto colors = target.colors();
                    check(coverage(depth) > 64u && !colors.empty(), "actual native compact first draw must populate framebuffer");
                    check(residency->semantic_identity() == semantic && residency->canonical_store_owner() == owner &&
                        owner->current()->cpu_hierarchy_owner() == receipt.hierarchy_shared() &&
                        baseline.archive->canonical_source->receipt().identity() == receipt.identity(), "draw must retain exact original native owner and semantics");
                    material_pixels("entry_chain_native", colors, depth, palette);
                    if(block_config) {
                        check(mesh.stroke.facet_topology && wxGetApp().GetTopWindow()==nullptr,
                            "native block requires borrowed topology and no mainframe");
                        unchanged();sample(metrics,"native_block_window_before");
                        const auto original_buffers=entry_chain_buffers(mesh.render,residency->view());
                        const auto original_bytes=inventory(original_buffers);
                        auto window=PageHoverTest::run_native_block_window(*block_config,mesh.render,
                            volume->mesh(),*mesh.stroke.facet_topology);
                        unchanged();
                        check(original_buffers==entry_chain_buffers(mesh.render,residency->view()) &&
                            inventory(original_buffers)==original_bytes && wxGetApp().GetTopWindow()==nullptr,
                            "native window changed production ownership or created mainframe");
                        window["annotation_token"]=original_token;window["annotation_unchanged"]=true;
                        std::ofstream output(block_config->output,std::ios::binary);
                        output<<window.dump(2)<<'\n';output.close();check(bool(output),"native window output failed");
                        sample(metrics,"native_block_window_retired");
                        std::cout<<"NativeBlockWindow source_facets="<<mesh.render.source_facet_count
                            <<" gui_started=0 hidden_context=1 cpu_selector_prepared=0 borrowed_topology=1\n";
                    }
                    if(component_config) {
                        check(mesh.stroke.facet_topology && wxGetApp().GetTopWindow()==nullptr,
                            "native component requires borrowed topology and no mainframe");
                        unchanged();sample(metrics,"native_component_before");
                        const auto original_buffers=entry_chain_buffers(mesh.render,residency->view());
                        const auto original_bytes=inventory(original_buffers);
                        auto component_request=component_config->request;
                        component_request["annotation_token"]=original_token;
                        auto component=!cpu_sparse_config_path.empty()
                            ? PageHoverTest::run_native_cpu_sparse(component_request,mesh.render,volume->mesh(),*mesh.stroke.facet_topology)
                            : (!complete_groups_config_path.empty()
                                ? PageHoverTest::run_native_complete_groups(component_request,mesh.render,volume->mesh(),*mesh.stroke.facet_topology)
                                : PageHoverTest::run_native_component(component_request,mesh.render,volume->mesh(),*mesh.stroke.facet_topology));
                        unchanged();
                        check(original_buffers==entry_chain_buffers(mesh.render,residency->view()) &&
                            inventory(original_buffers)==original_bytes && wxGetApp().GetTopWindow()==nullptr,
                            "native component changed production ownership or created mainframe");
                        component["annotation_token"]=original_token;component["annotation_unchanged"]=true;
                        std::ofstream output(component_config->output,std::ios::binary);
                        output<<component.dump(2)<<'\n';output.close();check(bool(output),"native component output failed");
                        sample(metrics,"native_component_retired");
                    }
                    if(census_config) {
                        check(mesh.stroke.facet_topology && wxGetApp().GetTopWindow()==nullptr,
                            "group census requires borrowed topology and no mainframe");
                        unchanged();sample(metrics,"native_group_census_before");
                        const auto original_buffers=entry_chain_buffers(mesh.render,residency->view());
                        const auto original_bytes=inventory(original_buffers);
                        auto request=census_config->request;
                        request["annotation_token"]=original_token;
                        auto census=PageHoverTest::run_native_group_census(request,mesh.render,
                            volume->mesh(),*mesh.stroke.facet_topology);
                        unchanged();
                        check(original_buffers==entry_chain_buffers(mesh.render,residency->view()) &&
                            inventory(original_buffers)==original_bytes && wxGetApp().GetTopWindow()==nullptr,
                            "group census changed production ownership or created mainframe");
                        census["annotation_token"]=original_token;census["annotation_unchanged"]=true;
                        std::ofstream output(census_config->output,std::ios::binary);
                        output<<census.dump(2)<<'\n';output.close();check(bool(output),"group census output failed");
                        sample(metrics,"native_group_census_retired");
                    }
                    save_image(std::filesystem::path(argv[4]).parent_path() / "actual_entry_chain_native.ppm", colors);
                    owned_buffers = entry_chain_buffers(mesh.render, residency->view());
                    const uint64_t gpu_bytes = inventory(owned_buffers);
                    std::cout << "ActualEntryChainCompact status=ready compact_build_complete=" << projection->compact_build_complete
                        << " actual_groups=" << projection->compact_build_actual_groups
                        << " planned_groups=" << projection->compact_build_planned_groups
                        << " actual_mixed_roots=" << projection->compact_build_actual_mixed_roots
                        << " planned_mixed_roots=" << projection->compact_build_planned_mixed_roots
                        << " compact_host_limit_bytes=" << projection->compact_build_host_limit_bytes
                        << " planned_host_peak_bytes=" << projection->compact_build_planned_host_peak_bytes
                        << " actual_host_peak_bytes=" << projection->compact_build_host_peak_bytes
                        << " compact_gpu_limit_bytes=" << projection->compact_build_gpu_limit_bytes
                        << " admission_budget_bytes=" << projection->compact_admission_budget_bytes
                        << " admission_peak_bytes=" << projection->compact_admission_peak_bytes
                        << " admission_owner_bytes=" << projection->compact_admission_owner_bytes
                        << " count_source=" << projection->compact_build_count_source
                        << " failure_reason=" << projection->compact_build_failure_reason
                        << " requested_observed_gl_buffer_bytes=" << gpu_bytes << " observed_gl_buffer_names=" << owned_buffers.size()
                        << " indexed_source_body=1 native_compact_full_draw=1 covered_pixels=" << coverage(depth)
                        << " rgba_hash=" << target.color_hash() << " polls=" << compact_polls
                        << " provisional_progress_frames=" << provisional_frames
                        << " actual_gui_render_driver=1 default_active_roots_stage=1 strict_camera_redraw=1"
                        << " store_projection_coverage_verified=1 page_edit_cache_api_used=0"
                        << " store_compatibility_visible_hash=" << receipt.identity().visible_hash
                        << " page_semantic_visible_hash=" << semantic.visible_hash
                        << " elapsed_ms=" << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - compact_start).count()
                        << " actual_gl=1 actual_gui_entry=0 pixel_nonempty_witness_only=1 actual_vram_unmeasured=1\n";
                    unchanged(); sample(metrics, "entry_chain_complete_native_compact_first_draw");
                    gpu_paint_log_memory_snapshot(&mesh.render, &mesh.stroke, "actual_entry_chain_full_compact_draw");
                    final_projection = projection;
                    check(registry.clear_project(project_id, registry_report) == GpuPaintAuthorityProjectStatus::Applied,
                        "real registry release after complete native display");
                    // All receipts/leases/canonical owners leave this scope before
                    // the resource RAII owner retires its GL and shared Store.
                }
                require_deleted(owned_buffers);
                const auto release_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                while ((!final_projection.expired() || !final_store.expired()) && std::chrono::steady_clock::now() < release_deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                check(final_projection.expired() && final_store.expired(), "all native compact worker/Store strong owners must retire finitely");
                final_projection.reset(); final_store.reset();
                unchanged(); sample(metrics, "entry_chain_all_native_owners_and_gl_released");
                gpu_paint_log_buffer_lifetimes("actual_entry_chain_cleanup", 0u);
                check(surface_paint_host_memory().stats().used_bytes == initial_ledger, "full native entry chain leaked paint-ledger owners");
                std::cout << "ActualEntryChainCleanup annotation_unchanged=1 token_unchanged=1 timestamp_unchanged=1"
                    << " store_owners_retired=1 worker_owners_retired=1 observed_gl_buffers_deleted=1"
                    << " ledger_before=" << initial_ledger << " ledger_after=" << surface_paint_host_memory().stats().used_bytes
                    << " normal_finite_budget_policy=1 actual_gui_entry=0 actual_vram_unmeasured=1\n";
            });
        }
        report.write(argv[4]); std::cout << "Metrics: " << argv[4] << '\n'; return report.passed() ? 0 : 1;
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
