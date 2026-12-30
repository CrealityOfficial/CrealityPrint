// [FORMATTED BY CLANG-FORMAT 2026-05-11 19:10:09]
#include "libslic3r/libslic3r.h"
#include "GLCanvas3D.hpp"
#include "Overview/AssemblyStepsUtils.hpp"
#include "PrepareToolbarLayout.hpp"
#include "imgui/control_feedback.h"

#include <igl/unproject.h>
#include <unordered_map>

#include "libslic3r/BuildVolume.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/GCode/ThumbnailData.hpp"
#include "libslic3r/Geometry/ConvexHull.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Technologies.hpp"
#include "libslic3r/Tesselate.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/VirtualFilamentResolver.hpp"
#include "3DBed.hpp"
#include "3DScene.hpp"
#include "BackgroundSlicingProcess.hpp"
#include "GLShader.hpp"
#include "GUI.hpp"
#include "UITour.hpp"
#include "Tab.hpp"
#include "GUI_Preview.hpp"
#include "WipeTowerPreview.hpp"
#include "GCodeRenderer/PreviewLayerRange.hpp"
#include "OpenGLManager.hpp"
#include "LinuxDisplayBackend.hpp"
#include "Plater.hpp"
#include "MainFrame.hpp"
#include "GUI_App.hpp"
#include "GUI_ObjectList.hpp"
#include "GUI_Colors.hpp"
#include "FilamentPanel.h"
#include "slic3r/GUI/UIHelpers/ImGuiFilamentWidgets.hpp"
#include "Mouse3DController.hpp"
#include "I18N.hpp"
#include "NotificationManager.hpp"
#include "format.hpp"
#include "DailyTips.hpp"
#include "Widgets/NumberEntryDialog.hpp"

#include "slic3r/GUI/Gizmos/GLGizmoMeshBoolean.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoMmuSegmentation.hpp"
#include "GpuSurfacePaint/Rendering/SceneOverlayRenderer.hpp"
#include "GpuSurfacePaint/Integration/PainterProjectSave.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoEmboss.hpp"
#include "slic3r/GUI/AnalyticsDataUploadManager.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "slic3r/Utils/MacDarkMode.hpp"
#include "slic3r/Config/DispConfig.h"
#include <slic3r/GUI/GUI_Utils.hpp>
#include "slic3r/GUI/Widgets/SideButton.hpp"
#include "slic3r/Utils/TestHelper.hpp"
#include "slic3r/GUI/print_manage/data/DataCenter.hpp"

#if ENABLE_RETINA_GL
#include "slic3r/Utils/RetinaHelper.hpp"
#endif

#if AUTO_CONVERT_3MF
#include "AutoConvert3mfMgr.hpp"
#endif

#include "simple/filamentMapping/ImGuiFilamentPanel.hpp"
#include "simple/PrintSettingsPanel.hpp"
#include "simple/MCPChatPanel.hpp"

#include <glad/gl.h>

#include <wx/glcanvas.h>
#include <wx/eventfilter.h>
#include <wx/weakref.h>
#include <wx/bitmap.h>
#include <wx/dcmemory.h>
#include <wx/image.h>
#include <wx/settings.h>
#include <wx/tooltip.h>
#include <wx/utils.h>
#include <wx/debug.h>
#include <wx/fontutil.h>
#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#endif
// Print now includes tbb, and tbb includes Windows. This breaks compilation of wxWidgets if included before wx.
#include "libslic3r/Print.hpp"
#include "libslic3r/SLAPrint.hpp"

#include "wxExtensions.hpp"

#include <tbb/parallel_for.h>
#include <tbb/spin_mutex.h>

#include <boost/log/trivial.hpp>
#include <boost/algorithm/string/predicate.hpp>

#include <iostream>
#include <float.h>
#include <algorithm>
#include <functional>
#include <cmath>
#include <optional>
#include <thread>

#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif
#include <imgui/imgui_internal.h>

#include <imguizmo/ImGuizmo.h>
#include "libslic3r/common_header/common_header.h"

static constexpr const float TRACKBALLSIZE = 0.8f;

static Slic3r::ColorRGBA DEFAULT_BG_LIGHT_COLOR = {225 / 255.f, 228 / 255.f, 233 / 255.f, 1.f}; // #E1E4E9
static const Slic3r::ColorRGBA DEFAULT_BG_LIGHT_COLOR_DARK = {25 / 255.f, 29 / 255.f, 35 / 255.f, 1.f};
static Slic3r::ColorRGBA ERROR_BG_LIGHT_COLOR        = {0.753f, 0.192f, 0.039f, 1.0f};
static Slic3r::ColorRGBA ERROR_BG_LIGHT_COLOR_DARK   = {0.753f, 0.192f, 0.039f, 1.0f};

GLModel GLCanvas3D::s_full_screen_mesh;
GLCanvas3D::AssemblyViewPreviewDirection GLCanvas3D::s_assembly_view_preview_direction = GLCanvas3D::AssemblyViewPreviewDirection::Iso;
bool GLCanvas3D::s_show_assembly_view_preview_menu = false;

void GLCanvas3D::update_render_colors()
{
    DEFAULT_BG_LIGHT_COLOR = ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_3D_Background]);
}

void GLCanvas3D::load_render_colors() { RenderColor::colors[RenderCol_3D_Background] = ImGuiWrapper::to_ImVec4(DEFAULT_BG_LIGHT_COLOR); }

// static constexpr const float AXES_COLOR[3][3] = { { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } };

// Number of floats
static constexpr const size_t MAX_VERTEX_BUFFER_SIZE = 131072 * 6; // 3.15MB

namespace Slic3r { namespace GUI {
std::vector<GLCanvas3D::IsolatedVolumeInfo> GLCanvas3D::s_isolated_volumes;
bool GLCanvas3D::s_isolated_notification_shown = false;
bool GLCanvas3D::s_intersects_notification_shown = false;
bool GLCanvas3D::s_far_from_origin_notification_shown = false;
BoundingBoxf3 GLCanvas3D::s_bvh_primary_bounds;

void        report_gui_open_first_render(GLCanvas3D* canvas);
static bool s_simple_arrange_close_requested = false;

static constexpr bool surface_color_previews_enabled_for_canvas(
    GLCanvas3D::ECanvasType canvas_type) noexcept
{
    return canvas_type == GLCanvas3D::CanvasView3D;
}

static_assert(surface_color_previews_enabled_for_canvas(GLCanvas3D::CanvasView3D));
static_assert(!surface_color_previews_enabled_for_canvas(GLCanvas3D::CanvasPreview));
static_assert(!surface_color_previews_enabled_for_canvas(GLCanvas3D::CanvasAssembleView));

static bool supports_filament_nozzle_mapping()
{
    const auto* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return false;

    const auto& config = bundle->printers.get_edited_preset().config;
    const auto* option = config.option<ConfigOptionBool>("support_filament_nozzle_mapping");
    return option != nullptr && option->value;
}

static std::optional<size_t> runtime_filaments_count(const PresetBundle *bundle,
                                                     size_t              num_physical)
{
    if (bundle == nullptr)
        return num_physical;

    // Unknown/future Texture data and arithmetic/channel overflows retain their
    // raw assignments verbatim. There is no safe upper bound with which to
    // normalize facet states, so the caller must skip normalization entirely.
    if (bundle->texture_mapping.read_only_protected())
        return std::nullopt;

    const TextureMappingLayout layout = checked_texture_mapping_layout(
        texture_mapping_id_context(num_physical, bundle->mixed_filaments),
        bundle->texture_mapping.zone_count());
    return layout.executable() && layout.total_runtime_channels ?
        layout.total_runtime_channels : std::nullopt;
}

static bool texture_mapping_id_is_assignable(const PresetBundle *bundle,
                                              size_t              num_physical,
                                              unsigned int        filament_id_1based)
{
    if (bundle == nullptr)
        return size_t(filament_id_1based) <= num_physical;

    const VirtualFilamentResolver resolver(num_physical,
                                           bundle->mixed_filaments,
                                           bundle->texture_mapping);
    return resolver.resolve(filament_id_1based).status == VirtualFilamentStatus::Ready;
}

static std::string texture_mapping_component_label(const TextureMappingZone &zone)
{
    std::string label;
    for (const unsigned int component : zone.component_ids) {
        if (!label.empty())
            label += "+";
        label += "F" + std::to_string(component);
    }
    return label;
}

static bool should_show_filament_nozzle_mapping_ui()
{
    const auto* bundle = wxGetApp().preset_bundle;
    return bundle != nullptr && supports_filament_nozzle_mapping() &&
           bundle->has_mixed_selected_nozzle_variants();
}

static void set_filament_nozzle_mapping_mode(FilamentMapMode mode)
{
    auto* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return;

    auto* option = bundle->project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true);
    if (option == nullptr || option->value == mode)
        return;

    option->value = mode;
    if (auto* plater = wxGetApp().plater()) {
        plater->update_project_dirty_from_presets();
        plater->on_config_change(bundle->full_config());
        plater->invalid_slice_result_need_reslice();
    }
}

bool consume_simple_arrange_close_requested()
{
    const bool requested = s_simple_arrange_close_requested;
    s_simple_arrange_close_requested = false;
    return requested;
}

static bool render_simple_arrange_close_button(GLCanvas3D& canvas)
{
    if (!wxGetApp().easy_mode())
        return false;

    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window == nullptr)
        return false;

    const float scale       = std::max(1.0f, canvas.get_scale());
    const float button_size = 24.0f * scale;
    const float titlebar_h  = std::max(30.0f * scale, ImGui::GetFrameHeight());
    const ImVec2 pos(window->Pos.x + window->Size.x - button_size - 4.0f * scale,
                     window->Pos.y + 0.5f * (titlebar_h - button_size));
    const ImRect bb(pos, ImVec2(pos.x + button_size, pos.y + button_size));
    ImGuiID id = window->GetID("##simple_arrange_close_button");
    bool hovered = false;
    bool held    = false;
    ImGui::PushClipRect(ImVec2(0.0f, 0.0f), ImGui::GetIO().DisplaySize, false);
    ImGui::ItemAdd(bb, id);
    const bool pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held, ImGuiButtonFlags_PressedOnClickRelease);
    ImGui::PopClipRect();

    ImDrawList* draw_list = ImGui::GetForegroundDrawList();
    if (hovered || held) {
        const ImU32 hover_col = ImGui::GetColorU32(ImVec4(0.082f, 0.749f, 0.349f, 1.0f));
        draw_list->AddRect(bb.Min, bb.Max, hover_col, 2.0f * scale, 0, 1.0f * scale);
    }

    const ImU32 line_col = ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    const float pad       = 7.0f * scale;
    const float thickness = 2.0f * scale;
    draw_list->AddLine(ImVec2(bb.Min.x + pad, bb.Min.y + pad), ImVec2(bb.Max.x - pad, bb.Max.y - pad), line_col, thickness);
    draw_list->AddLine(ImVec2(bb.Min.x + pad, bb.Max.y - pad), ImVec2(bb.Max.x - pad, bb.Min.y + pad), line_col, thickness);

    if (pressed)
        s_simple_arrange_close_requested = true;
    return pressed;
}

namespace {

bool should_hide_easy_mode_scene_side_controls()
{
    return wxGetApp().easy_mode() && GetEmbeddedAIChatPanel() != nullptr;
}

void update_gizmo_after_selection_cleared(GLGizmosManager& gizmos)
{
    if (gizmos.get_current_type() == GLGizmosManager::TextureMapping)
        gizmos.refresh_on_off_state();
    else
        gizmos.reset_all_states();
}

} // namespace

#ifdef __WXGTK3__
// wxGTK3 seems to simulate OSX behavior in regard to HiDPI scaling support.
RetinaHelper::RetinaHelper(wxWindow* window) : m_window(window), m_self(nullptr) {}
RetinaHelper::~RetinaHelper() {}
float RetinaHelper::get_scale_factor() { return float(m_window->GetContentScaleFactor()); }
#endif // __WXGTK3__

// Fixed the collision between BuildVolume_Type::Convex and macro Convex defined inside /usr/include/X11/X.h that is included by WxWidgets 3.0.
#if defined(__linux__) && defined(Convex)
#undef Convex
#endif

GLCanvas3D::LayersEditing::~LayersEditing()
{
    if (m_z_texture_id != 0) {
        glsafe(::glDeleteTextures(1, &m_z_texture_id));
        m_z_texture_id = 0;
    }
    delete m_slicing_parameters;
}

const float GLCanvas3D::LayersEditing::THICKNESS_BAR_WIDTH = 70.0f;

void GLCanvas3D::LayersEditing::init()
{
    glsafe(::glGenTextures(1, (GLuint*) &m_z_texture_id));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_z_texture_id));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1));
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
}

void GLCanvas3D::LayersEditing::set_config(const DynamicPrintConfig* config)
{
    m_config = config;
    delete m_slicing_parameters;
    m_slicing_parameters   = nullptr;
    m_layers_texture.valid = false;
    m_layer_height_profile.clear();
}

void GLCanvas3D::LayersEditing::select_object(const Model& model, int object_id)
{
    const ModelObject* model_object_new = (object_id >= 0) ? model.objects[object_id] : nullptr;
    // Maximum height of an object changes when the object gets rotated or scaled.
    // Changing maximum height of an object will invalidate the layer heigth editing profile.
    // m_model_object->bounding_box() is cached, therefore it is cheap even if this method is called frequently.
    const float new_max_z = (model_object_new == nullptr) ? 0.0f : static_cast<float>(model_object_new->max_z());

    if (m_model_object != model_object_new || this->last_object_id != object_id || m_object_max_z != new_max_z ||
        (model_object_new != nullptr && m_model_object->id() != model_object_new->id())) {
        m_layer_height_profile.clear();
        delete m_slicing_parameters;
        m_slicing_parameters   = nullptr;
        m_layers_texture.valid = false;
        this->last_object_id   = object_id;
        m_model_object         = model_object_new;
        m_object_max_z         = new_max_z;
    }
}

bool GLCanvas3D::LayersEditing::is_allowed() const
{
    return wxGetApp().get_shader("variable_layer_height") != nullptr && m_z_texture_id > 0;
}

bool GLCanvas3D::LayersEditing::is_enabled() const { return m_enabled; }

void GLCanvas3D::LayersEditing::set_enabled(bool enabled) { m_enabled = is_allowed() && enabled; }

float GLCanvas3D::LayersEditing::s_overlay_window_width;

void GLCanvas3D::LayersEditing::render_variable_layer_height_dialog(const GLCanvas3D& canvas)
{
    if (!m_enabled)
        return;

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    const float scale = canvas.get_scale();
    const ImGuiWrapper::ToolPopupStyle popup_style(scale, canvas.m_is_dark);
    const ImVec2 popup_pos = canvas.get_toolbar_popup_position();
    imgui.set_draggable_window_pos(popup_pos.x, popup_pos.y, ImGuiCond_Always, 0.0f, 0.0f);

    ImGuiWrapper::push_toolbar_style(scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(20.0f * scale, (30.0f * scale - ImGui::GetFontSize()) * 0.5f));
    imgui.begin_with_drag(_L("Variable layer height"), ImGuiWrapper::TOOLBAR_WINDOW_FLAGS);
    ImGui::PopStyleVar();

    const float sliders_width = imgui.scaled(7.0f);
    const float input_box_width = std::max(2.0f * imgui.get_slider_icon_size().x, ImGui::CalcTextSize("0.00").x + 24.0f * scale);
    const auto quality_speed_text = _L("Quality / Speed");
    const auto smooth_text = _L("Smooth");
    const float label_width = std::max(imgui.calc_text_size(quality_speed_text).x, imgui.calc_text_size(smooth_text).x);
    const ImGuiStyle& style = ImGui::GetStyle();
    const float slider_left = style.WindowPadding.x + label_width + style.ItemSpacing.x;
    auto* input_canvas = wxGetApp().plater()->get_view3D_canvas3D();
    auto* event_target = const_cast<wxGLCanvas*>(canvas.get_wxglcanvas());

    ImGui::AlignTextToFramePadding();
    imgui.text(quality_speed_text);
    ImGui::SameLine(slider_left);
    ImGui::SetNextItemWidth(sliders_width);
    m_adaptive_quality = std::clamp(m_adaptive_quality, 0.0f, 1.0f);
    imgui.bbl_slider_float_style("##adaptive_slider", &m_adaptive_quality, 0.0f, 1.0f, "%.2f");

    ImGui::SameLine();
    double adaptive_quality = m_adaptive_quality;
    if (input_canvas->draw_input_double("##adaptive_input", &adaptive_quality, 0.05f, Vec2d(input_box_width, 30.0f * scale)))
        m_adaptive_quality = adaptive_quality;

    ImGui::SameLine();
    if (imgui.button(_L("Apply") + "##Adaptive"))
        wxPostEvent(event_target, Event<float>(EVT_GLCANVAS_ADAPTIVE_LAYER_HEIGHT_PROFILE, m_adaptive_quality));

    ImGui::Separator();

    ImGui::AlignTextToFramePadding();
    imgui.text(smooth_text);
    ImGui::SameLine(slider_left);
    ImGui::SetNextItemWidth(sliders_width);
    int radius = static_cast<int>(m_smooth_params.radius);
    const int v_min = 1;
    const int v_max = 10;
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4());
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4());
    if (ImGui::BBLSliderScalar("##radius_slider", ImGuiDataType_S32, &radius, &v_min, &v_max)) {
        radius = std::clamp(radius, v_min, v_max);
        m_smooth_params.radius = static_cast<unsigned int>(radius);
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();

    ImGui::SameLine();
    if (input_canvas->draw_input_int_v2("##radius_input", &radius, 1, &v_min, &v_max, Vec2d(input_box_width, 30.0f * scale)))
        m_smooth_params.radius = static_cast<unsigned int>(radius);

    ImGui::SameLine();
    if (imgui.button(_L("Apply") + "##Smooth"))
        wxPostEvent(event_target, HeightProfileSmoothEvent(EVT_GLCANVAS_SMOOTH_LAYER_HEIGHT_PROFILE, m_smooth_params));

    imgui.bbl_checkbox(_L("Keep the minimum floor height constant") + "##keep_min", m_smooth_params.keep_min);

    auto object_tab = dynamic_cast<TabPrintModel*>(wxGetApp().get_model_tab());
    auto object_cfg = object_tab->get_config();
    bool overhang_optimization_check_state = object_cfg->opt_bool("overhang_optimization");
    ImGui::SameLine(0.0f, 20.0f * scale);
    if (imgui.bbl_checkbox(_L("Enable Overhang Optimization") + "##overhang_optimization", overhang_optimization_check_state)) {
        PageShp quality_page = object_tab->get_page(L("Quality"));
        if (quality_page) {
            quality_page->set_value("overhang_optimization", overhang_optimization_check_state);
            ConfigOptionsGroupShp optgroup = quality_page->get_optgroup(L("Overhangs"));
            if (optgroup)
                optgroup->on_change_OG("overhang_optimization", overhang_optimization_check_state);
        }
    }

    const GLGizmosManager::ShortcutHelpRows captions_texts = {{_L("Left mouse button:"), _L("Add detail")},
                                                   {_L("Right mouse button:"), _L("Remove detail")},
                                                   {_L("Shift + Left mouse button:"), _L("Reset to base")},
                                                   {_L("Shift + Right mouse button:"), _L("Smoothing")},
                                                   {_L("Mouse wheel:"), _L("Increase/decrease edit area")}};
    canvas.get_gizmos_manager().render_shortcut_help(captions_texts);

    ImGui::SameLine();

    if (imgui.button(_L("Reset")))
        wxPostEvent(event_target, SimpleEvent(EVT_GLCANVAS_RESET_LAYER_HEIGHT_PROFILE));

    GLCanvas3D::LayersEditing::s_overlay_window_width = ImGui::GetWindowSize().x;
    imgui.end();
    ImGuiWrapper::pop_toolbar_style();
}

void GLCanvas3D::LayersEditing::render_overlay(const GLCanvas3D& canvas)
{
    render_variable_layer_height_dialog(canvas);
    render_active_object_annotations(canvas);
    render_profile(canvas);
}

float GLCanvas3D::LayersEditing::get_cursor_z_relative(const GLCanvas3D& canvas)
{
    const Vec2d mouse_pos = canvas.get_local_mouse_position();
    const Rect& rect      = get_bar_rect_screen(canvas);
    float       x         = (float) mouse_pos.x();
    float       y         = (float) mouse_pos.y();
    float       t         = rect.get_top();
    float       b         = rect.get_bottom();

    return (rect.get_left() <= x && x <= rect.get_right() && t <= y && y <= b) ?
               // Inside the bar.
               (b - y - 1.0f) / (b - t - 1.0f) :
               // Outside the bar.
               -1000.0f;
}

bool GLCanvas3D::LayersEditing::bar_rect_contains(const GLCanvas3D& canvas, float x, float y)
{
    const Rect& rect = get_bar_rect_screen(canvas);
    return rect.get_left() <= x && x <= rect.get_right() && rect.get_top() <= y && y <= rect.get_bottom();
}

Rect GLCanvas3D::LayersEditing::get_bar_rect_screen(const GLCanvas3D& canvas)
{
    const Size& cnv_size  = canvas.get_canvas_size();
    float       w         = (float) cnv_size.get_width();
    float       h         = (float) cnv_size.get_height();
    float       bar_width = thickness_bar_width(canvas);
    float       margin    = canvas._layer_editing_profile_right_margin();
    return {w - bar_width - margin, 0.0f, w - margin, h};
}

bool GLCanvas3D::LayersEditing::is_initialized() const { return wxGetApp().get_shader("variable_layer_height") != nullptr; }

std::string GLCanvas3D::LayersEditing::get_tooltip(const GLCanvas3D& canvas) const
{
    std::string ret;
    if (m_enabled && m_layer_height_profile.size() >= 4) {
        float z = get_cursor_z_relative(canvas);
        if (z != -1000.0f) {
            z *= m_object_max_z;

            float h = 0.0f;
            for (size_t i = m_layer_height_profile.size() - 2; i >= 2; i -= 2) {
                const float zi   = static_cast<float>(m_layer_height_profile[i]);
                const float zi_1 = static_cast<float>(m_layer_height_profile[i - 2]);
                if (zi_1 <= z && z <= zi) {
                    float dz = zi - zi_1;
                    h        = (dz != 0.0f) ?
                                   static_cast<float>(lerp(m_layer_height_profile[i - 1], m_layer_height_profile[i + 1], (z - zi_1) / dz)) :
                                   static_cast<float>(m_layer_height_profile[i + 1]);
                    break;
                }
            }
            if (h > 0.0f)
                ret = std::to_string(h);
        }
    }
    return ret;
}

void GLCanvas3D::LayersEditing::render_active_object_annotations(const GLCanvas3D& canvas)
{
    if (!m_enabled)
        return;

    const Size  cnv_size   = canvas.get_canvas_size();
    const float cnv_width  = (float) cnv_size.get_width();
    const float cnv_height = (float) cnv_size.get_height();
    if (cnv_width == 0.0f || cnv_height == 0.0f)
        return;

    const float cnv_inv_width = 1.0f / cnv_width;

    GLShaderProgram* shader = wxGetApp().get_shader("variable_layer_height");
    if (shader == nullptr)
        return;

    shader->start_using();

    shader->set_uniform("z_to_texture_row", float(m_layers_texture.cells - 1) / (float(m_layers_texture.width) * m_object_max_z));
    shader->set_uniform("z_texture_row_to_normalized", 1.0f / (float) m_layers_texture.height);
    shader->set_uniform("z_cursor", m_object_max_z * this->get_cursor_z_relative(canvas));
    shader->set_uniform("z_cursor_band_width", band_width);
    shader->set_uniform("object_max_z", m_object_max_z);
    shader->set_uniform("view_model_matrix", Transform3d::Identity());
    shader->set_uniform("projection_matrix", Transform3d::Identity());
    shader->set_uniform("view_normal_matrix", (Matrix3d) Matrix3d::Identity());

    glsafe(::glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_z_texture_id));

    // Render the color bar
    if (!m_profile.background.is_initialized() || m_profile.old_canvas_width != cnv_width || m_profile.old_canvas_height != cnv_height) {
        m_profile.background.reset();

        GLModel::Geometry init_data;
        init_data.format = {GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3T2};
        init_data.reserve_vertices(4);
        init_data.reserve_indices(6);

        float margin = canvas._layer_editing_profile_right_margin();
        // vertices
        const float l = 1.0f - 2.0f * (thickness_bar_width(canvas) + margin) * cnv_inv_width;
        const float r = 1.0f - 2.0f * margin * cnv_inv_width;
        const float t = 1.0f;
        const float b = -1.0f;
        init_data.add_vertex(Vec3f(l, b, 0.0f), Vec3f::UnitZ(), Vec2f(0.0f, 0.0f));
        init_data.add_vertex(Vec3f(r, b, 0.0f), Vec3f::UnitZ(), Vec2f(1.0f, 0.0f));
        init_data.add_vertex(Vec3f(r, t, 0.0f), Vec3f::UnitZ(), Vec2f(1.0f, 1.0f));
        init_data.add_vertex(Vec3f(l, t, 0.0f), Vec3f::UnitZ(), Vec2f(0.0f, 1.0f));

        // indices
        init_data.add_triangle(0, 1, 2);
        init_data.add_triangle(2, 3, 0);

        m_profile.background.init_from(std::move(init_data));
    }

    m_profile.background.render();

    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));

    shader->stop_using();
}

void GLCanvas3D::LayersEditing::render_profile(const GLCanvas3D& canvas)
{
    if (!m_enabled)
        return;

    // FIXME show some kind of legend.

    if (!m_slicing_parameters)
        return;

    const Size  cnv_size   = canvas.get_canvas_size();
    const float cnv_width  = (float) cnv_size.get_width();
    const float cnv_height = (float) cnv_size.get_height();
    if (cnv_width == 0.0f || cnv_height == 0.0f)
        return;

    const bool profile_geometry_changed = m_profile.old_canvas_width != cnv_width || m_profile.old_canvas_height != cnv_height;
    if (profile_geometry_changed) {
        m_profile.old_canvas_width  = cnv_width;
        m_profile.old_canvas_height = cnv_height;
    }
    // Make the vertical bar a bit wider so the layer height curve does not touch the edge of the bar region.
    const float scale_x = thickness_bar_width(canvas) / float(1.12 * m_slicing_parameters->max_layer_height);
    const float scale_y = cnv_height / m_object_max_z;

    const float cnv_inv_width  = 1.0f / cnv_width;
    const float cnv_inv_height = 1.0f / cnv_height;

    // Baseline
    if (!m_profile.baseline.is_initialized() || profile_geometry_changed || m_profile.old_layer_height_profile != m_layer_height_profile) {
        m_profile.baseline.reset();

        GLModel::Geometry init_data;
        init_data.format = {GLModel::Geometry::EPrimitiveType::Lines, GLModel::Geometry::EVertexLayout::P2};
        // init_data.color = ColorRGBA::BLACK();
        init_data.reserve_vertices(2);
        init_data.reserve_indices(2);

        // vertices
        const float axis_x = 2.0f * ((cnv_width - thickness_bar_width(canvas) - canvas._layer_editing_profile_right_margin() +
                                      float(m_slicing_parameters->layer_height) * scale_x) *
                                         cnv_inv_width -
                                     0.5f);
        init_data.add_vertex(Vec2f(axis_x, -1.0f));
        init_data.add_vertex(Vec2f(axis_x, 1.0f));

        // indices
        init_data.add_line(0, 1);

        m_profile.baseline.init_from(std::move(init_data));
        m_profile.baseline.set_color(ColorRGBA::BLACK());
    }

    if (!m_profile.profile.is_initialized() || profile_geometry_changed || m_profile.old_layer_height_profile != m_layer_height_profile) {
        m_profile.old_layer_height_profile = m_layer_height_profile;
        m_profile.profile.reset();

        GLModel::Geometry init_data;
        init_data.format = {GLModel::Geometry::EPrimitiveType::LineStrip, GLModel::Geometry::EVertexLayout::P2};
        // init_data.color = ColorRGBA::BLUE();
        init_data.reserve_vertices(m_layer_height_profile.size() / 2);
        init_data.reserve_indices(m_layer_height_profile.size() / 2);

        // vertices + indices
        for (unsigned int i = 0; i < (unsigned int) m_layer_height_profile.size(); i += 2) {
            init_data.add_vertex(Vec2f(2.0f * ((cnv_width - thickness_bar_width(canvas) - canvas._layer_editing_profile_right_margin() +
                                                float(m_layer_height_profile[i + 1]) * scale_x) *
                                                   cnv_inv_width -
                                               0.5f),
                                       2.0f * (float(m_layer_height_profile[i]) * scale_y * cnv_inv_height - 0.5)));
            init_data.add_index(i / 2);
        }

        m_profile.profile.init_from(std::move(init_data));
        m_profile.profile.set_color(ColorRGBA::BLUE());
    }

    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader != nullptr) {
        shader->start_using();
        shader->set_uniform("view_model_matrix", Transform3d::Identity());
        shader->set_uniform("projection_matrix", Transform3d::Identity());
        m_profile.baseline.render();
        m_profile.profile.render();
        shader->stop_using();
    }
}

void GLCanvas3D::LayersEditing::render_volumes(const GLCanvas3D& canvas, const GLVolumeCollection& volumes)
{
    assert(this->is_allowed());
    assert(this->last_object_id != -1);

    GLShaderProgram* current_shader = wxGetApp().get_current_shader();
    ScopeGuard       guard([current_shader]() {
        if (current_shader != nullptr)
            current_shader->start_using();
    });
    if (current_shader != nullptr)
        current_shader->stop_using();

    GLShaderProgram* shader = wxGetApp().get_shader("variable_layer_height");
    if (shader == nullptr)
        return;

    shader->start_using();

    generate_layer_height_texture();

    // Uniforms were resolved, go ahead using the layer editing shader.
    shader->set_uniform("z_to_texture_row", float(m_layers_texture.cells - 1) / (float(m_layers_texture.width) * float(m_object_max_z)));
    shader->set_uniform("z_texture_row_to_normalized", 1.0f / float(m_layers_texture.height));
    shader->set_uniform("z_cursor", float(m_object_max_z) * float(this->get_cursor_z_relative(canvas)));
    shader->set_uniform("z_cursor_band_width", float(this->band_width));

    const Camera& camera = wxGetApp().plater()->get_camera();
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());

    // Initialize the layer height texture mapping.
    const GLsizei w      = (GLsizei) m_layers_texture.width;
    const GLsizei h      = (GLsizei) m_layers_texture.height;
    const GLsizei half_w = w / 2;
    const GLsizei half_h = h / 2;
    glsafe(::glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_z_texture_id));
    glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0));
    glsafe(::glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, half_w, half_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0));
    glsafe(::glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, m_layers_texture.data.data()));
    glsafe(::glTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, half_w, half_h, GL_RGBA, GL_UNSIGNED_BYTE,
                             m_layers_texture.data.data() + m_layers_texture.width * m_layers_texture.height * 4));
    for (GLVolume* glvolume : volumes.volumes) {
        // Render the object using the layer editing shader and texture.
        if (!glvolume->is_active || glvolume->composite_id.object_id != this->last_object_id || glvolume->is_modifier)
            continue;

        shader->set_uniform("volume_world_matrix", glvolume->world_matrix());
        shader->set_uniform("object_max_z", 0.0f);
        const Transform3d& view_matrix  = camera.get_view_matrix();
        const Transform3d  model_matrix = glvolume->world_matrix();
        shader->set_uniform("view_model_matrix", view_matrix * model_matrix);
        const Matrix3d view_normal_matrix = view_matrix.matrix().block(0, 0, 3, 3) *
                                            model_matrix.matrix().block(0, 0, 3, 3).inverse().transpose();
        shader->set_uniform("view_normal_matrix", view_normal_matrix);

        glvolume->render();
    }
    // Revert back to the previous shader.
    glBindTexture(GL_TEXTURE_2D, 0);
}

void GLCanvas3D::LayersEditing::adjust_layer_height_profile()
{
    this->update_slicing_parameters();
    PrintObject::update_layer_height_profile(*m_model_object, *m_slicing_parameters, m_layer_height_profile);
    Slic3r::adjust_layer_height_profile(*m_slicing_parameters, m_layer_height_profile, this->last_z, this->strength, this->band_width,
                                        this->last_action);
    m_layers_texture.valid = false;
}

void GLCanvas3D::LayersEditing::reset_layer_height_profile(GLCanvas3D& canvas)
{
    const_cast<ModelObject*>(m_model_object)->layer_height_profile.clear();
    m_layer_height_profile.clear();
    m_layers_texture.valid = false;
    canvas.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    wxGetApp().obj_list()->update_info_items(last_object_id);
}

void GLCanvas3D::LayersEditing::adaptive_layer_height_profile(GLCanvas3D& canvas, float quality_factor)
{
    this->update_slicing_parameters();
    m_layer_height_profile = layer_height_profile_adaptive(*m_slicing_parameters, *m_model_object, quality_factor);
    // m_layer_height_profile =layer_height_overhang(*m_slicing_parameters,*m_model_object,0.2f);
    const_cast<ModelObject*>(m_model_object)->layer_height_profile.set(m_layer_height_profile);
    m_layers_texture.valid = false;
    canvas.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    wxGetApp().obj_list()->update_info_items(last_object_id);
}

void GLCanvas3D::LayersEditing::smooth_layer_height_profile(GLCanvas3D& canvas, const HeightProfileSmoothingParams& smoothing_params)
{
    this->update_slicing_parameters();
    PrintObject::update_layer_height_profile(*m_model_object, *m_slicing_parameters, m_layer_height_profile);
    m_layer_height_profile = smooth_height_profile(m_layer_height_profile, *m_slicing_parameters, smoothing_params);
    const_cast<ModelObject*>(m_model_object)->layer_height_profile.set(m_layer_height_profile);
    m_layers_texture.valid = false;
    canvas.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    wxGetApp().obj_list()->update_info_items(last_object_id);
}

void GLCanvas3D::LayersEditing::generate_layer_height_texture()
{
    this->update_slicing_parameters();
    // Always try to update the layer height profile.
    bool update = !m_layers_texture.valid;
    if (PrintObject::update_layer_height_profile(*m_model_object, *m_slicing_parameters, m_layer_height_profile)) {
        // Initialized to the default value.
        update = true;
    }
    // Update if the layer height profile was changed, or when the texture is not valid.
    if (!update && !m_layers_texture.data.empty() && m_layers_texture.cells > 0)
        // Texture is valid, don't update.
        return;

    if (m_layers_texture.data.empty()) {
        m_layers_texture.width  = 1024;
        m_layers_texture.height = 1024;
        m_layers_texture.levels = 2;
        m_layers_texture.data.assign(m_layers_texture.width * m_layers_texture.height * 5, 0);
    }

    bool level_of_detail_2nd_level = true;
    m_layers_texture.cells         = Slic3r::generate_layer_height_texture(*m_slicing_parameters,
                                                                           Slic3r::generate_object_layers(*m_slicing_parameters,
                                                                                                          m_layer_height_profile, false),
                                                                           m_layers_texture.data.data(), m_layers_texture.height,
                                                                           m_layers_texture.width, level_of_detail_2nd_level);
    m_layers_texture.valid         = true;
}

void GLCanvas3D::LayersEditing::accept_changes(GLCanvas3D& canvas)
{
    if (last_object_id >= 0) {
        wxGetApp().plater()->take_snapshot("Variable layer height - Manual edit");
        const_cast<ModelObject*>(m_model_object)->layer_height_profile.set(m_layer_height_profile);
        canvas.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
        wxGetApp().obj_list()->update_info_items(last_object_id);
    }
}

void GLCanvas3D::LayersEditing::update_slicing_parameters()
{
    if (m_slicing_parameters == nullptr) {
        m_slicing_parameters = new SlicingParameters();
    }
    *m_slicing_parameters = PrintObject::slicing_parameters(*m_config, *m_model_object, m_object_max_z, m_shrinkage_compensation);
}

float GLCanvas3D::LayersEditing::thickness_bar_width(const GLCanvas3D& canvas)
{
    return
#if ENABLE_RETINA_GL
        canvas.get_canvas_size().get_scale_factor()
#else
        canvas.get_wxglcanvas()->GetContentScaleFactor()
#endif
        * THICKNESS_BAR_WIDTH;
}

const Point GLCanvas3D::Mouse::Drag::Invalid_2D_Point(INT_MAX, INT_MAX);
const Vec3d GLCanvas3D::Mouse::Drag::Invalid_3D_Point(DBL_MAX, DBL_MAX, DBL_MAX);
const int   GLCanvas3D::Mouse::Drag::MoveThresholdPx = 5;

GLCanvas3D::Mouse::Drag::Drag()
    : start_position_2D(Invalid_2D_Point)
    , start_position_3D(Invalid_3D_Point)
    , move_volume_idx(-1)
    , move_requires_threshold(false)
    , move_start_threshold_position_2D(Invalid_2D_Point)
{}

GLCanvas3D::Mouse::Mouse()
    : dragging(false), position(DBL_MAX, DBL_MAX), scene_position(DBL_MAX, DBL_MAX, DBL_MAX), ignore_left_up(false), ignore_right_up(false)
{}

void GLCanvas3D::Labels::render(const std::vector<const ModelInstance*>& sorted_instances) const
{
    if (!m_enabled || !is_shown() || m_canvas.get_gizmos_manager().is_running())
        return;

    const Camera& camera = wxGetApp().plater()->get_camera();
    const Model*  model  = m_canvas.get_model();
    if (model == nullptr)
        return;

    Transform3d               world_to_eye    = camera.get_view_matrix();
    Transform3d               world_to_screen = camera.get_projection_matrix() * world_to_eye;
    const std::array<int, 4>& viewport        = camera.get_viewport();

    struct Owner
    {
        int           obj_idx;
        int           inst_idx;
        size_t        model_instance_id;
        BoundingBoxf3 world_box;
        double        eye_center_z;
        std::string   title;
        std::string   label;
        std::string   print_order;
        bool          selected;
    };

    // collect owners world bounding boxes and data from volumes
    std::vector<Owner>        owners;
    const GLVolumeCollection& volumes   = m_canvas.get_volumes();
    PartPlate*                cur_plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
    for (const GLVolume* volume : volumes.volumes) {
        int obj_idx = volume->object_idx();
        if (0 <= obj_idx && obj_idx < (int) model->objects.size()) {
            int inst_idx = volume->instance_idx();
            // only show current plate's label
            if (!cur_plate->contain_instance(obj_idx, inst_idx))
                continue;
            std::vector<Owner>::iterator it = std::find_if(owners.begin(), owners.end(), [obj_idx, inst_idx](const Owner& owner) {
                return (owner.obj_idx == obj_idx) && (owner.inst_idx == inst_idx);
            });
            if (it != owners.end()) {
                it->world_box.merge(volume->transformed_bounding_box());
                it->selected &= volume->selected;
            } else {
                const ModelObject* model_object = model->objects[obj_idx];
                Owner              owner;
                owner.obj_idx           = obj_idx;
                owner.inst_idx          = inst_idx;
                owner.model_instance_id = model_object->instances[inst_idx]->id().id;
                owner.world_box         = volume->transformed_bounding_box();
                owner.title             = "object" + std::to_string(obj_idx) + "_inst##" + std::to_string(inst_idx);
                owner.label             = model_object->name;
                if (model_object->instances.size() > 1)
                    owner.label += " (" + std::to_string(inst_idx + 1) + ")";
                owner.selected = volume->selected;
                owners.emplace_back(owner);
            }
        }
    }

    // updates print order strings
    if (sorted_instances.size() > 0) {
        for (size_t i = 0; i < sorted_instances.size(); ++i) {
            size_t                       id = sorted_instances[i]->id().id;
            std::vector<Owner>::iterator it = std::find_if(owners.begin(), owners.end(),
                                                           [id](const Owner& owner) { return owner.model_instance_id == id; });
            if (it != owners.end())
                // it->print_order = std::string((_(L("Sequence"))).ToUTF8()) + "#: " + std::to_string(i + 1);
                it->print_order = std::string((_(L("Sequence"))).ToUTF8()) + "#: " + std::to_string(sorted_instances[i]->arrange_order);
        }
    }

    // calculate eye bounding boxes center zs
    for (Owner& owner : owners) {
        owner.eye_center_z = (world_to_eye * owner.world_box.center())(2);
    }

    // sort owners by center eye zs and selection
    std::sort(owners.begin(), owners.end(), [](const Owner& owner1, const Owner& owner2) {
        if (!owner1.selected && owner2.selected)
            return true;
        else if (owner1.selected && !owner2.selected)
            return false;
        else
            return (owner1.eye_center_z < owner2.eye_center_z);
    });

    ImGuiWrapper& imgui = *wxGetApp().imgui();

    // render info windows
    for (const Owner& owner : owners) {
        Vec3d screen_box_center = world_to_screen * owner.world_box.center();
        float x                 = 0.0f;
        float y                 = 0.0f;
        if (camera.get_type() == Camera::EType::Perspective) {
            x = (0.5f + 0.001f * 0.5f * (float) screen_box_center(0)) * viewport[2];
            y = (0.5f - 0.001f * 0.5f * (float) screen_box_center(1)) * viewport[3];
        } else {
            x = (0.5f + 0.5f * (float) screen_box_center(0)) * viewport[2];
            y = (0.5f - 0.5f * (float) screen_box_center(1)) * viewport[3];
        }

        if (x < 0.0f || viewport[2] < x || y < 0.0f || viewport[3] < y)
            continue;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, owner.selected ? 3.0f : 1.5f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_Border, owner.selected ? ImVec4(0.757f, 0.404f, 0.216f, 1.0f) : ImVec4(0.75f, 0.75f, 0.75f, 1.0f));
        imgui.set_next_window_pos(x, y, ImGuiCond_Always, 0.5f, 0.5f);
        imgui.begin(owner.title, ImGuiWindowFlags_NoMouseInputs | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration |
                                     ImGuiWindowFlags_NoMove);
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        float win_w = ImGui::GetWindowWidth();
        ImGui::AlignTextToFramePadding();
        imgui.text(owner.label);

        if (!owner.print_order.empty()) {
            ImGui::Separator();
            float po_len = imgui.calc_text_size(owner.print_order).x;
            ImGui::SetCursorPosX(0.5f * (win_w - po_len));
            ImGui::AlignTextToFramePadding();
            imgui.text(owner.print_order);
        }

        // force re-render while the windows gets to its final size (it takes several frames)
        if (ImGui::GetWindowContentRegionWidth() + 2.0f * ImGui::GetStyle().WindowPadding.x !=
            ImGui::CalcWindowNextAutoFitSize(ImGui::GetCurrentWindow()).x)
            imgui.set_requires_extra_frame();

        imgui.end();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
    }
}

void GLCanvas3D::Tooltip::set_text(const std::string& text)
{
    // If the mouse is inside an ImGUI dialog, then the tooltip is suppressed.
    m_text = m_in_imgui ? std::string() : text;
}

void GLCanvas3D::Tooltip::render(const Vec2d& mouse_position, GLCanvas3D& canvas)
{
    static ImVec2 size(0.0f, 0.0f);

    auto validate_position = [](const Vec2d& position, const GLCanvas3D& canvas, const ImVec2& wnd_size) {
        const Size  cnv_size = canvas.get_canvas_size();
        const float x        = std::clamp((float) position.x(), 0.0f, (float) cnv_size.get_width() - wnd_size.x);
        const float y        = std::clamp((float) position.y() + 16.0f, 0.0f, (float) cnv_size.get_height() - wnd_size.y);
        return Vec2f(x, y);
    };

    if (m_text.empty()) {
        m_start_time = std::chrono::steady_clock::now();
        return;
    }

    // draw the tooltip as hidden until the delay is expired
    // use a value of alpha slightly different from 0.0f because newer imgui does not calculate properly the window size if alpha == 0.0f
    const float alpha = (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_start_time).count() <
                         500) ?
                            0.01f :
                            1.0f;

    const Vec2f position = validate_position(mouse_position, canvas, size);

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    imgui.set_next_window_pos(position.x(), position.y(), ImGuiCond_Always, 0.0f, 0.0f);

    imgui.begin(wxString("canvas_tooltip"), ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMouseInputs | ImGuiWindowFlags_NoMove |
                                                ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    ImGui::TextUnformatted(m_text.c_str());

    // force re-render while the windows gets to its final size (it may take several frames) or while hidden
#if ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT
    if (alpha < 1.0f || ImGui::GetWindowContentRegionWidth() + 2.0f * ImGui::GetStyle().WindowPadding.x !=
                            ImGui::CalcWindowNextAutoFitSize(ImGui::GetCurrentWindow()).x)
        imgui.set_requires_extra_frame();
#else
    if (alpha < 1.0f || ImGui::GetWindowContentRegionWidth() + 2.0f * ImGui::GetStyle().WindowPadding.x !=
                            ImGui::CalcWindowNextAutoFitSize(ImGui::GetCurrentWindow()).x)
        canvas.request_extra_frame();
#endif // ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT

    size = ImGui::GetWindowSize();

    imgui.end();
    ImGui::PopStyleVar(2);
}

// BBS: add height limit logic
void GLCanvas3D::SequentialPrintClearance::set_polygons(const Polygons&                               polygons,
                                                        const std::vector<std::pair<Polygon, float>>& height_polygons)
{
    // BBS: add height limit logic
    m_height_limit.reset();
    m_perimeter.reset();
    m_fill.reset();
    if (!polygons.empty()) {
        if (m_render_fill) {
            GLModel::Geometry fill_data;
            fill_data.format = {GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3};
            // fill_data.color  = { 0.8f, 0.8f, 1.0f, 0.5f };

            // vertices + indices
            const ExPolygons polygons_union   = union_ex(polygons);
            unsigned int     vertices_counter = 0;
            for (const ExPolygon& poly : polygons_union) {
                const std::vector<Vec3d> triangulation = triangulate_expolygon_3d(poly);
                fill_data.reserve_vertices(fill_data.vertices_count() + triangulation.size());
                fill_data.reserve_indices(fill_data.indices_count() + triangulation.size());
                for (const Vec3d& v : triangulation) {
                    fill_data.add_vertex(
                        (Vec3f) (v.cast<float>() + 0.0125f * Vec3f::UnitZ())); // add a small positive z to avoid z-fighting
                    ++vertices_counter;
                    if (vertices_counter % 3 == 0)
                        fill_data.add_triangle(vertices_counter - 3, vertices_counter - 2, vertices_counter - 1);
                }
            }

            m_fill.init_from(std::move(fill_data));
            m_fill.set_color({0.8f, 0.8f, 1.0f, 0.5f});
        }

        m_perimeter.init_from(polygons, 0.025f); // add a small positive z to avoid z-fighting
    }

    // BBS: add the height limit compute logic
    if (!height_polygons.empty()) {
        GLModel::Geometry height_fill_data;
        height_fill_data.format = {GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3};
        // height_fill_data.color  = {0.8f, 0.8f, 1.0f, 0.5f};

        // vertices + indices
        unsigned int vertices_counter = 0;
        for (const auto& poly : height_polygons) {
            ExPolygon                ex_poly(poly.first);
            const std::vector<Vec3d> height_triangulation = triangulate_expolygon_3d(ex_poly);
            for (const Vec3d& v : height_triangulation) {
                Vec3f point{(float) v.x(), (float) v.y(), poly.second};
                height_fill_data.add_vertex(point);
                ++vertices_counter;
                if (vertices_counter % 3 == 0)
                    height_fill_data.add_triangle(vertices_counter - 3, vertices_counter - 2, vertices_counter - 1);
            }
        }

        m_height_limit.init_from(std::move(height_fill_data));
        m_height_limit.set_color({0.8f, 0.8f, 1.0f, 0.5f});
    }
}

void GLCanvas3D::SequentialPrintClearance::render()
{
    const ColorRGBA FILL_COLOR    = {0.7f, 0.7f, 1.0f, 0.5f};
    const ColorRGBA NO_FILL_COLOR = {0.75f, 0.75f, 0.75f, 0.75f};

    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader == nullptr)
        return;

    shader->start_using();

    const Camera& camera = wxGetApp().plater()->get_camera();
    shader->set_uniform("view_model_matrix", camera.get_view_matrix());
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());

    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDisable(GL_CULL_FACE));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));

    m_perimeter.set_color(m_render_fill ? FILL_COLOR : NO_FILL_COLOR);
    m_perimeter.render();
    m_fill.render();
    // BBS: add height limit
    m_height_limit.set_color(m_render_fill ? FILL_COLOR : NO_FILL_COLOR);
    m_height_limit.render();

    glsafe(::glDisable(GL_BLEND));
    glsafe(::glEnable(GL_CULL_FACE));
    glsafe(::glDisable(GL_DEPTH_TEST));

    shader->stop_using();
}

wxDEFINE_EVENT(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_OBJECT_SELECT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_PLATE_NAME_CHANGE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_PLATE_SELECT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_RIGHT_CLICK, RBtnEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_PLATE_RIGHT_CLICK, RBtnPlateEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_REMOVE_OBJECT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_ARRANGE, SimpleEvent);
// BBS: add arrange and orient event
wxDEFINE_EVENT(EVT_GLCANVAS_ARRANGE_PARTPLATE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_ORIENT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_ORIENT_PARTPLATE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_SELECT_CURR_PLATE_ALL, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_SELECT_ALL, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_QUESTION_MARK, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_INCREASE_INSTANCES, Event<int>);
wxDEFINE_EVENT(EVT_GLCANVAS_INSTANCE_MOVED, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_INSTANCE_ROTATED, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_INSTANCE_SCALED, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_FORCE_UPDATE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_ENABLE_ACTION_BUTTONS, Event<bool>);
wxDEFINE_EVENT(EVT_GLCANVAS_UPDATE_GEOMETRY, Vec3dsEvent<2>);
wxDEFINE_EVENT(EVT_GLCANVAS_MOUSE_DRAGGING_STARTED, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_MOUSE_DRAGGING_FINISHED, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_UPDATE_BED_SHAPE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_TAB, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_RESETGIZMOS, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_MOVE_SLIDERS, wxKeyEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_EDIT_COLOR_CHANGE, wxKeyEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_JUMP_TO, wxKeyEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_UNDO, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_REDO, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_SWITCH_TO_OBJECT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_SWITCH_TO_GLOBAL, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_COLLAPSE_SIDEBAR, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_RELOAD_FROM_DISK, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_RENDER_TIMER, wxTimerEvent /*RenderTimerEvent*/);
wxDEFINE_EVENT(EVT_GLCANVAS_TOOLBAR_HIGHLIGHTER_TIMER, wxTimerEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_GIZMO_HIGHLIGHTER_TIMER, wxTimerEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_UPDATE, SimpleEvent);
wxDEFINE_EVENT(EVT_CUSTOMEVT_TICKSCHANGED, wxCommandEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_RESET_LAYER_HEIGHT_PROFILE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_ADAPTIVE_LAYER_HEIGHT_PROFILE, Event<float>);
wxDEFINE_EVENT(EVT_GLCANVAS_SMOOTH_LAYER_HEIGHT_PROFILE, HeightProfileSmoothEvent);

wxDEFINE_EVENT(EVT_MOUSE_SCHEME_CHANGED, wxCommandEvent);
const double GLCanvas3D::DefaultCameraZoomToBoxMarginFactor   = 1.25;
const double GLCanvas3D::DefaultCameraZoomToBedMarginFactor   = 2.00;
const double GLCanvas3D::DefaultCameraZoomToPlateMarginFactor = 1.25;

void GLCanvas3D::load_arrange_settings()
{
    std::string dist_fff_str = wxGetApp().app_config->get("arrange", "min_object_distance_fff");

    std::string dist_fff_seq_print_str = wxGetApp().app_config->get("arrange", "min_object_distance_seq_print_fff");

    std::string dist_sla_str = wxGetApp().app_config->get("arrange", "min_object_distance_sla");

    std::string en_rot_fff_str = wxGetApp().app_config->get("arrange", "enable_rotation_fff");

    std::string en_rot_fff_seqp_str = wxGetApp().app_config->get("arrange", "enable_rotation_seq_print");

    std::string en_rot_sla_str = wxGetApp().app_config->get("arrange", "enable_rotation_sla");

    std::string en_allow_multiple_materials_str = wxGetApp().app_config->get("arrange", "allow_multi_materials_on_same_plate");

    std::string en_avoid_region_str = wxGetApp().app_config->get("arrange", "avoid_extrusion_cali_region");

    if (!dist_fff_str.empty())
        m_arrange_settings_fff.distance = std::stof(dist_fff_str);

    if (!dist_fff_seq_print_str.empty())
        m_arrange_settings_fff_seq_print.distance = std::stof(dist_fff_seq_print_str);

    if (!dist_sla_str.empty())
        m_arrange_settings_sla.distance = std::stof(dist_sla_str);

    if (!en_rot_fff_str.empty())
        m_arrange_settings_fff.enable_rotation = (en_rot_fff_str == "1" || en_rot_fff_str == "true");

    if (!en_allow_multiple_materials_str.empty())
        m_arrange_settings_fff.allow_multi_materials_on_same_plate = (en_allow_multiple_materials_str == "1" ||
                                                                      en_allow_multiple_materials_str == "true");

    if (!en_rot_fff_seqp_str.empty())
        m_arrange_settings_fff_seq_print.enable_rotation = (en_rot_fff_seqp_str == "1" || en_rot_fff_seqp_str == "true");

    if (!en_avoid_region_str.empty())
        m_arrange_settings_fff.avoid_extrusion_cali_region = (en_avoid_region_str == "1" || en_avoid_region_str == "true");

    if (!en_rot_sla_str.empty())
        m_arrange_settings_sla.enable_rotation = (en_rot_sla_str == "1" || en_rot_sla_str == "true");

    // BBS: add specific arrange settings
    m_arrange_settings_fff_seq_print.is_seq_print = true;
}

GLCanvas3D::ArrangeSettings& GLCanvas3D::get_arrange_settings()
{
    PrinterTechnology ptech = current_printer_technology();

    auto* ptr = &m_arrange_settings_fff;

    if (ptech == ptSLA) {
        ptr = &m_arrange_settings_sla;
    } else if (ptech == ptFFF) {
        if (wxGetApp().global_print_sequence() == PrintSequence::ByObject)
            ptr = &m_arrange_settings_fff_seq_print;
        else
            ptr = &m_arrange_settings_fff;
    }

    return *ptr;
}

int GLCanvas3D::GetHoverId()
{
    if (m_hover_plate_idxs.size() == 0) {
        return -1;
    }
    return m_hover_plate_idxs.front();
}

PrinterTechnology GLCanvas3D::current_printer_technology() const { return m_process->current_printer_technology(); }

static BackgroundTexture::Metadata toolbar_background_metadata(bool is_dark)
{
    BackgroundTexture::Metadata data;
    // GLToolbar::init() in this branch loads its background exclusively through
    // GLTexture::load_from_png_file(). Keep the same PNG backgrounds used by
    // BambuStudio; passing an SVG here makes init() fail and disables the whole
    // toolbar.
    data.filename = is_dark ? "toolbar_background_dark.png" : "toolbar_background.png";
    data.left   = 16;
    data.top    = 16;
    data.right  = 16;
    data.bottom = 16;

    // This branch still uses the legacy sprite-atlas renderer. Its state border
    // is part of each generated icon tile, including Disabled/HoverDisabled.
    // Without these borders an empty selection makes Move/Rotate switch to a
    // low-contrast disabled tile that appears blank over the toolbar background.
    data.icon_borders.push_back(is_dark ? "toolbar_border_disable_dark.svg" : "toolbar_border_disable.svg");
    data.icon_borders.push_back("toolbar_border_hover.svg");
    data.icon_borders.push_back("toolbar_border_press.svg");
    data.icon_borders.push_back(is_dark ? "toolbar_border_normal_dark.svg" : "toolbar_border_normal.svg");
    return data;
}

GLCanvas3D::GLCanvas3D(wxGLCanvas* canvas, Bed3D& bed)
    : m_canvas(canvas)
    , m_context(nullptr)
    , m_bed(bed)
#if ENABLE_RETINA_GL
    , m_retina_helper(nullptr)
#endif
    , m_in_render(false)
    , m_main_toolbar(GLToolbar::Normal, "Main")
    , m_separator_toolbar(GLToolbar::Normal, "Separator")
    , m_assemble_view_toolbar(GLToolbar::Normal, "Assembly_View")
    , m_return_toolbar()
    , m_canvas_type(ECanvasType::CanvasView3D)
    , m_gizmos(*this)
    , m_use_clipping_planes(false)
    , m_sidebar_field("")
    , m_extra_frame_requested(false)
    , m_config(nullptr)
    , m_process(nullptr)
    , m_model(nullptr)
    , m_dirty(true)
    , m_initialized(false)
    , m_apply_zoom_to_volumes_filter(false)
    , m_picking_enabled(false)
    , m_moving_enabled(false)
    , m_dynamic_background_enabled(false)
    , m_multisample_allowed(false)
    , m_moving(false)
    , m_tab_down(false)
    , m_camera_movement(false)
    , m_cursor_type(Standard)
    , m_color_by("volume")
    , m_reload_delayed(false)
    , m_render_sla_auxiliaries(true)
    , m_labels(*this)
    , m_slope(m_volumes)
    , m_easymode_main_toolbar(GLToolbar::Normal, "easymode_Main")
    , m_object_manipulate_toolbar(GLToolbar::Normal, "object_manipulate")
{
    if (m_canvas != nullptr) {
        m_timer.SetOwner(m_canvas);
        m_render_timer.SetOwner(m_canvas);
#if ENABLE_RETINA_GL
        m_retina_helper.reset(new RetinaHelper(canvas));
#endif // ENABLE_RETINA_GL
    }
    m_timer_set_color.Bind(wxEVT_TIMER, &GLCanvas3D::on_set_color_timer, this);
    load_arrange_settings();

    m_selection.set_volumes(&m_volumes.volumes);

    const wxString alt                               = GUI::shortkey_alt_prefix();
    m_assembly_view_desc["object_selection_caption"] = _L("Left mouse button");
    m_assembly_view_desc["object_selection"]         = _L("object selection");
    m_assembly_view_desc["part_selection_caption"]   = alt + _L("Left mouse button");
    m_assembly_view_desc["part_selection"]           = _L("part selection");
    // The existing color shortcut handler accepts 1-9 and the two-key 10-16 range.
    m_assembly_view_desc["number_key_caption"] = wxString::FromUTF8("1~16 ") + _L("number keys");
    m_assembly_view_desc["number_key"]         = _L("number keys can quickly change the color of objects");

    m_render_pipeline_stage_stack.push(ERenderPipelineStage::Normal);

    m_canvas->Bind(EVT_MOUSE_SCHEME_CHANGED, &GLCanvas3D::OnMouseSchemeChanged, this);
}

namespace {
// ImGui owns input inside the canvas. While a modal is open, prevent the
// surrounding wx controls and frame shortcuts from operating on the model.
// A native dialog opened on top still receives its own input.
class CanvasModalFilter final : public wxEventFilter
{
public:
    void update(GLCanvas3D& owner)
    {
        const auto* modal = ImGui::GetTopMostPopupModal();
        auto* canvas = owner.get_wxglcanvas();
        if (!modal || !modal->Active || !canvas->IsShownOnScreen()) {
            release(owner);
            return;
        }
        if (m_owner == &owner)
            return;
        if (!m_owner)
            wxEvtHandler::AddFilter(this);
        m_owner = &owner;
        m_canvas = canvas;
        if (canvas->IsEnabled())
            canvas->SetFocus();
    }

    void release(const GLCanvas3D& owner)
    {
        if (m_owner == &owner) {
            wxEvtHandler::RemoveFilter(this);
            m_canvas = nullptr;
            m_owner = nullptr;
        }
    }

    int FilterEvent(wxEvent& event) override
    {
        const auto type = event.GetEventType();
        auto* mouse = dynamic_cast<wxMouseEvent*>(&event);
        const bool key = type == wxEVT_KEY_DOWN || type == wxEVT_KEY_UP || type == wxEVT_CHAR || type == wxEVT_CHAR_HOOK;
        if (!mouse && !key && type != wxEVT_CONTEXT_MENU && type != wxEVT_MENU && type != wxEVT_BUTTON)
            return Event_Skip;
        auto* source = dynamic_cast<wxWindow*>(event.GetEventObject());
        auto* canvas = m_canvas.get();
        if (!source || !canvas || !canvas->IsShownOnScreen() || !canvas->IsEnabled() ||
            wxGetTopLevelParent(source) != wxGetTopLevelParent(canvas))
            return Event_Skip;
        if (source == canvas && (mouse || key)) {
            if (type != wxEVT_CHAR_HOOK)
                return Event_Skip;
            // Pass the keystroke to ImGui without invoking frame shortcuts.
            static_cast<wxKeyEvent&>(event).DoAllowNextEvent();
        }
        if (mouse && (mouse->ButtonDown() || mouse->ButtonDClick())) {
            ImGui::RequestToolPopupAttention();
            m_owner->schedule_extra_frame(0);
        }
        return Event_Processed;
    }

private:
    GLCanvas3D* m_owner = nullptr;
    wxWeakRef<wxWindow> m_canvas;
};

CanvasModalFilter canvas_modal_filter;

// wx has one mouse capture for the whole UI. The sidebar sash can capture
// the very same wxGLCanvas, so HasCapture() alone cannot identify a scene drag.
struct CanvasDragCapture
{
    wxWeakRef<wxWindow> window;
    int button = wxMOUSE_BTN_NONE;
    wxPoint last_position;
    bool imgui = false;

    bool owns(const wxWindow* canvas) const { return canvas && window.get() == canvas; }

    void begin(wxWindow* canvas, const wxMouseEvent& event, bool for_imgui = false)
    {
        if (!event.ButtonDown() || wxWindow::GetCapture() || !canvas->IsShownOnScreen() || !canvas->IsEnabled())
            return;
        canvas->CaptureMouse();
        if (canvas->HasCapture()) {
            window = canvas;
            button = event.GetButton();
            last_position = event.GetPosition();
            imgui = for_imgui;
        }
    }

    wxMouseEvent release_event() const
    {
        wxMouseEvent up(button == wxMOUSE_BTN_LEFT ? wxEVT_LEFT_UP :
                        button == wxMOUSE_BTN_RIGHT ? wxEVT_RIGHT_UP : wxEVT_MIDDLE_UP);
        up.SetEventObject(window.get());
        up.SetPosition(last_position);
        return up;
    }

    void release(wxWindow* canvas)
    {
        if (!owns(canvas))
            return;
        window = nullptr;
        if (canvas->HasCapture())
            canvas->ReleaseMouse();
    }
};

CanvasDragCapture canvas_drag;
} // namespace

GLCanvas3D::~GLCanvas3D()
{
    canvas_drag.release(m_canvas);
    canvas_modal_filter.release(*this);
    // 相关的资源的重置在对象被析构后已经没有意义了，故注释
    // reset_volumes();

    m_sel_plate_toolbar.del_all_item();
    m_sel_plate_toolbar.del_stats_item();
    m_assembly_view_thumbnail.del_all_item();

    release_shared_gl_resources();
}

void GLCanvas3D::release_shared_gl_resources()
{
    if (_set_current()) {
        IMTexture::release_texture(m_ai_chat_logo_tex);
        s_full_screen_mesh.reset();
    }
}

void GLCanvas3D::post_event(wxEvent&& event)
{
    event.SetEventObject(m_canvas);
    wxPostEvent(m_canvas, event);
}

bool GLCanvas3D::init()
{
    try {
        m_mouse_scheme = wxAtoi(wxGetApp().app_config->get("mouse_scheme"));
    } catch (...) {
        m_mouse_scheme = 0;
    }

    if (m_initialized)
        return true;

    if (m_canvas == nullptr || m_context == nullptr)
        return false;

    // init dark mode status
    on_change_color_mode(wxGetApp().app_config->get("dark_color_mode") == "1", false);

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " enter";
    glsafe(::glClearColor(1.0f, 1.0f, 1.0f, 1.0f));
    glsafe(::glClearDepth(1.0f));

    glsafe(::glDepthFunc(GL_LESS));

    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glEnable(GL_CULL_FACE));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));

    if (m_multisample_allowed)
        glsafe(::glEnable(GL_MULTISAMPLE));

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": before m_layers_editing init";
    if (m_main_toolbar.is_enabled())
        m_layers_editing.init();

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": before gizmo init";
    if (m_gizmos.is_enabled() && !m_gizmos.init())
        std::cout << "Unable to initialize gizmos: please, check that all the required textures are available" << std::endl;

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": before _init_toolbars";
    if (!_init_toolbars())
        return false;

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": finish _init_toolbars";
    if (m_selection.is_enabled() && !m_selection.init())
        return false;

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": finish m_selection";

#if ENABLE_IMGUI_STYLE_EDITOR
    // BBS load render color for style editor
    GLVolume::load_render_colors();
    PartPlate::load_render_colors();
    GLGizmoBase::load_render_colors();
    GLCanvas3D::load_render_colors();
    Bed3D::load_render_colors();
#endif
    // if (!wxGetApp().is_gl_version_greater_or_equal_to(3, 0))
    //     wxGetApp().plater()->enable_wireframe(false);
    m_initialized = true;

    // After a fresh canvas initialization the bed picking raycasters are empty.
    // Re-register them immediately so the plate action buttons work without additional refreshes.
    if (m_canvas_type == ECanvasType::CanvasView3D) {
        wxGetApp().plater()->get_partplate_list().register_raycasters_for_picking(*this);
    }

    return true;
}

void GLCanvas3D::on_change_color_mode(bool is_dark, bool reinit)
{
    m_is_dark = is_dark;
    // Bed color
    m_bed.on_change_color_mode(is_dark);
    // GcodeViewer color
    m_gcode_viewer.on_change_color_mode(is_dark);
    // ImGui Style
    wxGetApp().imgui()->on_change_color_mode(is_dark);
    // Notification
    wxGetApp().plater()->get_notification_manager()->on_change_color_mode(is_dark);
    // DailyTips Window
    wxGetApp().plater()->get_dailytips()->on_change_color_mode(is_dark);
    // Preview Slider
    IMSlider* m_layers_slider = get_gcode_viewer().get_layers_slider();
    IMSlider* m_moves_slider  = get_gcode_viewer().get_moves_slider();
    if (m_layers_slider != nullptr)
        m_layers_slider->on_change_color_mode(is_dark);
    if (m_moves_slider != nullptr)
        m_moves_slider->on_change_color_mode(is_dark);
    // Partplate
    wxGetApp().plater()->get_partplate_list().on_change_color_mode(is_dark);

    // ParamsPanel
    wxGetApp().params_panel()->on_change_color_mode(is_dark);

    // Toolbar
    if (m_canvas_type == CanvasView3D) {
        m_gizmos.on_change_color_mode(is_dark);
        if (reinit) {
            // reset svg
            m_gizmos.switch_gizmos_icon_filename();
            _switch_toolbars_icon_filename();
            // set dirty to re-generate icon texture
            m_separator_toolbar.set_icon_dirty();
            m_main_toolbar.set_icon_dirty();
            m_assemble_view_toolbar.set_icon_dirty();
            m_gizmos.set_icon_dirty();
        }
    }
    if (m_canvas_type == CanvasAssembleView) {
        m_gizmos.on_change_color_mode(is_dark);
        if (reinit) {
            m_gizmos.switch_gizmos_icon_filename();
            // GLToolbar stores icon filenames by value. Rebuild the Assembly View
            // main toolbar so its atlas and independent Move/Rotate textures pick
            // up the new theme resources.
            if (!_init_main_toolbar())
                BOOST_LOG_TRIVIAL(error) << "Unable to rebuild the Assembly View main toolbar";
            m_main_toolbar.set_icon_dirty();
            m_gizmos.set_icon_dirty();
        }
    }
}

void GLCanvas3D::set_as_dirty() { m_dirty = true; }

const float GLCanvas3D::get_scale() const
{
    float sc = 1;
#if ENABLE_RETINA_GL
    sc = m_retina_helper->get_scale_factor();
#endif
#ifdef WIN32
    const int dpi = get_dpi_for_window(wxGetApp().GetTopWindow());
    sc *= (float) dpi / (float) DPI_DEFAULT;
#endif // WIN32
    return sc;
}

Slic3r::GUI::GCodeViewer& GLCanvas3D::get_gcode_viewer() { return m_gcode_viewer; }

unsigned int GLCanvas3D::get_volumes_count() const { return (unsigned int) m_volumes.volumes.size(); }

void GLCanvas3D::reset_volumes()
{
    if (!m_initialized)
        return;

    // SceneRaycasterItem keeps a non-owning pointer to GLVolume::mesh_raycaster.
    // Remove the picking entries before their owning volumes are destroyed, and
    // also clean up any stale entries when the volume collection is already empty.
    m_scene_raycaster.remove_raycasters(SceneRaycaster::EType::Volume);

    if (m_volumes.empty())
        return;

    _set_current();

    m_selection.clear();
    m_volumes.clear();
    m_dirty = true;

    _set_warning_notification(EWarning::ObjectOutside, false);
}

// BBS: get current plater's bounding box
BoundingBoxf3 GLCanvas3D::_get_current_partplate_print_volume()
{
    BoundingBoxf3 test_volume;
    if (m_process && m_config) {
        BoundingBoxf3 plate_bb = m_process->get_current_plate()->get_bounding_box(false);
        BoundingBoxf3 print_volume({plate_bb.min(0), plate_bb.min(1), 0.0},
                                   {plate_bb.max(0), plate_bb.max(1), m_config->opt_float("printable_height")});
        // Allow the objects to protrude below the print bed
        print_volume.min(2) = -1e10;
        print_volume.min(0) -= Slic3r::BuildVolume::BedEpsilon;
        print_volume.min(1) -= Slic3r::BuildVolume::BedEpsilon;
        print_volume.max(0) += Slic3r::BuildVolume::BedEpsilon;
        print_volume.max(1) += Slic3r::BuildVolume::BedEpsilon;
        test_volume = print_volume;
    } else
        test_volume = BoundingBoxf3();

    return test_volume;
}

ModelInstanceEPrintVolumeState GLCanvas3D::check_volumes_outside_state() const
{
    // BBS: if not initialized, return inside directly insteadof assert
    if (!m_initialized) {
        return ModelInstancePVS_Inside;
    }
    // assert(m_initialized);

    ModelInstanceEPrintVolumeState state;
    m_volumes.check_outside_state(m_bed.build_volume(), &state);
    return state;
}

void GLCanvas3D::toggle_selected_volume_visibility(bool selected_visible)
{
    m_render_sla_auxiliaries = !selected_visible;
    if (selected_visible) {
        const Selection::IndicesList& idxs = m_selection.get_volume_idxs();
        if (idxs.size() > 0) {
            for (GLVolume* vol : m_volumes.volumes) {
                if (vol->composite_id.object_id >= 1000 &&
                    vol->composite_id.object_id < 1000 + wxGetApp().plater()->get_partplate_list().get_plate_count())
                    continue; // the wipe tower
                if (vol->composite_id.volume_id >= 0) {
                    vol->is_active = false;
                }
            }
            for (unsigned int idx : idxs) {
                GLVolume* v  = const_cast<GLVolume*>(m_selection.get_volume(idx));
                v->is_active = true;
            }
        }
    } else { // show all
        for (GLVolume* vol : m_volumes.volumes) {
            if (vol->composite_id.object_id >= 1000 &&
                vol->composite_id.object_id < 1000 + wxGetApp().plater()->get_partplate_list().get_plate_count())
                continue; // the wipe tower
            if (vol->composite_id.volume_id >= 0) {
                vol->is_active = true;
            }
        }
    }
}

void GLCanvas3D::toggle_sla_auxiliaries_visibility(bool visible, const ModelObject* mo, int instance_idx)
{
    if (current_printer_technology() != ptSLA)
        return;

    m_render_sla_auxiliaries = visible;

    std::vector<std::shared_ptr<SceneRaycasterItem>>* raycasters = get_raycasters_for_picking(SceneRaycaster::EType::Volume);

    for (GLVolume* vol : m_volumes.volumes) {
        if (vol->composite_id.object_id >= 1000 &&
            vol->composite_id.object_id < 1000 + wxGetApp().plater()->get_partplate_list().get_plate_count())
            continue; // the wipe tower
        if ((mo == nullptr || m_model->objects[vol->composite_id.object_id] == mo) &&
            (instance_idx == -1 || vol->composite_id.instance_id == instance_idx) && vol->composite_id.volume_id < 0) {
            vol->is_active = visible;
            auto it        = std::find_if(raycasters->begin(), raycasters->end(), [vol](std::shared_ptr<SceneRaycasterItem> item) {
                return item->get_raycaster() == vol->mesh_raycaster.get();
            });
            if (it != raycasters->end())
                (*it)->set_active(vol->is_active);
        }
    }
}

void GLCanvas3D::toggle_model_objects_visibility(bool visible, const ModelObject* mo, int instance_idx, const ModelVolume* mv)
{
    std::vector<std::shared_ptr<SceneRaycasterItem>>* raycasters = get_raycasters_for_picking(SceneRaycaster::EType::Volume);
    // for (GLVolume* vol : m_volumes.volumes) {
    for (size_t i = 0; i < m_volumes.volumes.size(); ++i) {
        GLVolume* vol = m_volumes.volumes[i];
        // BBS: add partplate logic
        if (vol->composite_id.object_id >= 1000 &&
            vol->composite_id.object_id < 1000 + wxGetApp().plater()->get_partplate_list().get_plate_count()) { // wipe tower
            vol->is_active = (visible && mo == nullptr);
        } else {
            if ((mo == nullptr || m_model->objects[vol->composite_id.object_id] == mo) &&
                (instance_idx == -1 || vol->composite_id.instance_id == instance_idx) &&
                (mv == nullptr || m_model->objects[vol->composite_id.object_id]->volumes[vol->composite_id.volume_id] == mv)) {
                vol->is_active = visible;
                if (!vol->is_modifier)
                    vol->color.a(1.f);

                if (instance_idx == -1) {
                    vol->force_native_color  = false;
                    vol->force_neutral_color = false;
                } else {
                    const GLGizmosManager& gm         = get_gizmos_manager();
                    const auto* current_gizmo = gm.get_current();
                    const auto gizmo_type = gm.get_current_type();
                    if (current_gizmo && current_gizmo->get_state() != GLGizmoBase::On) {
                        // The Off painter has handed drawing to the ordinary
                        // scene. Neither MMU hiding nor a native-color override
                        // may disable its complete Page display.
                        vol->force_native_color = false;
                        vol->force_neutral_color = false;
                    } else if ((gizmo_type == GLGizmosManager::FdmSupports || gizmo_type == GLGizmosManager::Seam ||
                         gizmo_type == GLGizmosManager::Cut || gizmo_type == GLGizmosManager::FuzzySkin) &&
                        !vol->is_modifier) {
                        vol->force_neutral_color = true;
                    } else if (gizmo_type == GLGizmosManager::BrimEars)
                        vol->force_neutral_color = false;
                    else if (gizmo_type == GLGizmosManager::MmuSegmentation)
                        vol->is_active = false;
                    else
                        vol->force_native_color = true;
                }
            }
        }

        auto it = std::find_if(raycasters->begin(), raycasters->end(), [vol, i](std::shared_ptr<SceneRaycasterItem> item) {
            return item->get_raycaster() == vol->mesh_raycaster.get() &&
                   item->get_id() == SceneRaycaster::encode_id(SceneRaycaster::EType::Volume, i);
        });
        if (it != raycasters->end())
            (*it)->set_active(vol->is_active);
    }

    if (visible && !mo)
        toggle_sla_auxiliaries_visibility(true, mo, instance_idx);

    if (!mo && !visible && !m_model->objects.empty() && (m_model->objects.size() > 1 || m_model->objects.front()->instances.size() > 1))
        _set_warning_notification(EWarning::SomethingNotShown, true);

    if (!mo && visible)
        _set_warning_notification(EWarning::SomethingNotShown, false);
}

void GLCanvas3D::set_model_object_visible(bool visible, const ModelObject* mo)
{
    if (!mo)
        return;

    for (GLVolume* vol : m_volumes.volumes) {
        if (vol->is_wipe_tower)
            continue;
        if (m_model->objects[vol->composite_id.object_id] == mo) {
            vol->is_active = visible;
        }
    }
}

void GLCanvas3D::update_instance_printable_state_for_object(const size_t obj_idx)
{
    ModelObject* model_object = m_model->objects[obj_idx];
    for (int inst_idx = 0; inst_idx < (int) model_object->instances.size(); ++inst_idx) {
        ModelInstance* instance = model_object->instances[inst_idx];

        for (GLVolume* volume : m_volumes.volumes) {
            if ((volume->object_idx() == (int) obj_idx) && (volume->instance_idx() == inst_idx)) {
                bool volume_printable = true;
                const int volume_idx = volume->volume_idx();
                if (volume_idx >= 0 && volume_idx < (int) model_object->volumes.size() && model_object->volumes[volume_idx] != nullptr)
                    volume_printable = model_object->volumes[volume_idx]->printable();
                volume->printable = instance->printable && volume_printable;
                if (!volume->printable)
                    volume->render_color = GLVolume::UNPRINTABLE_COLOR;
            }
        }
    }
}

void GLCanvas3D::update_instance_printable_state_for_objects(const std::vector<size_t>& object_idxs)
{
    for (size_t obj_idx : object_idxs)
        update_instance_printable_state_for_object(obj_idx);
}

void GLCanvas3D::set_config(const DynamicPrintConfig* config)
{
    m_config = config;
    m_layers_editing.set_config(config);

    // Orca: Filament shrinkage compensation
    const Print* print = fff_print();
    if (print != nullptr)
        m_layers_editing.set_shrinkage_compensation(fff_print()->shrinkage_compensation());
}

void GLCanvas3D::set_process(BackgroundSlicingProcess* process) { m_process = process; }

void GLCanvas3D::set_model(Model* model)
{
    m_model = model;
    m_selection.set_model(m_model);
}

void GLCanvas3D::bed_shape_changed()
{
    refresh_camera_scene_box();
    wxGetApp().plater()->get_camera().requires_zoom_to_bed = true;
    m_dirty                                                = true;
}

void GLCanvas3D::plates_count_changed()
{
    refresh_camera_scene_box();
    m_dirty = true;
}

Camera& GLCanvas3D::get_camera() { return camera; }

void GLCanvas3D::set_clipping_plane(unsigned int id, const ClippingPlane& plane)
{
    if (id < 2) {
        m_clipping_planes[id] = plane;
        m_sla_caps[id].reset();
    }
}

void GLCanvas3D::reset_clipping_planes_cache()
{
    m_sla_caps[0].triangles.clear();
    m_sla_caps[1].triangles.clear();
}

void GLCanvas3D::set_use_clipping_planes(bool use) { m_use_clipping_planes = use; }

bool GLCanvas3D::get_use_clipping_planes() const { return m_use_clipping_planes; }

const std::array<Slic3r::GUI::ClippingPlane, 2>& GLCanvas3D::get_clipping_planes() const { return m_clipping_planes; }

void GLCanvas3D::set_use_color_clip_plane(bool use) { m_volumes.set_use_color_clip_plane(use); }

void GLCanvas3D::set_color_clip_plane(const Vec3d& cp_normal, double offset) { m_volumes.set_color_clip_plane(cp_normal, offset); }

void GLCanvas3D::set_color_clip_plane_colors(const std::array<ColorRGBA, 2>& colors) { m_volumes.set_color_clip_plane_colors(colors); }

void GLCanvas3D::set_color_by(const std::string& value) { m_color_by = value; }

void GLCanvas3D::refresh_camera_scene_box() { wxGetApp().plater()->get_camera().set_scene_box(scene_bounding_box()); }

BoundingBoxf3 GLCanvas3D::volumes_bounding_box(bool current_plate_only) const
{
    BoundingBoxf3 bb;
    BoundingBoxf3 expand_part_plate_list_box;
    bool          is_limit = m_canvas_type != ECanvasType::CanvasAssembleView;
    if (is_limit) {
        if (current_plate_only) {
            expand_part_plate_list_box = wxGetApp().plater()->get_partplate_list().get_curr_plate()->get_bounding_box();
        } else {
            auto        plate_list_box    = wxGetApp().plater()->get_partplate_list().get_bounding_box();
            auto        horizontal_radius = 0.5 * sqrt(std::pow(plate_list_box.min[0] - plate_list_box.max[0], 2) +
                                                       std::pow(plate_list_box.min[1] - plate_list_box.max[1], 2));
            const float scale             = 2.0f;
            expand_part_plate_list_box.merge(plate_list_box.min - scale * Vec3d(horizontal_radius, horizontal_radius, 0));
            expand_part_plate_list_box.merge(plate_list_box.max + scale * Vec3d(horizontal_radius, horizontal_radius, 0));
        }
    }
    for (const GLVolume* volume : m_volumes.volumes) {
        if (!m_apply_zoom_to_volumes_filter || ((volume != nullptr) && volume->zoom_to_volumes)) {
            const auto v_bb = volume->transformed_bounding_box();
            if (is_limit && !expand_part_plate_list_box.overlap(v_bb))
                continue;
            bb.merge(v_bb);
        }
    }
    return bb;
}

BoundingBoxf3 GLCanvas3D::scene_bounding_box() const
{
    BoundingBoxf3 bb = volumes_bounding_box();
    bb.merge(m_bed.extended_bounding_box());
    double h = m_bed.build_volume().printable_height();
    // FIXME why -h?
    bb.min.z() = std::min(bb.min.z(), -h);
    bb.max.z() = std::max(bb.max.z(), h);

    // BBS merge plate scene bounding box
    if (m_canvas_type == ECanvasType::CanvasView3D) {
        PartPlateList& plate = wxGetApp().plater()->get_partplate_list();
        bb.merge(plate.get_bounding_box());
    }

    return bb;
}

BoundingBoxf3 GLCanvas3D::plate_scene_bounding_box(int plate_idx) const
{
    PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_plate(plate_idx);

    BoundingBoxf3 bb = plate->get_bounding_box(true);
    if (m_config != nullptr) {
        double h  = m_config->opt_float("printable_height");
        bb.min(2) = std::min(bb.min(2), -h);
        bb.max(2) = std::max(bb.max(2), h);
    }

    return bb;
}

bool GLCanvas3D::is_layers_editing_enabled() const { return m_layers_editing.is_enabled(); }

bool GLCanvas3D::is_layers_editing_allowed() const { return m_layers_editing.is_allowed(); }

void GLCanvas3D::reset_layer_height_profile()
{
    wxGetApp().plater()->take_snapshot("Variable layer height - Reset");
    m_layers_editing.reset_layer_height_profile(*this);
    m_layers_editing.state = LayersEditing::Completed;
    m_dirty                = true;
}

void GLCanvas3D::adaptive_layer_height_profile(float quality_factor)
{
    wxGetApp().plater()->take_snapshot("Variable layer height - Adaptive");
    m_layers_editing.adaptive_layer_height_profile(*this, quality_factor);
    m_layers_editing.state = LayersEditing::Completed;
    m_dirty                = true;

    // 【新增】标记几何体修改（细节/速度应用）
    AnalyticsDataUploadManager::ProjectModificationTracker::getInstance().mark_modified(
        AnalyticsDataUploadManager::ModelModifyType::VARIABLE_LAYER);
}

void GLCanvas3D::smooth_layer_height_profile(const HeightProfileSmoothingParams& smoothing_params)
{
    wxGetApp().plater()->take_snapshot("Variable layer height - Smooth all");
    m_layers_editing.smooth_layer_height_profile(*this, smoothing_params);
    m_layers_editing.state = LayersEditing::Completed;
    m_dirty                = true;

    // 【新增】标记几何体修改（平滑模式应用）
    AnalyticsDataUploadManager::ProjectModificationTracker::getInstance().mark_modified(
        AnalyticsDataUploadManager::ModelModifyType::VARIABLE_LAYER);
}

bool GLCanvas3D::is_reload_delayed() const { return m_reload_delayed; }

void GLCanvas3D::enable_layers_editing(bool enable)
{
    m_layers_editing.set_enabled(enable);
    set_as_dirty();
}

void GLCanvas3D::enable_picking(bool enable) { m_picking_enabled = enable; }

void GLCanvas3D::enable_moving(bool enable) { m_moving_enabled = enable; }

void GLCanvas3D::enable_gizmos(bool enable) { m_gizmos.set_enabled(enable); }

void GLCanvas3D::enable_selection(bool enable) { m_selection.set_enabled(enable); }

void GLCanvas3D::enable_main_toolbar(bool enable) { m_main_toolbar.set_enabled(enable); }

void GLCanvas3D::enable_easymode_main_toolbar(bool enable) { m_easymode_main_toolbar.set_enabled(enable);}

void GLCanvas3D::reset_select_plate_toolbar_selection()
{
    if (m_sel_plate_toolbar.m_all_plates_stats_item)
        m_sel_plate_toolbar.m_all_plates_stats_item->selected = false;
    if (wxGetApp().mainframe)
        wxGetApp().mainframe->update_slice_print_status(MainFrame::eEventSliceUpdate, true, true);
}

void GLCanvas3D::enable_select_plate_toolbar(bool enable) { m_sel_plate_toolbar.set_enabled(enable); }

void GLCanvas3D::enable_assemble_view_toolbar(bool enable)
{
    m_assemble_view_toolbar.set_enabled(enable);
}

void GLCanvas3D::enable_return_toolbar(bool enable) { m_return_toolbar.set_enabled(enable); }

void GLCanvas3D::enable_separator_toolbar(bool enable) { m_separator_toolbar.set_enabled(enable); }

void GLCanvas3D::enable_dynamic_background(bool enable) { m_dynamic_background_enabled = enable; }

void GLCanvas3D::allow_multisample(bool allow) { m_multisample_allowed = allow; }

void GLCanvas3D::zoom_to_bed()
{
    BoundingBoxf3 box = m_bed.build_volume().bounding_volume();
    box.min.z()       = 0.0;
    box.max.z()       = 0.0;

    if (wxGetApp().preset_bundle->machine_is_belt())
        box.max.y() = 220.0f;
    _zoom_to_box(box, DefaultCameraZoomToBedMarginFactor);
}

void GLCanvas3D::zoom_to_volumes()
{
    m_apply_zoom_to_volumes_filter = true;
    _zoom_to_box(volumes_bounding_box());
    m_apply_zoom_to_volumes_filter = false;
}

bool GLCanvas3D::_selection_navigation_enabled() const
{
    return m_canvas_type != CanvasPreview && wxGetApp().app_config->get_bool("zoom_to_mouse");
}

const BoundingBoxf3* GLCanvas3D::_camera_selection_box() const
{
    if (m_canvas_type == CanvasPreview || m_selection.is_empty())
        return nullptr;
    const BoundingBoxf3& box = m_selection.get_bounding_box();
    return box.defined ? &box : nullptr;
}

PartPlate* GLCanvas3D::_clicked_zoom_plate() const
{
    if (m_canvas_type != CanvasView3D || !m_zoom_plate_id.valid())
        return nullptr;
    auto* plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
    return plate && plate->id() == m_zoom_plate_id ? plate : nullptr;
}

std::optional<Vec3d> GLCanvas3D::_camera_zoom_center() const
{
    if (!_selection_navigation_enabled())
        return std::nullopt;
    if (const auto* box = _camera_selection_box())
        return box->center();
    if (auto* plate = _clicked_zoom_plate())
        return plate->get_center_origin();
    return std::nullopt;
}

void GLCanvas3D::reset_view()
{
    const auto from = wxGetApp().plater()->get_camera().get_view();
    select_view("topfront");
    if (!_selection_navigation_enabled()) {
        zoom_to_bed();
        return;
    }
    if (!zoom_to_selection()) {
        if (auto* plate = _clicked_zoom_plate())
            _zoom_to_box(plate->get_bounding_box(), DefaultCameraZoomToBedMarginFactor);
        else {
            zoom_to_bed();
            return;
        }
    }
    _start_camera_transition(from, std::chrono::milliseconds(230));
}

bool GLCanvas3D::zoom_to_selection()
{
    const auto* box = _camera_selection_box();
    if (!box)
        return false;
    _zoom_to_box(*box);
    return true;
}

void GLCanvas3D::zoom_to_gcode() { _zoom_to_box(m_gcode_viewer.get_paths_bounding_box(), 1.05); }

void GLCanvas3D::zoom_to_plate(int plate_idx)
{
    BoundingBoxf3 box;
    if (plate_idx == REQUIRES_ZOOM_TO_ALL_PLATE) {
        box         = wxGetApp().plater()->get_partplate_list().get_bounding_box();
        box.min.z() = 0.0;
        box.max.z() = 0.0;
        _zoom_to_box(box, DefaultCameraZoomToPlateMarginFactor);
    } else {
        PartPlate* plate = nullptr;
        if (plate_idx == REQUIRES_ZOOM_TO_CUR_PLATE) {
            plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
        } else {
            assert(plate_idx >= 0 && plate_idx < wxGetApp().plater()->get_partplate_list().get_plate_count());
            plate = wxGetApp().plater()->get_partplate_list().get_plate(plate_idx);
        }
        box         = plate->get_bounding_box(true);
        box.min.z() = 0.0;
        box.max.z() = 0.0;
        _zoom_to_box(box, DefaultCameraZoomToPlateMarginFactor);
    }
}

void GLCanvas3D::select_view(const std::string& direction)
{
    m_camera_transition.reset();
    wxGetApp().plater()->get_camera().select_view(direction);
    if (m_canvas != nullptr)
        m_canvas->Refresh();
}

void GLCanvas3D::select_plate()
{
    wxGetApp().plater()->get_partplate_list().select_plate_view();
    if (m_canvas != nullptr)
        m_canvas->Refresh();
}

// Sync GLVolume extruder_ids from ModelVolume extruder_ids.
// Called after filament add/delete to ensure GLVolume colors are updated correctly.
void GLCanvas3D::sync_volumes_extruder_ids()
{
    const Model* model = get_model();
    if (model == nullptr)
        return;

    for (GLVolume* volume : m_volumes.volumes) {
        if (volume == nullptr || volume->is_modifier || volume->is_wipe_tower || volume->volume_idx() < 0)
            continue;

        const ModelVolume* mv = get_model_volume(*volume, *model);
        if (mv != nullptr) {
            int new_extruder_id = mv->extruder_id();
            if (new_extruder_id >= 0 && new_extruder_id != volume->extruder_id) {
                volume->extruder_id = new_extruder_id;
            }
        }
    }
}

void GLCanvas3D::sync_shells_extruder_ids()
{
    m_gcode_viewer.sync_shells_extruder_ids();
}

void GLCanvas3D::update_shells_color_by_extruder(const DynamicPrintConfig* config)
{
    m_gcode_viewer.update_shells_color_by_extruder(config);
}

void GLCanvas3D::update_volumes_colors_by_extruder()
{
    if (m_config != nullptr)
        m_volumes.update_colors_by_extruder(m_config);
}

void GLCanvas3D::update_volumes_colors_by_config(const DynamicPrintConfig* config)
{
    if (config != nullptr)
        m_volumes.update_colors_by_config(config);
}

bool GLCanvas3D::is_collapse_toolbar_on_left() const
{
    auto state = wxGetApp().plater()->get_sidebar_docking_state();
    return state == Sidebar::Left;
}

float GLCanvas3D::get_collapse_toolbar_width() const
{
    return 0;
    //     GLToolbar& collapse_toolbar = wxGetApp().plater()->get_collapse_toolbar();
    //     const auto state            = wxGetApp().plater()->get_sidebar_docking_state();
    //
    //     return state != Sidebar::None ? collapse_toolbar.get_width() : 0;
}

float GLCanvas3D::get_collapse_toolbar_height() const
{
    return 0;
    //     GLToolbar& collapse_toolbar = wxGetApp().plater()->get_collapse_toolbar();
    //     const auto state            = wxGetApp().plater()->get_sidebar_docking_state();
    //
    //     return state != Sidebar::None ? collapse_toolbar.get_height() : 0;
}

bool GLCanvas3D::make_current_for_postinit() { return _set_current(); }

// A frame-local hint never takes focus, captures a drag or survives a tool switch.
static void draw_paint_commit_hint(float width, float height)
{
    const float em = ImGui::GetFontSize();
    if (width < 10.f * em || height < 6.f * em) return;
    const std::string text = _u8L("Finishing the previous stroke. Paint again when the cursor returns to normal.");
    const float wrap = std::min(36.f * em, width - 4.f * em);
    const ImVec2 size = ImGui::CalcTextSize(text.c_str(), nullptr, false, wrap);
    const ImVec2 pos((width - size.x) * 0.5f, height - 3.f * em - size.y);
    auto* draw = ImGui::GetForegroundDrawList();
    draw->AddRectFilled(ImVec2(pos.x - em, pos.y - 0.5f * em),
                        ImVec2(pos.x + size.x + em, pos.y + size.y + 0.5f * em),
                        IM_COL32(43, 50, 61, 240), 0.5f * em);
    draw->AddText(ImGui::GetFont(), em, pos, IM_COL32(255, 255, 255, 255), text.c_str(), nullptr, wrap);
}

// The main window has GNOME-style rounded corners on Wayland (see window_corner_radius()). An OpenGL canvas
// is its own surface there, so where it fills a corner of the window, its pixels outside the arc are cleared
// to transparent here, one scissored row at a time.
void GLCanvas3D::clear_outside_window_corners()
{
    double radius = 0.;
    if (m_canvas == nullptr || !window_corner_radius(m_canvas, radius))
        return;
    wxWindow* top = wxGetTopLevelParent(m_canvas);
    if (top == nullptr)
        return;

    // The canvas rectangle in the window's client coordinates (logical pixels, no global coordinates needed).
    wxPoint origin(0, 0);
    for (wxWindow* w = m_canvas; w != nullptr && w != top; w = w->GetParent())
        origin += w->GetPosition();
    const wxSize canvas = m_canvas->GetClientSize();
    const wxSize window = top->GetClientSize();
    const bool   left   = origin.x <= 1;
    const bool   right  = origin.x + canvas.x >= window.x - 1;
    const bool   top_e  = origin.y <= 1;
    const bool   bottom = origin.y + canvas.y >= window.y - 1;
    if (!((top_e || bottom) && (left || right)))
        return;

    const double scale = m_canvas->GetContentScaleFactor();
    const int    fb_w  = std::lround(canvas.x * scale);
    const int    fb_h  = std::lround(canvas.y * scale);
    const double r     = radius * scale;
    const int    rows  = int(std::ceil(r));

    GLfloat clear_color[4];
    glsafe(::glGetFloatv(GL_COLOR_CLEAR_VALUE, clear_color));
    GLboolean color_mask[4];
    glsafe(::glGetBooleanv(GL_COLOR_WRITEMASK, color_mask));
    GLint scissor_box[4];
    glsafe(::glGetIntegerv(GL_SCISSOR_BOX, scissor_box));
    const GLboolean scissor_was_enabled = ::glIsEnabled(GL_SCISSOR_TEST);
    glsafe(::glEnable(GL_SCISSOR_TEST));
    glsafe(::glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE));
    glsafe(::glClearColor(0.f, 0.f, 0.f, 0.f)); // premultiplied: fully transparent

    for (int i = 0; i < rows; ++i) {
        // Row i counted from the window edge; the width of the corner left outside the arc on that row.
        const double dy    = r - (i + 0.5);
        const int    width = int(std::ceil(r - std::sqrt(std::max(0., r * r - dy * dy))));
        if (width <= 0)
            continue;
        const int y_bottom = i;              // GL rows count from the bottom
        const int y_top    = fb_h - 1 - i;
        if (bottom && left)  { glsafe(::glScissor(0, y_bottom, width, 1)); glsafe(::glClear(GL_COLOR_BUFFER_BIT)); }
        if (bottom && right) { glsafe(::glScissor(fb_w - width, y_bottom, width, 1)); glsafe(::glClear(GL_COLOR_BUFFER_BIT)); }
        if (top_e && left)   { glsafe(::glScissor(0, y_top, width, 1)); glsafe(::glClear(GL_COLOR_BUFFER_BIT)); }
        if (top_e && right)  { glsafe(::glScissor(fb_w - width, y_top, width, 1)); glsafe(::glClear(GL_COLOR_BUFFER_BIT)); }
    }

    glsafe(::glClearColor(clear_color[0], clear_color[1], clear_color[2], clear_color[3]));
    glsafe(::glColorMask(color_mask[0], color_mask[1], color_mask[2], color_mask[3]));
    glsafe(::glScissor(scissor_box[0], scissor_box[1], scissor_box[2], scissor_box[3]));
    if (!scissor_was_enabled)
        glsafe(::glDisable(GL_SCISSOR_TEST));
}

// Keep render() synchronous: picking and framebuffer readback depend on it.
static void limit_canvas_frame_rate(std::chrono::steady_clock::time_point& last_frame, bool playing_steps)
{
    using Clock = std::chrono::steady_clock;
    using Frame60 = std::chrono::duration<int, std::ratio<1, 60>>;
    using Frame75 = std::chrono::duration<int, std::ratio<1, 75>>;
    const auto interval = playing_steps ? std::chrono::ceil<Clock::duration>(Frame75{1})
                                        : std::chrono::ceil<Clock::duration>(Frame60{1});
    const auto next_frame = last_frame + interval;
    if (Clock::now() < next_frame) {
#if defined(__WXMSW__) && defined(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)
        // A coarse Windows sleep can stretch 16.67 ms to two system ticks (~31 ms).
        static thread_local const std::unique_ptr<void, decltype(&::CloseHandle)> timer(
            ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE),
            &::CloseHandle);
        const auto remaining = next_frame - Clock::now();
        if (timer && remaining > Clock::duration::zero()) {
            using Tick = std::chrono::duration<LONGLONG, std::ratio<1, 10000000>>; // 100 ns
            LARGE_INTEGER due{};
            due.QuadPart = -std::chrono::ceil<Tick>(remaining).count();
            if (::SetWaitableTimer(timer.get(), &due, 0, nullptr, nullptr, FALSE))
                ::WaitForSingleObject(timer.get(), DWORD(std::chrono::ceil<std::chrono::milliseconds>(interval).count()));
        }
#endif
        // Also covers unavailable timers, failures and early wakeups.
        std::this_thread::sleep_until(next_frame);
    }
    // Measure start to start: slow frames need no extra wait and earn no catch-up frames.
    last_frame = Clock::now();
}

void GLCanvas3D::render(bool only_init)
{
    const PaintProfiling::GuiWaitScope paint_wait_scope("canvas_render");
    if (m_in_render) {
        // if called recursively, return
        m_dirty = true;
        return;
    }

    m_in_render = true;
    Slic3r::ScopeGuard in_render_guard([this]() { m_in_render = false; });
    (void) in_render_guard;

    _update_cursor();
    Slic3r::ScopeGuard cursor_guard([this]() { _update_cursor(); });
    (void) cursor_guard;

    if (m_canvas == nullptr)
        return;

    // BBS: add enable_render
    if (!m_enable_render)
        return;

    // ensures this canvas is current and initialized
    if (!_is_shown_on_screen() || !_set_current() || !wxGetApp().init_opengl())
        return;

    if (!is_initialized()) {
        if (!init())
            return;
        // On Wayland, GL init may be deferred until the EGL surface is ready.
        // Reload once so models loaded before GL init get GPU buffers.
        m_needs_deferred_reload = true;
    }

    if (m_needs_deferred_reload && m_model && !m_model->objects.empty()) {
        m_needs_deferred_reload = false;
        reload_scene(true, true);
    }

    if (m_canvas_type == ECanvasType::CanvasView3D && m_gizmos.get_current_type() == GLGizmosManager::Undefined) {
        enable_return_toolbar(false);
    }

    // test helper
    bool is_capture_mode = false;
    if (Test::enable_test) {
        std::string mode = Test::Visitor().call_cmd("is_capture_mode", "{}");
        if (!mode.empty()) {
            is_capture_mode = nlohmann::json::parse(mode)["enable"].get<int>() != 0;
        }
    }

    m_gcode_viewer.init(wxGetApp().get_mode(), wxGetApp().preset_bundle, !m_main_toolbar.is_enabled());
    if (!m_bed.build_volume().valid()) {
        // this happens at startup when no data is still saved under <>\AppData\Roaming\Slic3rPE
        post_event(SimpleEvent(EVT_GLCANVAS_UPDATE_BED_SHAPE));
        return;
    }

    // wxGetApp().set_picking_effect(EPickingEffect::Silhouette);
    ColorRGB picking_color;
    if (m_canvas_type == ECanvasType::CanvasAssembleView) {
        picking_color.set(0, 1.0f);
        picking_color.set(1, 1.0f);
        picking_color.set(2, 0.0f);
    } else {
        ImVec4 outline_color = DispConfig().getColor(DispConfig::e_ct_modelOutline);
        picking_color.set(0, outline_color.x);
        picking_color.set(1, outline_color.y);
        picking_color.set(2, outline_color.z);
    }
    wxGetApp().set_picking_color(picking_color);

    if (only_init)
        return;

    const bool preview_canvas = m_canvas_type == ECanvasType::CanvasPreview;
    auto* moves_slider = preview_canvas && m_render_preview && !is_capture_mode ? m_gcode_viewer.get_moves_slider() : nullptr;
    const bool playing_steps = moves_slider && moves_slider->get_animating() &&
                               m_gcode_viewer.has_data() && m_gcode_viewer.is_gcode_result_valid();
    limit_canvas_frame_rate(m_last_frame_start, playing_steps);

    const auto* scene_painter = dynamic_cast<GLGizmoPainterBase*>(m_gizmos.get_current());
    m_paint_scene_frame_active = m_canvas_type == ECanvasType::CanvasView3D &&
        !is_capture_mode && (!scene_painter || scene_painter->get_state() != GLGizmoBase::On);
    if (Test::enable_test)
        m_gpu_paint_test_painter_frame_active = m_canvas_type == ECanvasType::CanvasView3D &&
            !is_capture_mode && scene_painter && scene_painter->get_state() == GLGizmoBase::On;
    ++m_paint_scene_frame_serial;
    m_paint_scene_frame_pending = false;
    m_paint_scene_base_only = m_paint_scene_display_limited = false;
    Slic3r::ScopeGuard scene_presentation_guard([this] { m_paint_scene_frame_active = false; });
    (void)scene_presentation_guard;
    begin_lod_render_diagnostics(static_cast<int>(m_canvas_type));

#if ENABLE_ENVIRONMENT_MAP
    if (wxGetApp().is_editor())
        wxGetApp().plater()->init_environment_texture();
#endif // ENABLE_ENVIRONMENT_MAP

    const Size& cnv_size = get_canvas_size();
    // Probably due to different order of events on Linux/GTK2, when one switched from 3D scene
    // to preview, this was called before canvas had its final size. It reported zero width
    // and the viewport was set incorrectly, leading to tripping glAsserts further down
    // the road (in apply_projection). That's why the minimum size is forced to 10.
    Camera& camera = wxGetApp().plater()->get_camera();
    camera.set_viewport(0, 0, std::max(10u, (unsigned int) cnv_size.get_width()), std::max(10u, (unsigned int) cnv_size.get_height()));
    camera.apply_viewport();

    if (camera.requires_zoom_to_bed) {
        zoom_to_bed();
        _resize((unsigned int) cnv_size.get_width(), (unsigned int) cnv_size.get_height());
        camera.requires_zoom_to_bed = false;
    }

    if (camera.requires_zoom_to_plate > REQUIRES_ZOOM_TO_PLATE_IDLE) {
        zoom_to_plate(camera.requires_zoom_to_plate);
        _resize((unsigned int) cnv_size.get_width(), (unsigned int) cnv_size.get_height());
        camera.requires_zoom_to_plate = REQUIRES_ZOOM_TO_PLATE_IDLE;
    }

    if (camera.requires_zoom_to_volumes) {
        zoom_to_volumes();
        _resize((unsigned int) cnv_size.get_width(), (unsigned int) cnv_size.get_height());
        camera.requires_zoom_to_volumes = false;
    }

    _advance_camera_transition(CameraClock::now());
    BoundingBoxf3 projection_box = _max_bounding_box(true, true, true);
    // Preview copies are not yet part of the scene volumes. Include their
    // actual bounds before computing the camera's near and far clipping planes.
    const bool has_clone_preview =
        (m_gizmos.is_running() && m_gizmos.get_current_type() == GLGizmosManager::Clone) ||
        (m_canvas_type == CanvasView3D &&
         (m_extra_render_callbacks[static_cast<size_t>(ERenderEvent::ObjectCloneOptions)] ||
          (m_extra_render_callbacks[static_cast<size_t>(ERenderEvent::FillBedOptions)] && get_arrange_settings().checkerboard_layout)));
    if (has_clone_preview) {
        for (unsigned int volume_idx : m_selection.get_volume_idxs()) {
            const BoundingBoxf3 preview_box = m_volumes.volumes[volume_idx]->clone_preview_bounding_box();
            if (preview_box.defined)
                projection_box.merge(preview_box);
        }
    }
    camera.apply_projection(projection_box);
    // Widen only the right side of the scene frustum. Screen positions in the
    // interactive area stay identical for rendering and picking.
    const int workspace_width = camera.get_viewport()[2];
    const int workspace_height = camera.get_viewport()[3];
    const double half_width = camera.get_near_width() * 0.5;
    const double half_height = camera.get_near_height() * 0.5;
    const int underlay_width = m_sidebar_underlay_width > 0
        ? std::max(0, int(m_canvas->GetSize().x * cnv_size.get_scale_factor()) - workspace_width) : 0;
    if (underlay_width > 0) {
        const double extra = 2.0 * half_width * underlay_width / workspace_width;
        camera.set_viewport(0, 0, workspace_width + underlay_width, workspace_height);
        camera.apply_viewport();
        camera.apply_projection(-half_width, half_width + extra, -half_height, half_height,
                                camera.get_near_z(), camera.get_far_z());
    }

    const auto viewport = camera.get_viewport();
    OpenGLManager& ogl_manager = wxGetApp().get_opengl_manager();

    ogl_manager.set_viewport_size(viewport[2], viewport[3]);

    ogl_manager.bind_vao();

    auto* imgui = wxGetApp().imgui();
    imgui->set_display_size(float(workspace_width), float(workspace_height));
    // A DPI change can leave the framebuffer dimensions unchanged.
    _update_imgui_scale(*imgui);
    m_gcode_viewer.set_scale(get_scale());
    imgui->new_frame();

    if (m_picking_enabled) {
        if (m_rectangle_selection.is_dragging())
            // picking pass using rectangle selection
            _rectangular_selection_picking_pass();
        // BBS: enable picking when no volumes for partplate logic
        // else if (!m_volumes.empty())
        else {
            // regular picking pass
            _picking_pass();

#if ENABLE_RAYCAST_PICKING_DEBUG
            ImGuiWrapper& imgui = *wxGetApp().imgui();
            imgui.begin(std::string("Hit result"), ImGuiWindowFlags_AlwaysAutoResize);
            imgui.text("Picking disabled");
            imgui.end();
#endif // ENABLE_RAYCAST_PICKING_DEBUG
        }
    }

    glsafe(::glViewport(viewport[0], viewport[1], viewport[2], viewport[3]));
    EPickingEffect picking_effect = wxGetApp().get_picking_effect();
    if (EPickingEffect::Disabled != picking_effect) {
        if (!ogl_manager.are_framebuffers_supported()) {
            picking_effect = EPickingEffect::StencilOutline; // use stencil outline as framebuffer not supported yet.
        }
    }

    const bool off_screen_rendering_enabled = ogl_manager.is_fxaa_enabled();

    if (m_picking_enabled && EPickingEffect::Silhouette == picking_effect) {
        _render_silhouette_effect();
    }

    std::string write_to_framebuffer_name{};
    if (off_screen_rendering_enabled) {
        write_to_framebuffer_name = "mainframe";
        OpenGLManager::FrameBufferModifier main_frame(ogl_manager, write_to_framebuffer_name, ogl_manager.get_msaa_type());
    } else {
        write_to_framebuffer_name = OpenGLManager::s_back_frame;
        OpenGLManager::FrameBufferModifier main_frame(ogl_manager, write_to_framebuffer_name);
    }

    // draw scene
    glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));
    _render_background();

    // BBS add partplater rendering logic
    bool                   only_current = false, only_body = false, show_axes = true, no_partplate = false;
    bool                   show_grid  = true;
    // Logical exit can wait for annotation publication with the painter Off.
    // The ordinary scene already owns the model, bed and plate display.
    const auto* displayed_gizmo = m_gizmos.get_current();
    const GLGizmosManager::EType gizmo_type = displayed_gizmo && displayed_gizmo->get_state() == GLGizmoBase::On ?
        m_gizmos.get_current_type() : GLGizmosManager::Undefined;
    if (!m_main_toolbar.is_enabled()) {
        // only_body = true;
        only_current = true;
    } else if ((gizmo_type == GLGizmosManager::FdmSupports) || (gizmo_type == GLGizmosManager::Seam) ||
               (gizmo_type == GLGizmosManager::MmuSegmentation) || (gizmo_type == GLGizmosManager::FuzzySkin) || (gizmo_type == GLGizmosManager::SimplePaint))
        no_partplate = true;
    else if (gizmo_type == GLGizmosManager::BrimEars && !camera.is_looking_downward())
        show_grid = false;

    /* view3D render*/
    const bool prepare_bed_visible = !is_capture_mode && m_canvas_type == ECanvasType::CanvasView3D && !no_partplate;
    const bool preview_bed_visible = !is_capture_mode && preview_canvas && m_render_preview && m_gcode_viewer.get_show_bed();
    // The drop shadow belongs to the background, behind the plate rim and all scene geometry.
    if ((prepare_bed_visible || preview_bed_visible) && camera.is_looking_downward())
        m_bed.render_shadow(*this, camera.get_view_matrix(), camera.get_projection_matrix());

    if (preview_canvas && !is_capture_mode) {
        _render_printer_preset_and_obj_list();
        m_preview_legend_bottom = wxGetApp().plater()->get_notification_manager()->render_notifications(*this, get_overlay_window_width());
    }

    int hover_id = (m_hover_plate_idxs.size() > 0) ? m_hover_plate_idxs.front() : -1;
    if (m_canvas_type == ECanvasType::CanvasView3D) {
        // BBS: add outline logic
        _render_objects(GLVolumeCollection::ERenderType::Opaque, !m_gizmos.is_running());
        _render_sla_slices();
        _render_selection();
        if (prepare_bed_visible) {
            _render_bed(camera.get_view_matrix(), camera.get_projection_matrix(), !camera.is_looking_downward(), show_axes);
            _render_platelist(camera.get_view_matrix(), camera.get_projection_matrix(), !camera.is_looking_downward(), only_current,
                              only_body, hover_id, true, show_grid);
        }
        _render_objects(GLVolumeCollection::ERenderType::Transparent, !m_gizmos.is_running());

        // render clone preview at last, because the clone preview is rendered by Transparent
        if (m_extra_render_callbacks[static_cast<size_t>(ERenderEvent::ObjectCloneOptions)] ||
            (m_extra_render_callbacks[static_cast<size_t>(ERenderEvent::FillBedOptions)] && get_arrange_settings().checkerboard_layout)) {
            m_selection.render_clone_shells();
        }
        if (!is_capture_mode)
            _render_cliper(cnv_size.get_width(), cnv_size.get_height());
    }
    /* preview render */
    else if (m_canvas_type == ECanvasType::CanvasPreview && m_render_preview) {
        _render_objects(GLVolumeCollection::ERenderType::Opaque, !m_gizmos.is_running());
        _render_sla_slices();
        _render_selection();
        if (preview_bed_visible) {
            _render_bed(camera.get_view_matrix(), camera.get_projection_matrix(), !camera.is_looking_downward(), show_axes);
            _render_platelist(camera.get_view_matrix(), camera.get_projection_matrix(), !camera.is_looking_downward(), only_current,
                              true, hover_id, true);
        }
        _render_gcode(cnv_size.get_width(), cnv_size.get_height());
    }
    /* assemble render*/
    else if (m_canvas_type == ECanvasType::CanvasAssembleView) {
        // BBS: add outline logic
        _render_objects(GLVolumeCollection::ERenderType::Opaque, !m_gizmos.is_running());
        //_render_bed(camera.get_view_matrix(), camera.get_projection_matrix(), !camera.is_looking_downward(), show_axes);
        _render_plane();
        // BBS: add outline logic insteadof selection under assemble view
        //_render_selection();
        //  BBS: add outline logic
        _render_objects(GLVolumeCollection::ERenderType::Transparent, !m_gizmos.is_running());
    }

    if (m_picking_enabled && EPickingEffect::Silhouette == picking_effect) {
        _composite_silhouette_effect();
    }

    _render_sequential_clearance();
#if ENABLE_RENDER_SELECTION_CENTER
    _render_selection_center();
#endif // ENABLE_RENDER_SELECTION_CENTER

    // sidebar hints need to be rendered before the gizmos because the depth buffer
    // could be invalidated by the following gizmo render methods
    _render_selection_sidebar_hints();

    // Gizmo rendering, overlay drawing and mouse input use the same workspace
    // coordinates. Only the scene and its framebuffer extend under the sidebar.
    if (underlay_width > 0) {
        camera.set_viewport(0, 0, workspace_width, workspace_height);
        camera.apply_viewport();
        camera.apply_projection(-half_width, half_width, -half_height, half_height,
                                camera.get_near_z(), camera.get_far_z());
    }
    _render_current_gizmo();

    if (underlay_width > 0)
        glsafe(::glViewport(viewport[0], viewport[1], viewport[2], viewport[3]));
    _rebuild_postprocessing_pipeline(ogl_manager, write_to_framebuffer_name, OpenGLManager::s_back_frame, viewport[2], viewport[3]);
    if (underlay_width > 0)
        camera.apply_viewport();

#if ENABLE_RAYCAST_PICKING_DEBUG
    if (m_picking_enabled && !m_mouse.dragging && !m_gizmos.is_dragging() && !m_rectangle_selection.is_dragging())
        m_scene_raycaster.render_hit(camera);
#endif // ENABLE_RAYCAST_PICKING_DEBUG

#if ENABLE_SHOW_CAMERA_TARGET
    _render_camera_target();
#endif // ENABLE_SHOW_CAMERA_TARGET

    if (m_picking_enabled && m_rectangle_selection.is_dragging())
        m_rectangle_selection.render(*this);

    auto* notifications = wxGetApp().plater()->get_notification_manager();
    std::optional<NotificationManager::PrepareNotificationLayout> prepare_notification_layout;
    // draw overlays
    if (!is_capture_mode) {
        if (wxGetApp().easy_mode()) {
            _render_overlays_easymode();
        } else {
            if (m_canvas_type == ECanvasType::CanvasView3D && m_main_toolbar.is_enabled() && wxGetApp().plater()->is_sidebar_enabled()) {
                const float printer_panel_top = get_prepare_toolbar_inset() + GLToolbar::Prepare_Height * get_scale();
                prepare_notification_layout = notifications->layout_prepare_notifications(*this, get_overlay_window_width(), printer_panel_top);
            }
            _render_overlays(prepare_notification_layout ? prepare_notification_layout->printer_panel_bottom : -1.0f);
        }
        if (scene_painter && scene_painter->gpu_paint_commit_hint_visible() && !wxIsBusy())
            draw_paint_commit_hint(float(workspace_width), float(workspace_height));
    }
        

    if (wxGetApp().plater()->is_render_statistic_dialog_visible()
#if 0	
	|| wxGetApp().app_config->get_bool("lod_debug")
#endif
    ) {
        // ImGui::ShowMetricsWindow();

        ImGuiWrapper& imgui = *wxGetApp().imgui();
        imgui.begin(std::string("Render statistics"),
                    ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse);
        imgui.text("FPS (SwapBuffers() calls per second):");
        ImGui::SameLine();
        imgui.text(std::to_string(m_render_stats.get_fps_and_reset_if_needed()));
        ImGui::Separator();
        imgui.text("Compressed textures:");
        ImGui::SameLine();
        imgui.text(OpenGLManager::are_compressed_textures_supported() ? "supported" : "not supported");
        imgui.text("Max texture size:");
        ImGui::SameLine();
        imgui.text(std::to_string(OpenGLManager::get_gl_info().get_max_tex_size()));
        imgui.end();
    }

#if ENABLE_PROJECT_DIRTY_STATE_DEBUG_WINDOW
    if (wxGetApp().is_editor() && wxGetApp().plater()->is_view3D_shown())
        wxGetApp().plater()->render_project_state_debug_window();
#endif // ENABLE_PROJECT_DIRTY_STATE_DEBUG_WINDOW

#if ENABLE_CAMERA_STATISTICS
    camera.debug_render();
#endif // ENABLE_CAMERA_STATISTICS

#if ENABLE_IMGUI_STYLE_EDITOR
    if (wxGetApp().get_mode() == ConfigOptionMode::comDevelop)
        _render_style_editor();
#endif

    std::string tooltip;

    // Negative coordinate means out of the window, likely because the window was deactivated.
    // In that case the tooltip should be hidden.
    if (m_mouse.position.x() >= 0. && m_mouse.position.y() >= 0.) {
        if (tooltip.empty())
            tooltip = m_layers_editing.get_tooltip(*this);

        if (tooltip.empty())
            tooltip = m_gizmos.get_tooltip();

        // if (tooltip.empty())
        //     tooltip = m_main_toolbar.get_tooltip();
        if (wxGetApp().easy_mode() && m_canvas_type != ECanvasType::CanvasAssembleView) {
            if (tooltip.empty())
                tooltip = m_easymode_main_toolbar.get_tooltip();
            if (tooltip.empty() && !m_selection.is_empty())
                tooltip = m_object_manipulate_toolbar.get_tooltip();
        } else {
            if (tooltip.empty())
                tooltip = m_main_toolbar.get_tooltip();
            if (tooltip.empty())
                tooltip = wxGetApp().plater()->get_process_toolbar().get_tooltip();
        }

        // BBS: GUI refactor: GLToolbar
        if (tooltip.empty())
            tooltip = m_assemble_view_toolbar.get_tooltip();


        // if (tooltip.empty())
        //     tooltip = wxGetApp().plater()->get_process_toolbar().get_tooltip();

        // BBS
#if 0
	    if (tooltip.empty())
            tooltip = wxGetApp().plater()->get_view_toolbar().get_tooltip();
#endif
    }

    m_tooltip.set_text(tooltip);
    if (m_tooltip_enabled)
        m_tooltip.render(m_mouse.position, *this);

    wxGetApp().plater()->get_mouse3d_controller().render_settings_dialog(*this);

    if (m_canvas_type != ECanvasType::CanvasAssembleView && !is_capture_mode) {
        if (!preview_canvas)
            notifications->render_notifications(*this, get_overlay_window_width(), prepare_notification_layout ? &*prepare_notification_layout : nullptr);
        if (wxGetApp().is_editor())
            _render_ai_chat_toggle();
        wxGetApp().plater()->get_dailytips()->render();
    }
    auto* imgui_overlay = wxGetApp().imgui();
    if (!imgui_overlay->glass_windows().empty()) {
        const GLboolean depth_enabled = ::glIsEnabled(GL_DEPTH_TEST);
        glsafe(::glDisable(GL_DEPTH_TEST));
        const float canvas_height = float(get_canvas_size().get_height());
        for (const auto& glass : imgui_overlay->glass_windows()) {
            const ImGuiWindow* window = ImGui::FindWindowByID(glass.id);
            if (!window || !window->Active || window->Hidden)
                continue;

            const ImRect* clip = (window->Flags & ImGuiWindowFlags_ChildWindow) ? &window->OuterRectClipped : nullptr;
            m_main_toolbar.render_glass(*this, window->Pos.x, canvas_height - window->Pos.y - window->Size.y,
                                        window->Size.x, window->Size.y,
                                        Vec4f(glass.tint.x, glass.tint.y, glass.tint.z, glass.tint.w), clip);
        }
        if (depth_enabled) glsafe(::glEnable(GL_DEPTH_TEST));
    }
    imgui_overlay->render();
    canvas_modal_filter.update(*this);
    if (const int delay = ImGui::GetCurrentContext()->ToolPopupShadowRefreshDelay)
        schedule_extra_frame(delay);

    // Assembly toolbar glyphs are the last visible overlay. The assembly editor
    // queues ImGui windows during _render_overlays(), and those windows are only
    // submitted by imgui()->render() above; drawing earlier is not guaranteed to
    // survive the final composition.
    if (m_canvas_type == ECanvasType::CanvasAssembleView && m_main_toolbar.is_enabled() &&
        (!m_assembly_steps || !m_assembly_steps->is_play_or_export_mode())) {
        const GLToolbar::Layout layout = m_main_toolbar.get_layout();
        const bool transform_selection_enabled = !m_assembly_steps ||
            m_assembly_steps->can_transform_current_selection();
        m_gizmos.render_assembly_toolbar_icons(layout.left, layout.top,
                                               layout.border * layout.scale,
                                               layout.gap_size * layout.scale,
                                               layout.icons_size * layout.scale,
                                               transform_selection_enabled);
    }

    // Export readback must run after the 3D scene and ImGui annotations have
    // reached the current framebuffer, but before SwapBuffers replaces it.
    if (m_canvas_type == ECanvasType::CanvasAssembleView && m_assembly_steps) {
        m_assembly_steps->process_video_capture_per_frame();
        m_assembly_steps->process_assembly_pdf_capture();
    }

    // A palette remap destroys the old selectors before the replacement
    // display is ready. Draw into the back buffer to advance imports and GL
    // fences, but keep the last complete frame on screen until handoff.
    if (!is_capture_mode && m_canvas_type == ECanvasType::CanvasView3D &&
        m_gizmos.get_current_type() == GLGizmosManager::MmuSegmentation) {
        const auto* mmu = dynamic_cast<const GLGizmoMmuSegmentation*>(m_gizmos.get_current());
        if (mmu && mmu->hold_filament_remap_frame()) {
            ::glFlush();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_filament_display result=held frame_serial=" << m_paint_scene_frame_serial
                    << " applying=" << mmu->is_applying_filament_remap();
            });
            return;
        }
    }

    if (Test::enable_test && m_gpu_paint_test_frame_capture) {
        // Consume before invocation so a failed test read cannot retain a callback.
        auto capture = std::move(m_gpu_paint_test_frame_capture);
        m_gpu_paint_test_frame_capture = {};
        capture(m_paint_scene_frame_serial);
    }

    {
        const PaintProfiling::GuiWaitScope paint_wait_scope("swap_buffers");
        bool scene_handoff_waiting = scene_painter && scene_painter->gpu_paint_scene_handoff_pending();
        if (!scene_handoff_waiting && m_paint_scene_frame_active) {
            // Deactivation clears the manager's current gizmo before the
            // retained painter finishes waiting for its ordinary Scene frame.
            // Keep presentation diagnostics alive through that Off transition.
            for (const auto type : {GLGizmosManager::MmuSegmentation, GLGizmosManager::FdmSupports,
                    GLGizmosManager::Seam, GLGizmosManager::FuzzySkin, GLGizmosManager::SimplePaint}) {
                const auto* waiting_painter = dynamic_cast<const GLGizmoPainterBase*>(m_gizmos.get_gizmo(type));
                if (waiting_painter && waiting_painter->gpu_paint_scene_handoff_pending()) {
                    scene_handoff_waiting = true;
                    break;
                }
            }
        }
        const uint64_t swap_started_us = scene_handoff_waiting ? PaintProfiling::timestamp_us() : 0u;
        clear_outside_window_corners();
        const bool presented = m_canvas->SwapBuffers();
        if (presented && !is_capture_mode)
            m_has_presented_frame = true;
        if (Test::enable_test && gpu_paint_test_body_capture_armed(GpuPaintRenderConsumer::Painter)) {
            m_gpu_paint_test_last_swap = {m_paint_scene_frame_serial,
                m_gpu_paint_test_painter_frame_active ? GpuPaintRenderConsumer::Painter : GpuPaintRenderConsumer::Scene,
                true, presented, m_paint_scene_frame_active};
        }
        const bool page_frame_complete = gpu_paint_page_scene_frame_complete(*this);
        const bool complete_scene_presented = presented && m_paint_scene_frame_active &&
            !m_paint_scene_frame_pending && page_frame_complete;
        if (presented && m_paint_scene_frame_active && !scene_handoff_waiting &&
            (complete_scene_presented || m_paint_scene_base_only || m_paint_scene_display_limited))
            notifications->update_paint_display(*this, m_paint_scene_base_only, m_paint_scene_display_limited);
        if (complete_scene_presented) {
            ++m_paint_scene_present_count;
            m_paint_scene_presented_frame_serial = m_paint_scene_frame_serial;
        }
        if (scene_handoff_waiting) {
            const uint64_t now_us = PaintProfiling::timestamp_us();
            const unsigned int conditions = (presented ? 1u : 0u) |
                (m_paint_scene_frame_active ? 2u : 0u) |
                (m_paint_scene_frame_pending ? 4u : 0u) |
                (page_frame_complete ? 8u : 0u);
            if (m_paint_scene_gate_log_us == 0u ||
                conditions != m_paint_scene_gate_log_conditions ||
                now_us - m_paint_scene_gate_log_us >= 1000000u) {
                m_paint_scene_gate_log_us = now_us;
                m_paint_scene_gate_log_conditions = conditions;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_scene_presentation"
                        << " result=" << (complete_scene_presented ? "complete" : "waiting")
                        << " reason=" << (!presented ? "swap_failed" :
                            !m_paint_scene_frame_active ? "scene_inactive" :
                            m_paint_scene_frame_pending ? "volume_pending" :
                            !page_frame_complete ? "page_frame_proof" : "none")
                        << " frame_serial=" << m_paint_scene_frame_serial
                        << " presented_frame_serial=" << m_paint_scene_presented_frame_serial
                        << " presented=" << PaintProfiling::bool_flag(presented)
                        << " frame_active=" << PaintProfiling::bool_flag(m_paint_scene_frame_active)
                        << " frame_pending=" << PaintProfiling::bool_flag(m_paint_scene_frame_pending)
                        << " page_frame_complete=" << PaintProfiling::bool_flag(page_frame_complete)
                        << " present_count=" << m_paint_scene_present_count
                        << " swap_us=" << now_us - swap_started_us;
                });
            }
        } else {
            m_paint_scene_gate_log_us = 0u;
        }
    }
    if (m_paint_drain_display_stroke != 0u) {
        m_paint_drain_last_present_us = PaintProfiling::timestamp_us();
        m_paint_drain_input_refresh = false;
        ++m_paint_drain_present_count;
    }
    report_lod_render_diagnostics(static_cast<int>(m_canvas_type));
    report_gui_open_first_render(this);
    m_render_stats.increment_fps_counter();

    Test::EVENT_SPREAD("canvas_render_finished");
}

bool gpu_paint_test_image_bytes(int width, int height, uint64_t& bytes) noexcept
{
    bytes = 0u;
    if (width <= 0 || height <= 0 || width > 8192 || height > 8192) return false;
    const uint64_t count = uint64_t(width) * uint64_t(height);
    if (count > (kGpuPaintTestImageCap - 96u) / 12u) return false;
    bytes = count * 12u + 96u;
    return true;
}

bool gpu_paint_test_read_frame(float* depth, unsigned char* rgba, size_t count,
    int width, int height, GpuPaintTestDepthReadback& state) noexcept
{
    state = {};
    uint64_t bytes = 0u;
    if (!depth || !gpu_paint_test_image_bytes(width, height, bytes) || count != size_t(width) * height) {
        state.reason = "image_budget_or_dimensions"; return false;
    }
    if (!GLAD_GL_VERSION_3_0 || !glBindFramebuffer || !glCheckFramebufferStatus ||
        !glGetFramebufferAttachmentParameteriv || !glBindRenderbuffer || !glGetRenderbufferParameteriv) {
        state.reason = "framebuffer_api_unavailable"; return false;
    }
    state.prior_error = ::glGetError();
    if (state.prior_error) { state.reason = "preexisting_gl_error"; return false; }
    ::glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &state.draw_fbo);
    ::glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &state.read_fbo);
    state.prior_read_fbo = state.read_fbo;
    if (state.draw_fbo == 0) {
        GLboolean double_buffer = GL_FALSE; ::glGetBooleanv(GL_DOUBLEBUFFER, &double_buffer);
        state.actual_double_buffer = double_buffer == GL_TRUE;
    }
    ::glGetIntegerv(GL_VIEWPORT, state.viewport.data());
    ::glGetIntegerv(GL_SAMPLE_BUFFERS, &state.sample_buffers);
    ::glGetIntegerv(GL_SAMPLES, &state.samples);
    ::glGetIntegerv(GL_DEPTH_BITS, &state.depth_bits);
    ::glGetDoublev(GL_DEPTH_RANGE, state.depth_range.data());
    ::glGetDoublev(GL_DEPTH_CLEAR_VALUE, &state.clear_depth);
    ::glGetIntegerv(GL_DEPTH_FUNC, &state.depth_func);
    GLboolean write = GL_FALSE; ::glGetBooleanv(GL_DEPTH_WRITEMASK, &write);
    state.depth_write = write == GL_TRUE; state.depth_test = ::glIsEnabled(GL_DEPTH_TEST) == GL_TRUE;
    state.polygon_offset = ::glIsEnabled(GL_POLYGON_OFFSET_FILL) == GL_TRUE;
    state.scissor = ::glIsEnabled(GL_SCISSOR_TEST) == GL_TRUE;
    ::glGetIntegerv(GL_SCISSOR_BOX, state.scissor_box.data());
    ::glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &state.offset_factor);
    ::glGetFloatv(GL_POLYGON_OFFSET_UNITS, &state.offset_units);
    if (state.sample_buffers == 0 && state.samples == 0) {
        state.resolve = "direct_single_sample_depth_f32_v1";
    } else if (state.draw_fbo == 0 && state.sample_buffers == 1 && state.samples > 0) {
        // Default depth resolution is implementation-defined; never invoke product resolve.
        state.resolve = "default_framebuffer_implementation_resolved_depth_f32_v1";
    } else { state.reason = "multisample_unavailable"; return false; }
    if (state.viewport != std::array<int,4>{{0,0,width,height}}) { state.reason = "viewport_mismatch"; return false; }
    state.framebuffer_complete = ::glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (!state.framebuffer_complete || state.depth_bits <= 0) {
        state.reason = "depth_attachment_unavailable"; return false;
    }
    state.depth_width = width; state.depth_height = height;
    if (state.draw_fbo != 0) {
        ::glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &state.attachment_type);
        ::glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &state.attachment_name);
        if (state.attachment_type != GL_RENDERBUFFER || state.attachment_name == 0) {
            state.reason = "unsupported_depth_attachment"; return false;
        }
        GLint old_renderbuffer = 0, attachment_samples = 0;
        ::glGetIntegerv(GL_RENDERBUFFER_BINDING, &old_renderbuffer);
        ::glBindRenderbuffer(GL_RENDERBUFFER, GLuint(state.attachment_name));
        ::glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FORMAT, &state.depth_format);
        ::glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &state.depth_width);
        ::glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &state.depth_height);
        ::glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &attachment_samples);
        ::glBindRenderbuffer(GL_RENDERBUFFER, GLuint(old_renderbuffer));
        if (state.depth_width != width || state.depth_height != height || attachment_samples != 0) {
            state.reason = "depth_storage_mismatch"; return false;
        }
    }
    GLint pack_buffer = 0, alignment = 0, row_length = 0, skip_rows = 0, skip_pixels = 0, swap = 0;
    ::glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
    ::glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
    ::glGetIntegerv(GL_PACK_ROW_LENGTH, &row_length);
    ::glGetIntegerv(GL_PACK_SKIP_ROWS, &skip_rows);
    ::glGetIntegerv(GL_PACK_SKIP_PIXELS, &skip_pixels);
    ::glGetIntegerv(GL_PACK_SWAP_BYTES, &swap);
    state.read_error = ::glGetError();
    if (state.read_error) { state.reason = "state_query_error"; return false; }
    if (pack_buffer || row_length || skip_rows || skip_pixels || swap) {
        state.reason = "unsupported_pack_or_pbo"; return false;
    }
    struct Restore {
        bool color = false; GLint source_buffer = 0, read_fbo, alignment;
        ~Restore() noexcept {
            if (color) ::glReadBuffer(GLenum(source_buffer));
            ::glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(read_fbo));
            ::glPixelStorei(GL_PACK_ALIGNMENT, alignment);
        }
    } restore {false, 0, state.prior_read_fbo, alignment};
    ::glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(state.draw_fbo));
    state.read_error = ::glGetError();
    if (state.read_error) { state.reason = "capture_read_binding_error"; return false; }
    ::glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &state.actual_capture_read_fbo);
    if (rgba) ::glGetIntegerv(GL_READ_BUFFER, &restore.source_buffer);
    state.read_error = ::glGetError();
    if (state.read_error || state.actual_capture_read_fbo != state.draw_fbo) {
        state.reason = "capture_read_binding_error"; return false;
    }
    restore.color = rgba != nullptr;
    ::glPixelStorei(GL_PACK_ALIGNMENT, 1);
    ::glReadPixels(0,0,width,height,GL_DEPTH_COMPONENT,GL_FLOAT,depth);
    if (rgba) {
        state.actual_color_read_buffer = state.draw_fbo ? GL_COLOR_ATTACHMENT0 :
            (state.actual_double_buffer ? GL_BACK : GL_FRONT);
        ::glReadBuffer(GLenum(state.actual_color_read_buffer));
        ::glReadPixels(0,0,width,height,GL_RGBA,GL_UNSIGNED_BYTE,rgba);
    }
    state.read_error = ::glGetError();
    if (state.read_error) { state.reason = "readback_gl_error"; return false; }
    for (size_t i = 0; i < count; ++i)
        if (!std::isfinite(depth[i]) || depth[i] < 0.f || depth[i] > 1.f) {
            state.reason = "invalid_depth_pixels"; return false;
        }
    state.reason = "available";
    return true;
}

bool GLCanvas3D::gpu_paint_test_capture_body(GpuPaintTestBodyCapture capture, GpuPaintRenderConsumer consumer)
{
    if (!Test::enable_test ||
        (consumer!=GpuPaintRenderConsumer::Scene && consumer!=GpuPaintRenderConsumer::Painter) ||
        (capture && (m_in_render || m_gpu_paint_test_body_capture || m_gpu_paint_test_frame_capture))) return false;
    m_gpu_paint_test_body_consumer = capture ? consumer : GpuPaintRenderConsumer::Scene;
    m_gpu_paint_test_last_swap = {};
    m_gpu_paint_test_body_capture = std::move(capture);
    return true;
}

void GLCanvas3D::gpu_paint_test_observe_body(const GLVolume& volume, const GpuPaintTestBodyRender& body,
    const Transform3d& view, const Transform3d& projection, const std::array<float,2>& z_range,
    const std::array<double,4>& clipping) noexcept
{
    if (!Test::enable_test || !m_in_render || !m_gpu_paint_test_body_capture ||
        body.consumer!=m_gpu_paint_test_body_consumer) return;
    const bool actual_consumer = body.consumer==GpuPaintRenderConsumer::Scene ? m_paint_scene_frame_active :
        body.consumer==GpuPaintRenderConsumer::Painter && m_gpu_paint_test_painter_frame_active;
    if (!actual_consumer) return;
    try { m_gpu_paint_test_body_capture(volume, body, view, projection, z_range, clipping); }
    catch (...) { /* Observation cannot alter an already completed body or its fallback. */ }
}

void GLCanvas3D::gpu_paint_test_capture_frame(std::function<void(uint64_t)> capture)
{
    if (!Test::enable_test) return;
    m_gpu_paint_test_frame_capture = std::move(capture);
}

void GLCanvas3D::render_on_image(wxImage& image)
{
    render();

    int width, height;
    m_canvas->GetClientSize(&width, &height);

    unsigned char* _pixels = new unsigned char[width * height * 4];
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, _pixels);

    image               = wxImage(width, height);
    unsigned char* data = image.GetData();

    int i = 0;
    for (int y = height - 1; y >= 0; y--) {
        for (int x = 0; x < width; x++) {
            int index = (y * width + x) * 4;
            data[i++] = _pixels[index];
            data[i++] = _pixels[index + 1];
            data[i++] = _pixels[index + 2];
        }
    }

    // image.SaveFile("F:/c3d/picture.png", wxBITMAP_TYPE_PNG);
}

void GLCanvas3D::render_thumbnail(ThumbnailData&          thumbnail_data,
                                  unsigned int            w,
                                  unsigned int            h,
                                  const ThumbnailsParams& thumbnail_params,
                                  Camera::EType           camera_type,
                                  bool                    use_top_view,
                                  bool                    for_picking,
                                  bool                    ban_light,
                                  const std::string&      view_type)
{
    render_thumbnail(thumbnail_data, w, h, thumbnail_params, m_volumes, camera_type, use_top_view, for_picking, ban_light, view_type);
}

void GLCanvas3D::render_thumbnail(ThumbnailData&            thumbnail_data,
                                  unsigned int              w,
                                  unsigned int              h,
                                  const ThumbnailsParams&   thumbnail_params,
                                  const GLVolumeCollection& volumes,
                                  Camera::EType             camera_type,
                                  bool                      use_top_view,
                                  bool                      for_picking,
                                  bool                      ban_light,
                                  const std::string&        view_type)
{
    if (!_set_current()) {
        BOOST_LOG_TRIVIAL(error) << "render_thumbnail: failed to set the OpenGL context";
        thumbnail_data.reset();
        return;
    }

    GLShaderProgram* shader = nullptr;
    if (for_picking)
        shader = wxGetApp().get_shader("flat");
    else
        shader = wxGetApp().get_shader("thumbnail");
    ModelObjectPtrs&       model_objects = GUI::wxGetApp().model().objects;
    std::vector<ColorRGBA> colors        = ::get_extruders_colors();
    switch (OpenGLManager::get_framebuffers_type()) {
    case OpenGLManager::EFramebufferType::Arb: {
        render_thumbnail_framebuffer(thumbnail_data, w, h, thumbnail_params, wxGetApp().plater()->get_partplate_list(), model_objects,
                                     volumes, colors, shader, camera_type, use_top_view, for_picking, ban_light, view_type, this);
        break;
    }
    case OpenGLManager::EFramebufferType::Ext: {
        render_thumbnail_framebuffer_ext(thumbnail_data, w, h, thumbnail_params, wxGetApp().plater()->get_partplate_list(), model_objects,
                                         volumes, colors, shader, camera_type, use_top_view, for_picking, ban_light, view_type, this);
        break;
    }
    default: {
        render_thumbnail_legacy(thumbnail_data, w, h, thumbnail_params, wxGetApp().plater()->get_partplate_list(), model_objects, volumes,
                                colors, shader, camera_type, view_type, this);
        break;
    }
    }
}

void GLCanvas3D::render_calibration_thumbnail(ThumbnailData&          thumbnail_data,
                                              unsigned int            w,
                                              unsigned int            h,
                                              const ThumbnailsParams& thumbnail_params)
{
    // load current plate gcode
    m_gcode_viewer.render_calibration_thumbnail(thumbnail_data, w, h, thumbnail_params, wxGetApp().plater()->get_partplate_list(),
                                                wxGetApp().get_opengl_manager());
}

// BBS
void GLCanvas3D::select_curr_plate_all()
{
    m_selection.add_curr_plate();
    m_dirty = true;
}

void GLCanvas3D::select_object_from_idx(std::vector<int>& object_idxs)
{
    m_selection.add_object_from_idx(object_idxs);
    m_dirty = true;
}

// BBS
void GLCanvas3D::remove_curr_plate_all()
{
    m_selection.remove_curr_plate();
    m_dirty = true;
}

void GLCanvas3D::update_plate_thumbnails(bool force)
{
    if (force) {
        bool state                           = m_sel_plate_toolbar.is_render_finish;
        m_sel_plate_toolbar.is_render_finish = false;
        _update_imgui_select_plate_toolbar();
        m_sel_plate_toolbar.is_render_finish = state;
    } else {
        _update_imgui_select_plate_toolbar();
    }
}

void GLCanvas3D::select_all()
{
    m_selection.add_all();
    m_dirty = true;
}

void GLCanvas3D::deselect_all()
{
    m_zoom_plate_id = {};
    m_camera_transition.reset();
    m_selection.remove_all();
    // BBS
    // wxGetApp().obj_manipul()->set_dirty();
    update_gizmo_after_selection_cleared(m_gizmos);
    m_gizmos.update_data();
    post_event(SimpleEvent(EVT_GLCANVAS_OBJECT_SELECT));
}

void GLCanvas3D::exit_gizmo(bool allow_deferred_deactivation)
{
    if (m_gizmos.get_current_type() != GLGizmosManager::Undefined) {
        m_gizmos.reset_all_states(allow_deferred_deactivation);
        m_gizmos.update_data();
    }
}

void GLCanvas3D::set_selected_visible(bool visible)
{
    for (unsigned int i : m_selection.get_volume_idxs()) {
        GLVolume* volume = const_cast<GLVolume*>(m_selection.get_volume(i));
        volume->visible  = visible;
        volume->color.a(visible ? 1.f : GLVolume::MODEL_HIDDEN_COL.a());
        volume->render_color.a(volume->color.a());
        volume->force_native_color = !visible;
    }
}

void GLCanvas3D::set_type(ECanvasType type)
{
    if (m_canvas_type == type)
        return;

    m_canvas_type = type;
    if (m_canvas_type == ECanvasType::CanvasAssembleView)
        _ensure_assembly_steps();
}

void GLCanvas3D::seed_assembly_steps_from_step_import_tree(const std::vector<StepImportTreeNode>& step_nodes,
                                                           const std::string& source_path)
{
    if (m_model == nullptr || step_nodes.empty())
        return;

    _ensure_assembly_steps();
    m_assembly_steps->set_input(wxGetApp().imgui(), m_model, &get_camera(), &m_selection, &m_volumes,
                                m_gizmos.get_current_type() != GLGizmosManager::Undefined);
    m_assembly_steps->create_assembly_steps_from_step_import_tree(step_nodes, source_path);
    m_assembly_steps->save_assembly_steps_json_to_model();
    m_assembly_steps->clear_last_recorded_volumes_guid();
    set_as_dirty();
}

void GLCanvas3D::active_view()
{
    if (m_canvas_type != ECanvasType::CanvasAssembleView || m_model == nullptr)
        return;

    _ensure_assembly_steps();
    m_assembly_steps->set_input(wxGetApp().imgui(), m_model, &wxGetApp().plater()->get_camera(), &m_selection, &m_volumes,
                                m_gizmos.get_current_type() != GLGizmosManager::Undefined);
    m_assembly_steps->deal_once_when_enter_assembly_view();
    set_as_dirty();
}

void GLCanvas3D::_ensure_assembly_steps()
{
    if (m_assembly_steps)
        return;

    m_assembly_steps = std::make_unique<AssemblyStepsUtils>();
    m_assembly_steps->set_commond_callback([this](std::string command) {
        const size_t separator = command.find(':');
        const std::string cmd = command.substr(0, separator);
        const std::string argument = separator == std::string::npos ? std::string() : command.substr(separator + 1);

        if (cmd == "dirty") {
            m_dirty = true;
        } else if (cmd == "reset_explosion_ratio") {
            reset_explosion_ratio();
        } else if (cmd == "request_extra_frame") {
            // Creality's idle loop returns before checking the extra-frame flag
            // when the canvas is not dirty. Wake the render loop explicitly so
            // PDF/Markdown capture can advance even while the mouse is idle.
            m_dirty = true;
            request_extra_frame();
        } else if (cmd == "exit_gizmo") {
            m_gizmos.reset_all_states();
            m_gizmos.update_data();
        } else if (cmd == "reset_cursor") {
            set_cursor(ECursorType::Standard);
        } else if (cmd == "zoom_to_volumes") {
            zoom_to_volumes();
            m_dirty = true;
            request_extra_frame();
        } else if (cmd == "update_gizmos_on_off_state") {
            update_gizmos_on_off_state();
        } else if (cmd == "deselect_all") {
            deselect_all();
            m_dirty = true;
        } else if (cmd == "return_to_3d_view") {
            if (wxGetApp().plater())
                wxGetApp().plater()->select_view_3D("3D");
            m_dirty = true;
        } else if (cmd == "set_cursor") {
            ECursorType cursor = ECursorType::Standard;
            if (argument == "Hand")
                cursor = ECursorType::Hand;
            else if (argument == "Move")
                cursor = ECursorType::Move;
            else if (argument == "ResizeNWSE")
                cursor = ECursorType::ResizeNWSE;
            else if (argument == "ResizeNESW")
                cursor = ECursorType::ResizeNESW;
            else if (argument == "Cross")
                cursor = ECursorType::Cross;
            set_cursor(cursor);
        }
    });
}
bool GLCanvas3D::can_add_selected_to_assembly_step() const
{
    return m_canvas_type == ECanvasType::CanvasAssembleView && m_assembly_steps &&
           m_assembly_steps->can_add_selected_to_assembly_step();
}

bool GLCanvas3D::can_add_selected_to_current_assembly_step() const
{
    return m_canvas_type == ECanvasType::CanvasAssembleView && m_assembly_steps &&
           m_assembly_steps->can_add_selected_to_current_assembly_step();
}

std::vector<std::pair<int, std::string>> GLCanvas3D::assembly_step_choices() const
{
    return m_assembly_steps ? m_assembly_steps->assembly_step_choices() : std::vector<std::pair<int, std::string>>{};
}


void GLCanvas3D::add_selected_to_new_assembly_step()
{
    if (m_assembly_steps) {
        m_assembly_steps->add_selected_to_new_assembly_step();
        set_as_dirty();
    }
}

void GLCanvas3D::add_selected_to_current_assembly_step()
{
    if (m_assembly_steps) {
        m_assembly_steps->add_selected_to_current_assembly_step();
        set_as_dirty();
    }
}

void GLCanvas3D::add_selected_to_assembly_step(int folder_idx)
{
    if (m_assembly_steps) {
        m_assembly_steps->add_selected_to_assembly_step(folder_idx);
        set_as_dirty();
    }
}

void GLCanvas3D::capture_assembly_guide_ui(int& selected_folder_id, int& selected_frame_id) const
{
    selected_folder_id = -1;
    selected_frame_id = 0;
    if (m_assembly_steps)
        m_assembly_steps->capture_guide_ui_for_snapshot(selected_folder_id, selected_frame_id);
}

void GLCanvas3D::restore_assembly_guide_ui(int selected_folder_id, int selected_frame_id)
{
    _ensure_assembly_steps();
    m_assembly_steps->set_input(wxGetApp().imgui(), m_model, &wxGetApp().plater()->get_camera(), &m_selection, &m_volumes,
                                m_gizmos.get_current_type() != GLGizmosManager::Undefined);
    m_assembly_steps->restore_guide_ui_after_undo(selected_folder_id, selected_frame_id);
    set_as_dirty();
}

void GLCanvas3D::delete_selected() { m_selection.erase(); }

void GLCanvas3D::ensure_on_bed(unsigned int object_idx, bool allow_negative_z)
{
    // BBS if asseble view canvas
    if (m_canvas_type == ECanvasType::CanvasAssembleView) {
        return;
    }

    if (allow_negative_z)
        return;

    typedef std::map<std::pair<int, int>, double> InstancesToZMap;
    InstancesToZMap                               instances_min_z;

    for (GLVolume* volume : m_volumes.volumes) {
        if (volume->object_idx() == (int) object_idx && !volume->is_modifier) {
            const ModelInstance* model_instance = get_model_instance(*volume, *m_model);
            if (!model_instance || !model_instance->auto_drop)
                continue;
            double                    min_z    = volume->transformed_convex_hull_bounding_box().min.z();
            std::pair<int, int>       instance = std::make_pair(volume->object_idx(), volume->instance_idx());
            InstancesToZMap::iterator it       = instances_min_z.find(instance);
            if (it == instances_min_z.end())
                it = instances_min_z.insert(InstancesToZMap::value_type(instance, DBL_MAX)).first;

            it->second = std::min(it->second, min_z);
        }
    }

    for (GLVolume* volume : m_volumes.volumes) {
        std::pair<int, int>       instance = std::make_pair(volume->object_idx(), volume->instance_idx());
        InstancesToZMap::iterator it       = instances_min_z.find(instance);
        if (it != instances_min_z.end())
            volume->set_instance_offset(Z, volume->get_instance_offset(Z) - it->second);
    }
}

std::vector<double> GLCanvas3D::get_gcode_layers_zs() const { return m_gcode_viewer.get_layers_zs(); }

std::vector<double> GLCanvas3D::get_volumes_print_zs(bool active_only) const { return m_volumes.get_current_print_zs(active_only); }

void GLCanvas3D::suppress_surface_color_previews(
    const ObjectID &instance_id,
    const std::vector<ObjectID> &volume_ids)
{
    std::set<std::pair<size_t, size_t>> identities;
    for (const ObjectID &volume_id : volume_ids)
        identities.emplace(volume_id.id, instance_id.id);
    m_volumes.set_suppressed_surface_color_previews(std::move(identities));
    set_as_dirty();
}

void GLCanvas3D::restore_surface_color_previews()
{
    m_volumes.clear_suppressed_surface_color_previews();
    set_as_dirty();
}

void GLCanvas3D::set_gcode_options_visibility_from_flags(unsigned int flags) { m_gcode_viewer.set_options_visibility_from_flags(flags); }

void GLCanvas3D::set_volumes_z_range(const std::array<double, 2>& range) { m_volumes.set_range(range[0] - 1e-6, range[1] + 1e-6); }

std::vector<int> GLCanvas3D::load_object(const ModelObject& model_object, int obj_idx, std::vector<int> instance_idxs, bool lod_enabled)
{
    if (instance_idxs.empty()) {
        for (unsigned int i = 0; i < model_object.instances.size(); ++i) {
            instance_idxs.emplace_back(i);
        }
    }
    return m_volumes.load_object(&model_object, obj_idx, instance_idxs, m_color_by, m_initialized, lod_enabled);
}

std::vector<int> GLCanvas3D::load_object(const Model& model, int obj_idx, bool lod_enabled)
{
    if (0 <= obj_idx && obj_idx < (int) model.objects.size()) {
        const ModelObject* model_object = model.objects[obj_idx];
        if (model_object != nullptr)
            return load_object(*model_object, obj_idx, std::vector<int>(), lod_enabled);
    }

    return std::vector<int>();
}

void GLCanvas3D::mirror_selection(Axis axis)
{
    TransformationType transformation_type;
    if (wxGetApp().obj_manipul()->is_local_coordinates())
        transformation_type.set_local();
    else if (wxGetApp().obj_manipul()->is_instance_coordinates())
        transformation_type.set_instance();

    transformation_type.set_relative();

    m_selection.setup_cache();
    m_selection.mirror(axis, transformation_type);

    do_mirror(L("Mirror Object"));
    // BBS
    // wxGetApp().obj_manipul()->set_dirty();
}

// Reload the 3D scene of
// 1) Model / ModelObjects / ModelInstances / ModelVolumes
// 2) Print bed
// 3) SLA support meshes for their respective ModelObjects / ModelInstances
// 4) Wipe tower preview
// 5) Out of bed collision status & message overlay (texture)
void GLCanvas3D::reload_scene(bool refresh_immediately, bool force_full_scene_refresh)
{
    if (m_canvas == nullptr || m_config == nullptr || m_model == nullptr)
        return;

    if (!m_initialized)
        return;

    _set_current();
    // A successful explicit reload satisfies the reload requested while OpenGL was
    // not initialized. Keeping this flag set causes render() to reload the same
    // large scene a second time.
    m_needs_deferred_reload = false;

    m_hover_volume_idxs.clear();
    // reset cliper slider
    IMSlider* cliper = m_gcode_viewer.get_cliper_slider();
    if (cliper) {
        cliper->SetHigherValue(100);
        cliper->SetLowerValue(0);
    }
    struct ModelVolumeState
    {
        ModelVolumeState(const GLVolume* volume) : model_volume(nullptr), geometry_id(volume->geometry_id), volume_idx(-1) {}
        ModelVolumeState(const ModelVolume* model_volume, const ObjectID& instance_id, const GLVolume::CompositeID& composite_id)
            : model_volume(model_volume)
            , geometry_id(std::make_pair(model_volume->id().id, instance_id.id))
            , composite_id(composite_id)
            , volume_idx(-1)
        {}
        ModelVolumeState(const ObjectID& volume_id, const ObjectID& instance_id)
            : model_volume(nullptr), geometry_id(std::make_pair(volume_id.id, instance_id.id)), volume_idx(-1)
        {}
        bool               new_geometry() const { return this->volume_idx == size_t(-1); }
        const ModelVolume* model_volume;
        // ObjectID of ModelVolume + ObjectID of ModelInstance
        // or timestamp of an SLAPrintObjectStep + ObjectID of ModelInstance
        std::pair<size_t, size_t> geometry_id;
        GLVolume::CompositeID     composite_id;
        // Volume index in the new GLVolume vector.
        size_t volume_idx;
    };
    std::vector<ModelVolumeState> model_volume_state;
    std::vector<ModelVolumeState> aux_volume_state;

    struct GLVolumeState
    {
        GLVolumeState() : volume_idx(size_t(-1)) {}
        GLVolumeState(const GLVolume* volume, unsigned int volume_idx) : composite_id(volume->composite_id), volume_idx(volume_idx) {}
        GLVolumeState(const GLVolume::CompositeID& composite_id) : composite_id(composite_id), volume_idx(size_t(-1)) {}

        GLVolume::CompositeID composite_id;
        // Volume index in the old GLVolume vector.
        size_t volume_idx;
    };

    // SLA steps to pull the preview meshes for.
    typedef std::array<SLAPrintObjectStep, 3> SLASteps;
    SLASteps                                  sla_steps = {slaposDrillHoles, slaposSupportTree, slaposPad};
    struct SLASupportState
    {
        std::array<PrintStateBase::StateWithTimeStamp, std::tuple_size<SLASteps>::value> step;
    };
    // State of the sla_steps for all SLAPrintObjects.
    std::vector<SLASupportState> sla_support_state;

    std::vector<size_t>        instance_ids_selected;
    std::vector<size_t>        map_glvolume_old_to_new(m_volumes.volumes.size(), size_t(-1));
    std::vector<GLVolumeState> deleted_volumes;
    // BBS
    std::vector<GLVolumeState> deleted_wipe_towers;
    std::vector<GLVolume*>     glvolumes_new;
    glvolumes_new.reserve(m_volumes.volumes.size());
    auto model_volume_state_lower = [](const ModelVolumeState& m1, const ModelVolumeState& m2) { return m1.geometry_id < m2.geometry_id; };

    m_reload_delayed = !m_canvas->IsShown() && !refresh_immediately && !force_full_scene_refresh;

    PrinterTechnology printer_technology = current_printer_technology();

    // BBS: support wipe tower for multi-plates
    PartPlateList&   ppl      = wxGetApp().plater()->get_partplate_list();
    int              n_plates = ppl.get_plate_count();
    std::vector<int> volume_idxs_wipe_tower_old(n_plates, -1);

    // Release invalidated volumes to conserve GPU memory in case of delayed refresh (see m_reload_delayed).
    // First initialize model_volumes_new_sorted & model_instances_new_sorted.
    for (int object_idx = 0; object_idx < (int) m_model->objects.size(); ++object_idx) {
        const ModelObject* model_object = m_model->objects[object_idx];
        for (int instance_idx = 0; instance_idx < (int) model_object->instances.size(); ++instance_idx) {
            const ModelInstance* model_instance = model_object->instances[instance_idx];
            for (int volume_idx = 0; volume_idx < (int) model_object->volumes.size(); ++volume_idx) {
                const ModelVolume* model_volume = model_object->volumes[volume_idx];
                if (m_canvas_type == ECanvasType::CanvasAssembleView) {
                    if (model_volume->is_model_part())
                        model_volume_state.emplace_back(model_volume, model_instance->id(),
                                                        GLVolume::CompositeID(object_idx, volume_idx, instance_idx));
                } else {
                    model_volume_state.emplace_back(model_volume, model_instance->id(),
                                                    GLVolume::CompositeID(object_idx, volume_idx, instance_idx));
                }
            }
        }
    }
    if (printer_technology == ptSLA) {
        const SLAPrint* sla_print = this->sla_print();
#ifndef NDEBUG
        // Verify that the SLAPrint object is synchronized with m_model.
        check_model_ids_equal(*m_model, sla_print->model());
#endif /* NDEBUG */
        sla_support_state.reserve(sla_print->objects().size());
        for (const SLAPrintObject* print_object : sla_print->objects()) {
            SLASupportState state;
            for (size_t istep = 0; istep < sla_steps.size(); ++istep) {
                state.step[istep] = print_object->step_state_with_timestamp(sla_steps[istep]);
                if (state.step[istep].state == PrintStateBase::DONE) {
                    if (!print_object->has_mesh(sla_steps[istep]))
                        // Consider the DONE step without a valid mesh as invalid for the purpose
                        // of mesh visualization.
                        state.step[istep].state = PrintStateBase::INVALID;
                    else if (sla_steps[istep] != slaposDrillHoles)
                        for (const ModelInstance* model_instance : print_object->model_object()->instances)
                            // Only the instances, which are currently printable, will have the SLA support structures kept.
                            // The instances outside the print bed will have the GLVolumes of their support structures released.
                            if (model_instance->is_printable())
                                aux_volume_state.emplace_back(state.step[istep].timestamp, model_instance->id());
                }
            }
            sla_support_state.emplace_back(state);
        }
    }
    std::sort(model_volume_state.begin(), model_volume_state.end(), model_volume_state_lower);
    std::sort(aux_volume_state.begin(), aux_volume_state.end(), model_volume_state_lower);

    // BBS: normalize painting data with current filament count
    // Include mixed/virtual filaments so that mixed-filament painting states (IDs > num_physical)
    // are not incorrectly truncated by update_extruder_count().
    for (unsigned int obj_idx = 0; obj_idx < (unsigned int) m_model->objects.size(); ++obj_idx) {
        const ModelObject& model_object = *m_model->objects[obj_idx];
        for (int volume_idx = 0; volume_idx < (int) model_object.volumes.size(); ++volume_idx) {
            ModelVolume& model_volume = *model_object.volumes[volume_idx];
            if (!model_volume.is_model_part())
                continue;

            const PresetBundle *bundle = wxGetApp().preset_bundle;
            const auto *colors = dynamic_cast<const ConfigOptionStrings *>(
                m_config->option("filament_colour"));
            const size_t physical_filaments_count = bundle != nullptr ?
                bundle->filament_presets.size() :
                (colors != nullptr ? colors->values.size() : 0);
            // Preserve every allocated runtime slot: physical + FullSpectrum +
            // TextureMapping. Disabled/broken texture zones intentionally keep
            // their IDs until deletion, so painting data must not be truncated.
            const std::optional<size_t> total_filaments_count = runtime_filaments_count(
                bundle, physical_filaments_count);
            if (total_filaments_count)
                model_volume.update_extruder_count(unsigned(*total_filaments_count));
        }
    }

    // SceneRaycasterItem keeps a non-owning pointer to GLVolume::mesh_raycaster.
    // A non-delayed reload may destroy GLVolumes below, so stop volume picking
    // before the first volume can be released. Picking entries are rebuilt after
    // the scene reload is complete.
    if (!m_reload_delayed)
        m_scene_raycaster.remove_raycasters(SceneRaycaster::EType::Volume);

    // Release all ModelVolume based GLVolumes not found in the current Model. Find the GLVolume of a hollowed mesh.
    for (size_t volume_id = 0; volume_id < m_volumes.volumes.size(); ++volume_id) {
        GLVolume*         volume = m_volumes.volumes[volume_id];
        ModelVolumeState  key(volume);
        ModelVolumeState* mvs = nullptr;
        if (volume->volume_idx() < 0) {
            auto it = std::lower_bound(aux_volume_state.begin(), aux_volume_state.end(), key, model_volume_state_lower);
            if (it != aux_volume_state.end() && it->geometry_id == key.geometry_id)
                // This can be an SLA support structure that should not be rendered (in case someone used undo
                // to revert to before it was generated). We only reuse the volume if that's not the case.
                if (m_model->objects[volume->composite_id.object_id]->sla_points_status != sla::PointsStatus::NoPoints)
                    mvs = &(*it);
        } else {
            auto it = std::lower_bound(model_volume_state.begin(), model_volume_state.end(), key, model_volume_state_lower);
            if (it != model_volume_state.end() && it->geometry_id == key.geometry_id)
                mvs = &(*it);
        }
        // Emplace instance ID of the volume. Both the aux volumes and model volumes share the same instance ID.
        // The wipe tower has its own wipe_tower_instance_id().
        if (m_selection.contains_volume(volume_id)) {
            if (m_canvas_type == ECanvasType::CanvasAssembleView) {
                if (!volume->is_modifier)
                    instance_ids_selected.emplace_back(volume->geometry_id.second);
            } else {
                instance_ids_selected.emplace_back(volume->geometry_id.second);
            }
        }
        if (mvs == nullptr || force_full_scene_refresh) {
            // This GLVolume will be released.
            if (volume->is_wipe_tower) {
                // There is only one wipe tower.
                // assert(volume_idx_wipe_tower_old == -1);
                int plate_id = volume->composite_id.object_id - 1000;
                if (plate_id < n_plates)
                    volume_idxs_wipe_tower_old[plate_id] = (int) volume_id;
            }
            if (!m_reload_delayed) {
                deleted_volumes.emplace_back(volume, volume_id);
                // BBS
                if (volume->is_wipe_tower)
                    deleted_wipe_towers.emplace_back(volume, volume_id);

                m_volumes.release_volume(volume);
                delete volume;
            }
        } else {
            // This GLVolume will be reused.
            volume->set_sla_shift_z(0.0);
            map_glvolume_old_to_new[volume_id] = glvolumes_new.size();
            mvs->volume_idx                    = glvolumes_new.size();
            glvolumes_new.emplace_back(volume);
            // Update color of the volume based on the current extruder.
            if (mvs->model_volume != nullptr) {
                volume->set_source_model(mvs->model_volume->get_object()->get_model());
                int extruder_id = mvs->model_volume->extruder_id();
                if (extruder_id != -1)
                    volume->extruder_id = extruder_id;

                volume->is_modifier = !mvs->model_volume->is_model_part();
                volume->set_color(color_from_model_volume(*mvs->model_volume));

                // updates volumes transformations
                if (m_canvas_type != ECanvasType::CanvasAssembleView) {
                    volume->set_instance_transformation(
                        mvs->model_volume->get_object()->instances[mvs->composite_id.instance_id]->get_transformation());
                    volume->set_volume_transformation(mvs->model_volume->get_transformation());
                    // updates volumes convex hull
                    if (mvs->model_volume->is_model_part() && !volume->convex_hull())
                        // Model volume was likely changed from modifier or support blocker / enforcer to a model part.
                        // Only model parts require convex hulls.
                        volume->set_convex_hull(mvs->model_volume->get_convex_hull_shared_ptr());
                    volume->set_offset_to_assembly(Vec3d(0, 0, 0));
                } else {
                    // A reused assembly GLVolume may contain the live pose of the selected keyframe. Keep that pose across model-data
                    // refreshes (for example after color painting); the ModelObject only stores the base assembly transform.
                    // updates volumes convex hull
                    if (mvs->model_volume->is_model_part() && !volume->convex_hull())
                        // Model volume was likely changed from modifier or support blocker / enforcer to a model part.
                        // Only model parts require convex hulls.
                        volume->set_convex_hull(mvs->model_volume->get_convex_hull_shared_ptr());
                    volume->set_offset_to_assembly(
                        mvs->model_volume->get_object()->instances[mvs->composite_id.instance_id]->get_offset_to_assembly());
                }
            }
        }
    }
    sort_remove_duplicates(instance_ids_selected);
    auto deleted_volumes_lower = [](const GLVolumeState& v1, const GLVolumeState& v2) { return v1.composite_id < v2.composite_id; };
    std::sort(deleted_volumes.begin(), deleted_volumes.end(), deleted_volumes_lower);

    // BBS clean hover_volume_idxs
    m_hover_volume_idxs.clear();

    if (m_reload_delayed)
        return;

    // BBS: do not check wipe tower changes
    bool update_object_list = false;
    if (deleted_volumes.size() != deleted_wipe_towers.size())
        update_object_list = true;

    if (m_volumes.volumes != glvolumes_new && !update_object_list) {
        int vol_idx = 0;
        for (; vol_idx < std::min(m_volumes.volumes.size(), glvolumes_new.size()); vol_idx++) {
            if (m_volumes.volumes[vol_idx] != glvolumes_new[vol_idx]) {
                update_object_list = true;
                break;
            }
        }
        for (int temp_idx = vol_idx; temp_idx < m_volumes.volumes.size() && !update_object_list; temp_idx++) {
            // Volumes in m_volumes might not exist anymore, so we cannot
            // directly check if they are is_wipe_towers, for which we do
            // not want to update the object list.  Instead, we do a kind of
            // slow thing of seeing if they were in the deleted list, and if
            // so, if they were a wipe tower.
            bool was_deleted_wipe_tower = false;
            for (int del_idx = 0; del_idx < deleted_wipe_towers.size(); del_idx++) {
                if (deleted_wipe_towers[del_idx].volume_idx == temp_idx) {
                    was_deleted_wipe_tower = true;
                    break;
                }
            }
            if (!was_deleted_wipe_tower) {
                update_object_list = true;
            }
        }
        for (int temp_idx = vol_idx; temp_idx < glvolumes_new.size() && !update_object_list; temp_idx++) {
            if (!glvolumes_new[temp_idx]->is_wipe_tower)
                update_object_list = true;
        }
    }
    m_volumes.volumes = std::move(glvolumes_new);
    // LOD construction is already deferred by load_object_volume(). Keep it
    // consistent with the user setting so imported volumes receive their LODs.
    bool   enable_lod            = GUI::wxGetApp().app_config->get_bool("enable_lod");
    size_t new_glvolume_count    = 0;
    size_t reused_glvolume_count = 0;
    for (unsigned int obj_idx = 0; obj_idx < (unsigned int) m_model->objects.size(); ++obj_idx) {
        const ModelObject& model_object = *m_model->objects[obj_idx];
        for (int volume_idx = 0; volume_idx < (int) model_object.volumes.size(); ++volume_idx) {
            const ModelVolume& model_volume = *model_object.volumes[volume_idx];
            if (m_canvas_type == ECanvasType::CanvasAssembleView && !model_volume.is_model_part())
                continue;
            for (int instance_idx = 0; instance_idx < (int) model_object.instances.size(); ++instance_idx) {
                const ModelInstance& model_instance = *model_object.instances[instance_idx];
                ModelVolumeState     key(model_volume.id(), model_instance.id());
                auto it = std::lower_bound(model_volume_state.begin(), model_volume_state.end(), key, model_volume_state_lower);
                assert(it != model_volume_state.end() && it->geometry_id == key.geometry_id);
                if (it->new_geometry()) {
                    ++new_glvolume_count;
                    // New volume.
                    auto it_old_volume = std::lower_bound(deleted_volumes.begin(), deleted_volumes.end(), GLVolumeState(it->composite_id),
                                                          deleted_volumes_lower);
                    if (it_old_volume != deleted_volumes.end() && it_old_volume->composite_id == it->composite_id)
                        // If a volume changed its ObjectID, but it reuses a GLVolume's CompositeID, maintain its selection.
                        map_glvolume_old_to_new[it_old_volume->volume_idx] = m_volumes.volumes.size();
                    // Note the index of the loaded volume, so that we can reload the main model GLVolume with the hollowed mesh
                    // later in this function.
                    it->volume_idx = m_volumes.volumes.size();
                    m_volumes.load_object_volume(&model_object, obj_idx, volume_idx, instance_idx, m_color_by, m_initialized,
                                                 m_canvas_type == ECanvasType::CanvasAssembleView, false, enable_lod);
                    m_volumes.volumes.back()->geometry_id = key.geometry_id;
                    update_object_list                    = true;
                } else {
                    ++reused_glvolume_count;
                    // Recycling an old GLVolume.
                    GLVolume& existing_volume = *m_volumes.volumes[it->volume_idx];
                    assert(existing_volume.geometry_id == key.geometry_id);
                    // Update the Object/Volume/Instance indices into the current Model.
                    if (existing_volume.composite_id != it->composite_id) {
                        existing_volume.composite_id = it->composite_id;
                        update_object_list           = true;
                    }
                }
            }
        }
    }
    std::set<const TriangleMesh*> unique_meshes;
    size_t                        shared_mesh_glvolumes = 0;
    size_t                        middle_missing        = 0;
    size_t                        middle_pending        = 0;
    size_t                        middle_ready          = 0;
    size_t                        small_missing         = 0;
    size_t                        small_pending         = 0;
    size_t                        small_ready           = 0;
    for (const GLVolume* volume : m_volumes.volumes) {
        if (volume == nullptr || volume->ori_mesh == nullptr)
            continue;
        if (!unique_meshes.insert(volume->ori_mesh).second) {
            ++shared_mesh_glvolumes;
            continue;
        }

        if (!volume->model_middle)
            ++middle_missing;
        else if (volume->model_middle->is_initialized())
            ++middle_ready;
        else
            ++middle_pending;

        if (!volume->model_small)
            ++small_missing;
        else if (volume->model_small->is_initialized())
            ++small_ready;
        else
            ++small_pending;
    }
    BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=scene_reload canvas=" << static_cast<int>(m_canvas_type)
                               << " force_full=" << force_full_scene_refresh << " config_enabled=" << enable_lod
                               << " objects=" << m_model->objects.size() << " new_glvolumes=" << new_glvolume_count
                               << " reused_glvolumes=" << reused_glvolume_count << " gl_volumes=" << m_volumes.volumes.size()
                               << " unique_meshes=" << unique_meshes.size() << " shared_mesh_glvolumes=" << shared_mesh_glvolumes
                               << " middle_missing=" << middle_missing << " middle_pending=" << middle_pending
                               << " middle_ready=" << middle_ready << " small_missing=" << small_missing
                               << " small_pending=" << small_pending << " small_ready=" << small_ready;
    if (printer_technology == ptSLA) {
        size_t              idx       = 0;
        const SLAPrint*     sla_print = this->sla_print();
        std::vector<double> shift_zs(m_model->objects.size(), 0);
        double              relative_correction_z = sla_print->relative_correction().z();
        if (relative_correction_z <= EPSILON)
            relative_correction_z = 1.;
        for (const SLAPrintObject* print_object : sla_print->objects()) {
            SLASupportState&   state        = sla_support_state[idx++];
            const ModelObject* model_object = print_object->model_object();
            // Find an index of the ModelObject
            int object_idx;
            // There may be new SLA volumes added to the scene for this print_object.
            // Find the object index of this print_object in the Model::objects list.
            auto it = std::find(sla_print->model().objects.begin(), sla_print->model().objects.end(), model_object);
            assert(it != sla_print->model().objects.end());
            object_idx = it - sla_print->model().objects.begin();
            // Cache the Z offset to be applied to all volumes with this object_idx.
            shift_zs[object_idx] = print_object->get_current_elevation() / relative_correction_z;
            // Collect indices of this print_object's instances, for which the SLA support meshes are to be added to the scene.
            // pairs of <instance_idx, print_instance_idx>
            std::vector<std::pair<size_t, size_t>> instances[std::tuple_size<SLASteps>::value];
            for (size_t print_instance_idx = 0; print_instance_idx < print_object->instances().size(); ++print_instance_idx) {
                const SLAPrintObject::Instance& instance = print_object->instances()[print_instance_idx];
                // Find index of ModelInstance corresponding to this SLAPrintObject::Instance.
                auto it = std::find_if(model_object->instances.begin(), model_object->instances.end(),
                                       [&instance](const ModelInstance* mi) { return mi->id() == instance.instance_id; });
                assert(it != model_object->instances.end());
                int instance_idx = it - model_object->instances.begin();
                for (size_t istep = 0; istep < sla_steps.size(); ++istep)
                    if (sla_steps[istep] == slaposDrillHoles) {
                        // Hollowing is a special case, where the mesh from the backend is being loaded into the 1st volume of an instance,
                        // not into its own GLVolume.
                        // There shall always be such a GLVolume allocated.
                        ModelVolumeState key(model_object->volumes.front()->id(), instance.instance_id);
                        auto it = std::lower_bound(model_volume_state.begin(), model_volume_state.end(), key, model_volume_state_lower);
                        assert(it != model_volume_state.end() && it->geometry_id == key.geometry_id);
                        assert(!it->new_geometry());
                        GLVolume& volume = *m_volumes.volumes[it->volume_idx];
                        if (!volume.offsets.empty() && state.step[istep].timestamp != volume.offsets.front()) {
                            // The backend either produced a new hollowed mesh, or it invalidated the one that the front end has seen.
                            volume.model.reset();
                            if (state.step[istep].state == PrintStateBase::DONE) {
                                TriangleMesh mesh = print_object->get_mesh(slaposDrillHoles);
                                assert(!mesh.empty());
                                mesh.transform(sla_print->sla_trafo(*m_model->objects[volume.object_idx()]).inverse());
#if ENABLE_SMOOTH_NORMALS
                                volume.model.init_from(mesh, true);
#else
                                volume.model.init_from(mesh);
                                volume.mesh_raycaster = std::make_shared<GUI::MeshRaycaster>(std::make_shared<TriangleMesh>(mesh));
#endif // ENABLE_SMOOTH_NORMALS
                            } else {
                            // Reload the original volume.
#if ENABLE_SMOOTH_NORMALS
                                volume.model.init_from(m_model->objects[volume.object_idx()]->volumes[volume.volume_idx()]->mesh(), true);
#else
                                const TriangleMesh& new_mesh = m_model->objects[volume.object_idx()]->volumes[volume.volume_idx()]->mesh();
                                volume.model.init_from(new_mesh);
                                volume.mesh_raycaster = std::make_shared<GUI::MeshRaycaster>(std::make_shared<TriangleMesh>(new_mesh));
#endif // ENABLE_SMOOTH_NORMALS
                            }
                        }
                        // FIXME it is an ugly hack to write the timestamp into the "offsets" field to not have to add another member variable
                        //  to the GLVolume. We should refactor GLVolume significantly, so that the GLVolume will not contain member variables
                        //  of various concenrs (model vs. 3D print path).
                        volume.offsets = {state.step[istep].timestamp};
                    } else if (state.step[istep].state == PrintStateBase::DONE) {
                        // Check whether there is an existing auxiliary volume to be updated, or a new auxiliary volume to be created.
                        ModelVolumeState key(state.step[istep].timestamp, instance.instance_id.id);
                        auto it = std::lower_bound(aux_volume_state.begin(), aux_volume_state.end(), key, model_volume_state_lower);
                        assert(it != aux_volume_state.end() && it->geometry_id == key.geometry_id);
                        if (it->new_geometry()) {
                            // This can be an SLA support structure that should not be rendered (in case someone used undo
                            // to revert to before it was generated). If that's the case, we should not generate anything.
                            if (model_object->sla_points_status != sla::PointsStatus::NoPoints)
                                instances[istep].emplace_back(std::pair<size_t, size_t>(instance_idx, print_instance_idx));
                            else
                                shift_zs[object_idx] = 0.;
                        } else {
                            // Recycling an old GLVolume. Update the Object/Instance indices into the current Model.
                            m_volumes.volumes[it->volume_idx]->composite_id =
                                GLVolume::CompositeID(object_idx, m_volumes.volumes[it->volume_idx]->volume_idx(), instance_idx);
                            m_volumes.volumes[it->volume_idx]->set_instance_transformation(
                                model_object->instances[instance_idx]->get_transformation());
                        }
                    }
            }

            for (size_t istep = 0; istep < sla_steps.size(); ++istep)
                if (!instances[istep].empty())
                    m_volumes.load_object_auxiliary(print_object, object_idx, instances[istep], sla_steps[istep],
                                                    state.step[istep].timestamp);
        }

        // Shift-up all volumes of the object so that it has the right elevation with respect to the print bed
        for (GLVolume* volume : m_volumes.volumes)
            if (volume->object_idx() < (int) m_model->objects.size() &&
                m_model->objects[volume->object_idx()]->instances[volume->instance_idx()]->is_printable())
                volume->set_sla_shift_z(shift_zs[volume->object_idx()]);
    }

    // BBS
    if (printer_technology == ptFFF && m_config->has("filament_colour") && (m_canvas_type != ECanvasType::CanvasAssembleView)) {
        // Should the wipe tower be visualized ?
        const PresetBundle &bundle = *wxGetApp().preset_bundle;
        const DynamicPrintConfig preview_config = bundle.full_config();
        const size_t filaments_count = bundle.filament_presets.size();

        const bool wt = preview_config.opt_bool("enable_prime_tower") || preview_config.opt_bool("single_color_time_flush_tower");
        const auto co = preview_config.option<ConfigOptionEnum<PrintSequence>>("print_sequence");
        const bool background_update_pending = wxGetApp().plater()->is_background_process_update_scheduled();

        // An unsynchronized Print must not hide the estimate for the current project.
        if (wt) {
            for (int plate_id = 0; plate_id < n_plates; plate_id++) {
                // If print ByObject and there is only one object in the plate, the wipe tower is allowed to be generated.
                PartPlate* part_plate = ppl.get_plate(plate_id);
                if (part_plate->printable_instance_size() == 0)
                    continue;

                // Match slicing's configuration merge, including this plate's overrides.
                DynamicPrintConfig plate_config = preview_config;
                plate_config.apply(*part_plate->config());
                PrintConfig preview_print_config;
                preview_print_config.apply(plate_config, true);
                const Print* current_print = part_plate->fff_print();
                const bool reuse_slice = !background_update_pending && part_plate->can_reuse_wipe_tower_preview(plate_config);
                // Moving a tower may invalidate the export while its last successful mesh is still current.
                const bool keep_native = !reuse_slice && m_process &&
                    (m_process->get_current_plate() != part_plate || !m_process->running()) &&
                    part_plate->can_keep_native_tower_preview(plate_config);
                const bool timed_tower = preview_print_config.single_color_time_flush_tower.value &&
                    (keep_native || (reuse_slice && current_print->is_step_done(psGCodeExport))) &&
                    current_print->wipe_tower_data().single_color_time_flush;
                if (!preview_print_config.enable_prime_tower.value && !timed_tower)
                    continue;
                const bool timelapse_enabled = preview_print_config.timelapse_type.value == TimelapseType::tlSmooth;

                if (part_plate->get_print_seq() == PrintSequence::ByObject ||
                    (part_plate->get_print_seq() == PrintSequence::ByDefault && co != nullptr && co->value == PrintSequence::ByObject)) {
                    if (ppl.get_plate(plate_id)->printable_instance_size() != 1)
                        continue;
                }

                // Wipe-tower sizing/counting is defined in physical tools, not
                // logical N+M+T channels. The shared PartPlate view also keeps
                // multi-digit FullSpectrum patterns and Texture zones intact.
                const PartPlate *plate = ppl.get_plate(plate_id);
                const bool has_runtime_filaments = !plate->get_extruders(true).empty();
                const std::vector<int> plate_extruders =
                    plate->get_potential_physical_extruders(true);
                const int current_plate_filaments_count = has_runtime_filaments ?
                    int(plate_extruders.size()) : int(filaments_count);

                // 如果当前盘只使用了一种耗材，且没有开启需要擦料塔的延时摄影，则跳过擦料塔预览加载
                if (!timelapse_enabled && !timed_tower && current_plate_filaments_count < 2) {
                    continue;
                }

                DynamicPrintConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
                float               x        = dynamic_cast<const ConfigOptionFloats*>(proj_cfg.option("wipe_tower_x"))->get_at(plate_id);
                float               y        = dynamic_cast<const ConfigOptionFloats*>(proj_cfg.option("wipe_tower_y"))->get_at(plate_id);
                const float         a        = float(preview_print_config.wipe_tower_rotation_angle.value);
                Vec3d plate_origin = part_plate->get_origin();

                const auto execution_preview = reuse_slice ? current_print->sliced_execution_tower_preview() : nullptr;
                if (execution_preview && execution_preview->tower_mesh.empty())
                    continue;
                const bool use_real_wipe_tower = (reuse_slice || keep_native) && !current_print->uses_multi_diameter_execution() &&
                    current_print->wipe_tower_data().wipe_tower_mesh_data.has_value();

                int volume_idx_wipe_tower_new;
                if (!use_real_wipe_tower && !execution_preview) {
                    auto tower_preview = part_plate->outside_bed_tower_preview(plate_config);
                    if (!tower_preview)
                        tower_preview = wxGetApp().plater()->request_wipe_tower_preview(
                            plate_id, part_plate->wipe_tower_preview_input(plate_config, current_plate_filaments_count));
                    if (!tower_preview || tower_preview->tower_mesh.empty())
                        continue;
                    // Placement belongs to dragging/arranging, not rendering. Both
                    // estimates and sliced meshes use the saved tower-local anchor.
                    volume_idx_wipe_tower_new = m_volumes.load_wipe_tower_preview(
                        1000 + plate_id, x + plate_origin.x(), y + plate_origin.y(), *tower_preview, a);
                } else {
                    const auto& native = current_print->wipe_tower_data().wipe_tower_mesh_data;
                    const auto& body = execution_preview ? execution_preview->tower_mesh : native->real_wipe_tower_mesh;
                    const auto& brim = execution_preview ? execution_preview->brim_mesh : native->real_brim_mesh;
                    volume_idx_wipe_tower_new = m_volumes.load_real_wipe_tower_preview(1000 + plate_id,
                        x + plate_origin.x(), y + plate_origin.y(), body, brim, true, a, true, m_initialized);
                }
                const int volume_idx_wipe_tower_old = volume_idxs_wipe_tower_old[plate_id];
                if (volume_idx_wipe_tower_old != -1)
                    map_glvolume_old_to_new[volume_idx_wipe_tower_old] = volume_idx_wipe_tower_new;
            }
        } else if (filaments_count == 1) {
            DynamicPrintConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
            ConfigOptionFloat   wt_x_opt(0);
            ConfigOptionFloat   wt_y_opt(0);
            for (int plate_id = 0; plate_id < n_plates; plate_id++) {
                dynamic_cast<ConfigOptionFloats*>(proj_cfg.option("wipe_tower_x"))->set_at(&wt_x_opt, plate_id, 0);
                dynamic_cast<ConfigOptionFloats*>(proj_cfg.option("wipe_tower_y"))->set_at(&wt_y_opt, plate_id, 0);
            }
        }
    }

    // Keep MeshBoolean per-volume override colors stable across scene reloads.
    // Scene reload remaps selection indices; do the same for override bookkeeping before updating extruder colors.
    m_volumes.remap_volume_color_overrides(map_glvolume_old_to_new);
    update_volumes_colors_by_extruder();
    // Update selection indices based on the old/new GLVolumeCollection.
    if (m_selection.get_mode() == Selection::Instance)
        m_selection.instances_changed(instance_ids_selected);
    else
        m_selection.volumes_changed(map_glvolume_old_to_new);

    // @Enrico suggest this solution to preven accessing pointer on caster without data
    m_scene_raycaster.remove_raycasters(SceneRaycaster::EType::Bed);
    m_gizmos.update_data();
    m_gizmos.update_assemble_view_data();
    m_gizmos.refresh_on_off_state();

    // Gizmo shutdown temporarily restores every volume to normal visibility.
    // Reapply the selected assembly step after the scene refresh which commits painted facets.
    if (m_canvas_type == ECanvasType::CanvasAssembleView && m_assembly_steps)
        m_assembly_steps->apply_keyframe_display_mode();

    // Update the toolbar
    // BBS: notify the PartPlateList to reload all objects
    if (update_object_list)
        post_event(SimpleEvent(EVT_GLCANVAS_OBJECT_SELECT));

    // BBS:exclude the assmble view
    if (m_canvas_type != ECanvasType::CanvasAssembleView) {
        if (m_canvas_type == ECanvasType::CanvasPreview)
            _set_warning_notification_if_needed(EWarning::GCodeConflict);
        // checks for geometry outside the print volume to render it accordingly
        if (!m_volumes.empty()) {
            ModelInstanceEPrintVolumeState state;
            const bool                     contained_min_one = m_volumes.check_outside_state(m_bed.build_volume(), &state);
            const bool                     partlyOut         = (state == ModelInstanceEPrintVolumeState::ModelInstancePVS_Partly_Outside);
            const bool                     fullyOut          = (state == ModelInstanceEPrintVolumeState::ModelInstancePVS_Fully_Outside);

            _set_warning_notification(EWarning::ObjectClashed, partlyOut);
            // BBS: turn off the warning when fully outside
            //_set_warning_notification(EWarning::ObjectOutside, fullyOut);
            if (printer_technology != ptSLA || !contained_min_one)
                _set_warning_notification(EWarning::SlaSupportsOutside, false);

            post_event(Event<bool>(EVT_GLCANVAS_ENABLE_ACTION_BUTTONS, contained_min_one && !m_model->objects.empty() && !partlyOut));
        } else {
            _set_warning_notification(EWarning::ObjectOutside, false);
            _set_warning_notification(EWarning::ObjectClashed, false);
            _set_warning_notification(EWarning::SlaSupportsOutside, false);
            post_event(Event<bool>(EVT_GLCANVAS_ENABLE_ACTION_BUTTONS, false));
        }
    }

    refresh_camera_scene_box();

    if (m_selection.is_empty()) {
        // Selection-independent tools stay open while objects remain. The
        // activability refresh still closes them after the scene is emptied.
        update_gizmo_after_selection_cleared(m_gizmos);
        // BBS
#if 0
        // If no object is selected, reset the objects manipulator on the sidebar
        // to force a reset of its cache
        auto manip = wxGetApp().obj_manipul();
        if (manip != nullptr)
            manip->set_dirty();
#endif
    }

    // refresh bed raycasters for picking
    if (m_canvas_type == ECanvasType::CanvasView3D) {
        wxGetApp().plater()->get_partplate_list().register_raycasters_for_picking(*this);
    }

    // refresh volume raycasters for picking
    for (size_t i = 0; i < m_volumes.volumes.size(); ++i) {
        const GLVolume* v = m_volumes.volumes[i];
        assert(v->mesh_raycaster != nullptr);

        std::shared_ptr<SceneRaycasterItem> raycaster = add_raycaster_for_picking(SceneRaycaster::EType::Volume, i, *v->mesh_raycaster,
                                                                                  v->world_matrix());
        raycaster->set_active(v->is_active);
    }

    // refresh gizmo elements raycasters for picking
    GLGizmoBase* curr_gizmo = m_gizmos.get_current();
    if (curr_gizmo != nullptr)
        curr_gizmo->unregister_raycasters_for_picking();
    m_scene_raycaster.remove_raycasters(SceneRaycaster::EType::Gizmo);
    m_scene_raycaster.remove_raycasters(SceneRaycaster::EType::FallbackGizmo);
    if (curr_gizmo != nullptr && !m_selection.is_empty())
        curr_gizmo->register_raycasters_for_picking();

    if(wxGetApp().easy_mode()) {
        easy_mode_on_scene_reloaded();
    }

    // Push updated scene state to the active AI chat host.
    NotifyAIChatSceneChanged();

    // and force this canvas to be redrawn.
    m_dirty = true;

}

void GLCanvas3D::load_shells(const Print& print, bool force_previewing)
{
    bool is_preview = wxGetApp().plater()->is_preview_shown();
    if (m_initialized && is_preview) {
        m_gcode_viewer.load_shells(print, m_initialized, force_previewing);
        m_gcode_viewer.update_shells_color_by_extruder(m_config);
    }
}

void GLCanvas3D::set_shell_transparence(float alpha) { m_gcode_viewer.set_shell_transparency(alpha); }
// BBS: add only gcode mode
bool GLCanvas3D::load_gcode_preview(const GCodeProcessorResult&     gcode_result,
                                    const std::vector<std::string>& str_tool_colors,
                                    bool                            only_gcode)
{
    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " start";
#if _DEBUG
    {
        Slic3r::DynamicPrintConfig full_config   = wxGetApp().preset_bundle->full_config();
        ConfigOptionFloats*        wipe_x_option = dynamic_cast<ConfigOptionFloats*>(full_config.option("wipe_tower_x"));
        ConfigOptionFloats*        wipe_y_option = dynamic_cast<ConfigOptionFloats*>(full_config.option("wipe_tower_y"));

        if (wipe_x_option->size() > 0)
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" 3 wipe_tower_x : %1%.") % wipe_x_option->get_at(0);
        if (wipe_y_option->size() > 0)
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" 3 wipe_tower_y : %1%.") % wipe_y_option->get_at(0);
    }
#endif

    PartPlateList&                    partplate_list       = wxGetApp().plater()->get_partplate_list();
    PartPlate*                        plate                = partplate_list.get_curr_plate();
    const std::vector<BoundingBoxf3>& exclude_bounding_box = plate->get_exclude_areas();

    // BBS: init is called in GLCanvas3D.render()
    // when load gcode directly, it is too late
    m_gcode_viewer.init(wxGetApp().get_mode(), wxGetApp().preset_bundle, true);
    const unsigned int result_id = gcode_result.id;
    m_gcode_viewer.load(gcode_result, *this->fff_print(), wxGetApp().plater()->build_volume(), exclude_bounding_box, wxGetApp().get_mode(),
                        only_gcode);

#if _DEBUG
    {
        Slic3r::DynamicPrintConfig full_config   = wxGetApp().preset_bundle->full_config();
        ConfigOptionFloats*        wipe_x_option = dynamic_cast<ConfigOptionFloats*>(full_config.option("wipe_tower_x"));
        ConfigOptionFloats*        wipe_y_option = dynamic_cast<ConfigOptionFloats*>(full_config.option("wipe_tower_y"));

        if (wipe_x_option->size() > 0)
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" 31 wipe_tower_x : %1%.") % wipe_x_option->get_at(0);
        if (wipe_y_option->size() > 0)
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" 31 wipe_tower_y : %1%.") % wipe_y_option->get_at(0);
    }
#endif
    // 判断gcode结果是否有效，m_gcode_viewer.load会处理事件循环，导致m_gcode_viewer的m_gcode_result被析构
    // The event loop inside load() can reset the result or switch plates. Check
    // ownership before dereferencing the original reference again.
    if (partplate_list.get_current_slice_result() != &gcode_result ||
        !m_gcode_viewer.is_gcode_result_valid() ||
        gcode_result.id != result_id || gcode_result.moves.empty()) {
        set_as_dirty();
        request_extra_frame();
        return false;
    }
    // 尝试修复m_gcode_viewer被析构导致闪退的问题
    if (!m_gcode_viewer.get_moves_slider())
        return false;
    m_gcode_viewer.get_moves_slider()->SetHigherValue(m_gcode_viewer.get_moves_slider()->GetMaxValue());

    if (wxGetApp().is_editor()) {
        // BBS: always load shell at preview, do this in load_shells
        // m_gcode_viewer.update_shells_color_by_extruder(m_config);
        _set_warning_notification_if_needed(EWarning::ToolHeightOutside);
        _set_warning_notification_if_needed(EWarning::ToolpathOutside);
        _set_warning_notification_if_needed(EWarning::GCodeConflict);
        _set_warning_notification_if_needed(EWarning::SupportOutsideBed);
    }
    if (only_gcode && gcode_result.creality_complete_extruder_colors.size() > 0) {
        std::vector<std::string> creality_str_tool_colors;
        for (int i = 0; i < gcode_result.creality_complete_extruder_colors.size(); i++) {
            creality_str_tool_colors.push_back(gcode_result.creality_complete_extruder_colors[i]);
        }
        m_gcode_viewer.refresh(gcode_result, creality_str_tool_colors);
    } else {
        m_gcode_viewer.refresh(gcode_result, str_tool_colors);
    }

    set_as_dirty();
    request_extra_frame();

    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " end";
    return true;
}

void GLCanvas3D::refresh_gcode_preview_render_paths()
{
    m_gcode_viewer.refresh_render_paths();
    set_as_dirty();
    request_extra_frame();
}

void GLCanvas3D::load_sla_preview()
{
    const SLAPrint* print = sla_print();
    if (m_canvas != nullptr && print != nullptr) {
        _set_current();
        // Release OpenGL data before generating new data.
        reset_volumes();
        _load_sla_shells();
        _update_sla_shells_outside_state();
        _set_warning_notification_if_needed(EWarning::SlaSupportsOutside);
    }
}

/*void GLCanvas3D::load_preview(const std::vector<std::string>& str_tool_colors, const std::vector<CustomGCode::Item>& color_print_values)
{
    const Print *print = this->fff_print();
    if (print == nullptr)
        return;

    _set_current();

    // Release OpenGL data before generating new data.
    this->reset_volumes();

    const BuildVolume &build_volume = m_bed.build_volume();
    _load_print_toolpaths(build_volume);
    _load_wipe_tower_toolpaths(build_volume, str_tool_colors);
    for (const PrintObject* object : print->objects())
        _load_print_object_toolpaths(*object, build_volume, str_tool_colors, color_print_values);

    _set_warning_notification_if_needed(EWarning::ToolpathOutside);
}*/

void GLCanvas3D::bind_event_handlers()
{
    if (m_canvas != nullptr) {
        m_canvas->Bind(wxEVT_SIZE, &GLCanvas3D::on_size, this);
        m_canvas->Bind(wxEVT_IDLE, &GLCanvas3D::on_idle, this);
        m_canvas->Bind(wxEVT_CHAR, &GLCanvas3D::on_char, this);
        m_canvas->Bind(wxEVT_KEY_DOWN, &GLCanvas3D::on_key, this);
        m_canvas->Bind(wxEVT_KEY_UP, &GLCanvas3D::on_key, this);
        m_canvas->Bind(wxEVT_MOUSEWHEEL, &GLCanvas3D::on_mouse_wheel, this);
        m_canvas->Bind(wxEVT_TIMER, &GLCanvas3D::on_timer, this);
        m_canvas->Bind(EVT_GLCANVAS_RENDER_TIMER, &GLCanvas3D::on_render_timer, this);
        m_toolbar_highlighter.set_timer_owner(m_canvas, 0);
        m_canvas->Bind(EVT_GLCANVAS_TOOLBAR_HIGHLIGHTER_TIMER, [this](wxTimerEvent&) { m_toolbar_highlighter.blink(); });
        m_gizmo_highlighter.set_timer_owner(m_canvas, 0);
        m_canvas->Bind(EVT_GLCANVAS_GIZMO_HIGHLIGHTER_TIMER, [this](wxTimerEvent&) { m_gizmo_highlighter.blink(); });
        m_canvas->Bind(wxEVT_LEFT_DOWN, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_LEFT_UP, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_MIDDLE_DOWN, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_MIDDLE_UP, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_RIGHT_DOWN, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_RIGHT_UP, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_MOTION, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_ENTER_WINDOW, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_LEAVE_WINDOW, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_LEFT_DCLICK, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_MIDDLE_DCLICK, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_RIGHT_DCLICK, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_PAINT, &GLCanvas3D::on_paint, this);
        m_canvas->Bind(wxEVT_SET_FOCUS, &GLCanvas3D::on_set_focus, this);
        m_canvas->Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent& evt) {
            wxGetApp().imgui()->reset_imgui_keyboard_state();
            ImGui::SetWindowFocus(nullptr);
            // Showing a dialog may send this event synchronously while the
            // active gizmo is still being initialized or torn down.
            set_as_dirty();
            request_extra_frame();
            evt.Skip();
        });
        m_canvas->Bind(EVT_MOUSE_SCHEME_CHANGED, [this](wxCommandEvent& e) {
            m_mouse_scheme = e.GetInt();
            this->set_as_dirty();
            this->render();
        });
        m_canvas->Bind(wxEVT_ACTIVATE, [this](wxActivateEvent& e) {
            if (!e.GetActive())
                wxGetApp().imgui()->reset_imgui_keyboard_state();
            e.Skip();
        });

        m_canvas->Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent& e) {
            auto* imgui = wxGetApp().imgui();
            imgui->reset_imgui_keyboard_state();
            if (!canvas_drag.owns(m_canvas)) {
                e.Skip();
                return;
            }

            // Capture was taken by another window. Finish the active tool at
            // its last point without sending a click or context menu to the scene.
            wxMouseEvent up = canvas_drag.release_event();
            canvas_drag.window = nullptr;
            imgui->update_mouse_data(up);
            if (!canvas_drag.imgui) {
                if (m_gizmos.is_dragging())
                    m_gizmos.on_mouse(up);
                else
                    m_gizmos.finish_paint_input_on_release(up);
                if (m_rectangle_selection.is_dragging())
                    m_rectangle_selection.stop_dragging();
                if (m_layers_editing.state == LayersEditing::Editing) {
                    m_layers_editing.state = LayersEditing::Unknown;
                    _stop_timer();
                    m_layers_editing.accept_changes(*this);
                } else if (m_mouse.drag.move_volume_idx != -1 && m_mouse.dragging) {
                    do_move(L("Move Object"));
                    post_event(SimpleEvent(EVT_GLCANVAS_MOUSE_DRAGGING_FINISHED));
                }
            }
            mouse_up_cleanup();
        });

        m_event_handlers_bound = true;

        m_canvas->Bind(wxEVT_GESTURE_PAN, &GLCanvas3D::on_gesture, this);
        m_canvas->Bind(wxEVT_GESTURE_ZOOM, &GLCanvas3D::on_gesture, this);
        m_canvas->Bind(wxEVT_GESTURE_ROTATE, &GLCanvas3D::on_gesture, this);
        m_canvas->EnableTouchEvents(wxTOUCH_ZOOM_GESTURE | wxTOUCH_ROTATE_GESTURE);
#if __WXOSX__
        initGestures(m_canvas->GetHandle(), m_canvas); // for UIPanGestureRecognizer allowedScrollTypesMask
#endif
    }
}

void GLCanvas3D::unbind_event_handlers()
{
    if (m_canvas != nullptr && m_event_handlers_bound) {
        canvas_drag.release(m_canvas);
        m_canvas->Unbind(wxEVT_SIZE, &GLCanvas3D::on_size, this);
        m_canvas->Unbind(wxEVT_IDLE, &GLCanvas3D::on_idle, this);
        m_canvas->Unbind(wxEVT_CHAR, &GLCanvas3D::on_char, this);
        m_canvas->Unbind(wxEVT_KEY_DOWN, &GLCanvas3D::on_key, this);
        m_canvas->Unbind(wxEVT_KEY_UP, &GLCanvas3D::on_key, this);
        m_canvas->Unbind(wxEVT_MOUSEWHEEL, &GLCanvas3D::on_mouse_wheel, this);
        m_canvas->Unbind(wxEVT_TIMER, &GLCanvas3D::on_timer, this);
        m_canvas->Unbind(EVT_GLCANVAS_RENDER_TIMER, &GLCanvas3D::on_render_timer, this);
        m_canvas->Unbind(wxEVT_LEFT_DOWN, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_LEFT_UP, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_MIDDLE_DOWN, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_MIDDLE_UP, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_RIGHT_DOWN, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_RIGHT_UP, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_MOTION, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_ENTER_WINDOW, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_LEAVE_WINDOW, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_LEFT_DCLICK, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_MIDDLE_DCLICK, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_RIGHT_DCLICK, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_PAINT, &GLCanvas3D::on_paint, this);
        m_canvas->Unbind(wxEVT_SET_FOCUS, &GLCanvas3D::on_set_focus, this);
        m_event_handlers_bound = false;

        m_canvas->Unbind(wxEVT_GESTURE_PAN, &GLCanvas3D::on_gesture, this);
        m_canvas->Unbind(wxEVT_GESTURE_ZOOM, &GLCanvas3D::on_gesture, this);
        m_canvas->Unbind(wxEVT_GESTURE_ROTATE, &GLCanvas3D::on_gesture, this);
    }
}

void GLCanvas3D::on_size(wxSizeEvent& evt)
{
    m_camera_transition.reset();
    m_paint_drain_input_refresh = true;
    m_dirty    = true;
    m_inresize = true;
    _refresh_if_shown_on_screen(); // The canvas refreshes in real-time when the size of the form changes, otherwise you will see the parent form
    m_inresize = false;
#ifdef __WXMSW__
    if (m_initialized && m_enable_render && _is_shown_on_screen())
        ::ValidateRect(static_cast<HWND>(m_canvas->GetHandle()), nullptr);
#endif
}

void GLCanvas3D::on_idle(wxIdleEvent& evt)
{
    const PaintProfiling::GuiWaitScope paint_wait_scope("canvas_idle");
    // Completion callbacks may change the input gate without a mouse event or frame.
    _update_cursor();
    if (!m_initialized)
        return;

    if (m_camera_transition && !_is_shown_on_screen())
        m_camera_transition.reset();

    if (wxGetApp().easy_mode() && m_canvas_type != ECanvasType::CanvasAssembleView) {
        m_dirty |= m_easymode_main_toolbar.update_items_state_simple();
        m_dirty |= m_object_manipulate_toolbar.update_items_state_simple(false);
    }        
    else
        m_dirty |= m_main_toolbar.update_items_state();
    
    // BBS: GUI refactor: GLToolbar
    m_dirty |= m_assemble_view_toolbar.update_items_state();
    // BBS
    // m_dirty |= wxGetApp().plater()->get_view_toolbar().update_items_state();
    _update_imgui_select_plate_toolbar();
    bool mouse3d_controller_applied = wxGetApp().plater()->get_mouse3d_controller().apply(wxGetApp().plater()->get_camera());
    m_dirty |= mouse3d_controller_applied;
    m_dirty |= wxGetApp().plater()->get_notification_manager()->update_notifications(*this);
    auto gizmo = wxGetApp().plater()->get_view3D_canvas3D()->get_gizmos_manager().get_current();
    if (gizmo != nullptr)
        m_dirty |= gizmo->update_items_state();

// for testing only
#if 1
    bool always_render = wxGetApp().app_config->get_bool("render_mode");
	if (always_render) {
        request_extra_frame();
        m_dirty |= always_render;
	}
#endif

#if ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT
    // ImGuiWrapper::m_requires_extra_frame may have been set by a render made outside of the OnIdle mechanism
    bool imgui_requires_extra_frame = wxGetApp().imgui()->requires_extra_frame();
    m_dirty |= imgui_requires_extra_frame;
#endif // ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT

    const auto* paint_gizmo = dynamic_cast<GLGizmoPainterBase*>(m_gizmos.get_current());
    const uint64_t drain_stroke = paint_gizmo ? paint_gizmo->gpu_paint_immutable_wait_display_id() : 0u;
    if (drain_stroke != m_paint_drain_display_stroke) {
        if (m_paint_drain_display_stroke != 0u)
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_wait_canvas result=finished wait_id=" << m_paint_drain_display_stroke
                    << " swap_count=" << m_paint_drain_present_count
                    << " idle_deferred=" << m_paint_drain_idle_deferred
                    << " external_paint_count=" << m_paint_drain_external_paint_count
                    << " auto_refresh_interval_ms=" << kGpuPaintImmutableWaitRefreshIntervalMs
                    << " input_refresh_unthrottled=1 cadence_hint_only=1";
            });
        m_paint_drain_display_stroke = drain_stroke;
        m_paint_drain_last_present_us = 0u;
        m_paint_drain_present_count = 0u;
        m_paint_drain_idle_deferred = 0u;
        m_paint_drain_external_paint_count = 0u;
        m_paint_drain_input_refresh = true;
        if (drain_stroke != 0u)
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_wait_canvas result=started wait_id=" << drain_stroke
                    << " auto_refresh_interval_ms=" << kGpuPaintImmutableWaitRefreshIntervalMs
                    << " gl_progress_independent=1 cadence_hint_only=1";
            });
    }
    if (!m_dirty)
        return;

    // Do not request another full canvas/swap for each private Page progress
    // tick. GUI event handling and owner-thread GL polling continue normally.
    // Mouse/keyboard/resize/expose and 3D navigation bypass this idle-only cap;
    // its key disappears before mandatory display acknowledgement is allowed.
    if (drain_stroke != 0u) {
        const int delay_ms = gpu_paint_immutable_wait_idle_refresh_delay_ms(
            PaintProfiling::timestamp_us(), m_paint_drain_last_present_us,
            m_paint_drain_input_refresh || mouse3d_controller_applied);
        if (delay_ms != 0) {
            ++m_paint_drain_idle_deferred;
            schedule_extra_frame(delay_ms);
            return;
        }
    }

#if ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT
    // this needs to be done here.
    // during the render launched by the refresh the value may be set again
    wxGetApp().imgui()->reset_requires_extra_frame();
#endif // ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT

    _refresh_if_shown_on_screen();

#if ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT
    bool need_extra_frame = m_extra_frame_requested || (m_extra_frames_to_render > 0) || mouse3d_controller_applied ||
                            imgui_requires_extra_frame || wxGetApp().imgui()->requires_extra_frame();
#else
    bool need_extra_frame = m_extra_frame_requested || (m_extra_frames_to_render > 0) || mouse3d_controller_applied;
#endif // ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT

    if (need_extra_frame) {
        m_dirty                 = true;
        m_extra_frame_requested = false;
        if (m_extra_frames_to_render > 0)
            --m_extra_frames_to_render;
        evt.RequestMore();
    } else
        m_dirty = false;
}

void GLCanvas3D::on_char(wxKeyEvent& evt)
{
    m_paint_drain_input_refresh = true;
    if (!m_initialized)
        return;

    // see include/wx/defs.h enum wxKeyCode
    int keyCode   = evt.GetKeyCode();
    int ctrlMask  = wxMOD_CONTROL;
    int shiftMask = wxMOD_SHIFT;

    auto imgui = wxGetApp().imgui();
    // ImGui asks for the keyboard whenever one of its windows has focus - the object tree right after
    // an object is clicked in it - and that swallowed Ctrl+C/V/X and Delete until a click elsewhere on
    // the plate took the focus away. Only a text field being edited should keep these shortcuts.
    const bool clipboard_shortcut = (evt.GetModifiers() & ctrlMask) != 0 &&
#ifdef __APPLE__
        (keyCode == 'c' || keyCode == 'C' || keyCode == 'v' || keyCode == 'V' || keyCode == 'x' || keyCode == 'X');
#else
        (keyCode == WXK_CONTROL_C || keyCode == WXK_CONTROL_V || keyCode == WXK_CONTROL_X);
#endif
    const bool delete_shortcut = evt.GetModifiers() == wxMOD_NONE &&
#ifdef __APPLE__
        (keyCode == WXK_DELETE || keyCode == WXK_BACK);
#else
        keyCode == WXK_DELETE;
#endif
    const bool object_shortcut = clipboard_shortcut || delete_shortcut;
    if (imgui->update_key_data(evt) && !(object_shortcut && !imgui->want_text_input())) {
        render();
        return;
    }

    bool                is_in_painting_mode   = false;
    GLGizmoPainterBase* current_gizmo_painter = dynamic_cast<GLGizmoPainterBase*>(get_gizmos_manager().get_current());
    if (current_gizmo_painter != nullptr) {
        is_in_painting_mode = true;
    }

    // BBS: add orient deactivate logic
    if (keyCode == WXK_ESCAPE && (_deactivate_arrange_menu() || _deactivate_orient_menu() || unregister_all_extra_render_event()))
        return;

    if (m_gizmos.on_char(evt))
        return;

    auto obj_list = wxGetApp().obj_list();
    if (obj_list->on_char(evt))
        return;

    if (m_gizmos.get_current_type() == GLGizmosManager::EType::MeshBoolean && (evt.GetModifiers() & ctrlMask) != 0) {
        switch (keyCode) {
#ifdef __APPLE__
        case 'a':
        case 'A':
#else
        case WXK_CONTROL_A:
#endif
            return;
        default: break;
        }
    }

    if ((evt.GetModifiers() & ctrlMask) != 0) {
        // CTRL is pressed
        switch (keyCode) {
#ifdef __APPLE__
        case 'a':
        case 'A':
#else  /* __APPLE__ */
        case WXK_CONTROL_A:
#endif /* __APPLE__ */
            if (!is_in_painting_mode && !m_layers_editing.is_enabled())
                post_event(SimpleEvent(EVT_GLCANVAS_SELECT_ALL));
            break;
#ifdef __APPLE__
        case 'c':
        case 'C':
#else  /* __APPLE__ */
        case WXK_CONTROL_C:
#endif /* __APPLE__ */
            if (!is_in_painting_mode)
                post_event(SimpleEvent(EVT_GLTOOLBAR_COPY));
            break;
#ifdef __APPLE__
        case 'm':
        case 'M':
#else  /* __APPLE__ */
        case WXK_CONTROL_M:
#endif /* __APPLE__ */
        {
#ifdef _WIN32
            if (wxGetApp().app_config->get("use_legacy_3DConnexion") == "true") {
#endif //_WIN32
#ifdef __APPLE__
                // On OSX use Cmd+Shift+M to "Show/Hide 3Dconnexion devices settings dialog"
                if ((evt.GetModifiers() & shiftMask) != 0) {
#endif // __APPLE__
                    Mouse3DController& controller = wxGetApp().plater()->get_mouse3d_controller();
                    controller.show_settings_dialog(!controller.is_settings_dialog_shown());
                    m_dirty = true;
#ifdef __APPLE__
                } else
                    // and Cmd+M to minimize application
                    wxGetApp().mainframe->Iconize();
#endif // __APPLE__
#ifdef _WIN32
            }
#endif //_WIN32
            break;
        }
#ifdef __APPLE__
        case 'v':
        case 'V':
#else  /* __APPLE__ */
        case WXK_CONTROL_V:
#endif /* __APPLE__ */
            if (!is_in_painting_mode)
                post_event(SimpleEvent(EVT_GLTOOLBAR_PASTE));
            break;

#ifdef __APPLE__
        case 'x':
        case 'X':
#else  /* __APPLE__ */
        case WXK_CONTROL_X:
#endif /* __APPLE__ */
            if (!is_in_painting_mode)
                post_event(SimpleEvent(EVT_GLTOOLBAR_CUT));
            break;

#ifdef __APPLE__
        case 'f':
        case 'F':
#else  /* __APPLE__ */
        case WXK_CONTROL_F:
#endif /* __APPLE__ */
            break;

#ifdef __APPLE__
        case 'y':
        case 'Y':
#else  /* __APPLE__ */
        case WXK_CONTROL_Y:
#endif /* __APPLE__ */
            if (m_canvas_type == CanvasView3D || m_canvas_type == CanvasAssembleView) {
                post_event(SimpleEvent(EVT_GLCANVAS_REDO));
            }
            break;
#ifdef __APPLE__
        case 'z':
        case 'Z':
#else  /* __APPLE__ */
        case WXK_CONTROL_Z:
#endif /* __APPLE__ */
            // only support redu/undo in CanvasView3D
            if (m_canvas_type == CanvasView3D || m_canvas_type == CanvasAssembleView) {
                post_event(SimpleEvent(EVT_GLCANVAS_UNDO));
            }
            break;

            // BBS
#ifdef __APPLE__
        case 'E':
        case 'e':
#else  /* __APPLE__ */
        case WXK_CONTROL_E:
#endif /* __APPLE__ */
        {
            m_labels.show(!m_labels.is_shown());
            m_dirty = true;
            break;
        }
        case '0': {
            reset_view();
            break;
        }
        case '1': {
            select_view("top");
            break;
        }
        case '2': {
            select_view("bottom");
            break;
        }
        case '3': {
            select_view("front");
            break;
        }
        case '4': {
            select_view("rear");
            break;
        }
        case '5': {
            select_view("left");
            break;
        }
        case '6': {
            select_view("right");
            break;
        }
        case '7': {
            select_plate();
            break;
        }

        // case WXK_BACK:
        // case WXK_DELETE:
#ifdef __APPLE__
        case 'd':
        case 'D':
#else  /* __APPLE__ */
        case WXK_CONTROL_D:
#endif /* __APPLE__ */
            post_event(SimpleEvent(EVT_GLTOOLBAR_DELETE_ALL));
            break;
#ifdef __APPLE__
        case 'k':
        case 'K':
#else  /* __APPLE__ */
        case WXK_CONTROL_K:
#endif /* __APPLE__ */
            post_event(SimpleEvent(EVT_GLTOOLBAR_CLONE));
            break;
        default: evt.Skip();
        }
    } else {
        switch (keyCode) {
        // case WXK_BACK:
        case WXK_DELETE: {
            post_event(SimpleEvent(EVT_GLTOOLBAR_DELETE));
            break;
        }
        // BBS
#ifdef __APPLE__
        case WXK_BACK: {
            post_event(SimpleEvent(EVT_GLTOOLBAR_DELETE));
            break;
        }
#endif
        case WXK_ESCAPE: {
            deselect_all();
            if(wxGetApp().easy_mode()) {
                _reset_simple_toolbar_item_state();
            }
            

            break;
        }
        case WXK_F5: {
            if (wxGetApp().mainframe->is_printer_view())
                wxGetApp().mainframe->load_printer_url();

            // if ((wxGetApp().is_editor() && !wxGetApp().plater()->model().objects.empty()) ||
            //     (wxGetApp().is_gcode_viewer() && !wxGetApp().plater()->get_last_loaded_gcode().empty()))
            //     post_event(SimpleEvent(EVT_GLCANVAS_RELOAD_FROM_DISK));
            break;
        }

        // BBS: use keypad to change extruder
        case '1': {
            if (!m_timer_set_color.IsRunning()) {
                m_timer_set_color.StartOnce(500);
                break;
            }
        }
        case '0': // Color logic for material 10
        case '2':
        case '3':
        case '4':
        case '5':
        case '6':
        case '7':
        case '8':
        case '9': {
            if (m_timer_set_color.IsRunning()) {
                if (keyCode < '7')
                    keyCode += 10;
                m_timer_set_color.Stop();
            }
            if (m_gizmos.get_current_type() != GLGizmosManager::MmuSegmentation) {
                const int extruder_id = keyCode - '0';
                if (m_canvas_type == ECanvasType::CanvasAssembleView)
                    wxGetApp().plater()->fill_color(extruder_id);
                else if (obj_list != nullptr)
                    obj_list->set_extruder_for_selected_items(extruder_id);
            }
            break;
        }

        // case '+': {
        //     if (dynamic_cast<Preview*>(m_canvas->GetParent()) != nullptr)
        //         post_event(wxKeyEvent(EVT_GLCANVAS_EDIT_COLOR_CHANGE, evt));
        //     else
        //         post_event(Event<int>(EVT_GLCANVAS_INCREASE_INSTANCES, +1));
        //     break;
        // }
        // case '-': {
        //     if (dynamic_cast<Preview*>(m_canvas->GetParent()) != nullptr)
        //         post_event(wxKeyEvent(EVT_GLCANVAS_EDIT_COLOR_CHANGE, evt));
        //     else
        //         post_event(Event<int>(EVT_GLCANVAS_INCREASE_INSTANCES, -1));
        //     break;
        // }
        case '?': {
            post_event(SimpleEvent(EVT_GLCANVAS_QUESTION_MARK));
            break;
        }
        case 'A':
        case 'a': {
            if ((evt.GetModifiers() & shiftMask) != 0) {
                PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
                if (plate && plate->has_objects_for_arrange()) {
                    post_event(SimpleEvent(EVT_GLCANVAS_ARRANGE_PARTPLATE));
                }
            } else {
                if (wxGetApp().plater()->model().objects.size() > 0) {
                    post_event(SimpleEvent(EVT_GLCANVAS_ARRANGE));
                }
            }

            break;
        }
        case 'r':
        case 'R': {
            if ((evt.GetModifiers() & shiftMask) != 0)
                post_event(SimpleEvent(EVT_GLCANVAS_ORIENT_PARTPLATE));
            else
                post_event(SimpleEvent(EVT_GLCANVAS_ORIENT));
            break;
        }
        // case 'B':
        // case 'b': { zoom_to_bed(); break; }
        case 'C':
        case 'c': {
            wxGetApp().toggle_show_gcode_window();
            m_dirty = true;
            request_extra_frame();
            break;
        }
        // case 'G':
        // case 'g': {
        //     if ((evt.GetModifiers() & shiftMask) != 0) {
        //         if (dynamic_cast<Preview*>(m_canvas->GetParent()) != nullptr)
        //             post_event(wxKeyEvent(EVT_GLCANVAS_JUMP_TO, evt));
        //     }
        //     break;
        // }
        case 'I':
        case 'i': {
            _update_camera_zoom(1.0);
            break;
        }
        // case 'K':
        // case 'k': { wxGetApp().plater()->get_camera().select_next_type(); m_dirty = true; break; }
        // case 'L':
        // case 'l': {
        // if (!m_main_toolbar.is_enabled()) {
        //     m_gcode_viewer.enable_legend(!m_gcode_viewer.is_legend_enabled());
        //     m_dirty = true;
        //     wxGetApp().plater()->update_preview_bottom_toolbar();
        // }
        // break;
        //}
        case 'O':
        case 'o': {
            _update_camera_zoom(-1.0);
            break;
        }
        // case 'Z':
        // case 'z': {
        //     if (!m_selection.is_empty())
        //         zoom_to_selection();
        //     else {
        //         if (!m_volumes.empty())
        //             zoom_to_volumes();
        //         else
        //             _zoom_to_box(m_gcode_viewer.get_paths_bounding_box());
        //     }
        //     break;
        // }
        default: {
            obj_list->on_char(evt);
            evt.Skip();
            break;
        }
        }
    }
}

class TranslationProcessor
{
    using UpAction   = std::function<void(void)>;
    using DownAction = std::function<void(const Vec3d&, bool, bool)>;

    UpAction   m_up_action{nullptr};
    DownAction m_down_action{nullptr};

    bool  m_running{false};
    Vec3d m_direction{Vec3d::UnitX()};

public:
    TranslationProcessor(UpAction up_action, DownAction down_action) : m_up_action(up_action), m_down_action(down_action) {}

    void process(wxKeyEvent& evt)
    {
        const int   keyCode = evt.GetKeyCode();
        wxEventType type    = evt.GetEventType();
        if (type == wxEVT_KEY_UP) {
            switch (keyCode) {
            case WXK_NUMPAD_LEFT:
            case WXK_LEFT:
            case WXK_NUMPAD_RIGHT:
            case WXK_RIGHT:
            case WXK_NUMPAD_UP:
            case WXK_UP:
            case WXK_NUMPAD_DOWN:
            case WXK_DOWN: {
                m_running = false;
                m_up_action();
                break;
            }
            default: {
                break;
            }
            }
        } else if (type == wxEVT_KEY_DOWN) {
            bool apply = false;

            switch (keyCode) {
            case WXK_SHIFT: {
                if (m_running)
                    apply = true;

                break;
            }
            case WXK_NUMPAD_LEFT:
            case WXK_LEFT: {
                m_direction = -Vec3d::UnitX();
                apply       = true;
                break;
            }
            case WXK_NUMPAD_RIGHT:
            case WXK_RIGHT: {
                m_direction = Vec3d::UnitX();
                apply       = true;
                break;
            }
            case WXK_NUMPAD_UP:
            case WXK_UP: {
                m_direction = Vec3d::UnitY();
                apply       = true;
                break;
            }
            case WXK_NUMPAD_DOWN:
            case WXK_DOWN: {
                m_direction = -Vec3d::UnitY();
                apply       = true;
                break;
            }
            default: {
                break;
            }
            }

            if (apply) {
                m_running = true;
                m_down_action(m_direction, evt.ShiftDown(), evt.CmdDown());
            }
        }
    }
};

void GLCanvas3D::on_key(wxKeyEvent& evt)
{
    m_paint_drain_input_refresh = true;
    static GLCanvas3D const*    thiz = nullptr;
    static TranslationProcessor translationProcessor(nullptr, nullptr);
    if (thiz != this) {
        thiz                 = this;
        translationProcessor = TranslationProcessor(
            [this]() {
                do_move(L("Tool Move"));
                m_gizmos.update_data();

                // BBS
                // wxGetApp().obj_manipul()->set_dirty();
                // Let the plater know that the dragging finished, so a delayed refresh
                // of the scene with the background processing data should be performed.
                post_event(SimpleEvent(EVT_GLCANVAS_MOUSE_DRAGGING_FINISHED));
                // updates camera target constraints
                refresh_camera_scene_box();
                m_dirty = true;
            },
            [this](const Vec3d& direction, bool slow, bool camera_space) {
                m_selection.setup_cache();
                double multiplier = slow ? 1.0 : 10.0;

                Vec3d displacement;
                if (camera_space) {
                    Eigen::Matrix<double, 3, 3, Eigen::DontAlign> inv_view_3x3 =
                        wxGetApp().plater()->get_camera().get_view_matrix().inverse().matrix().block(0, 0, 3, 3);
                    displacement     = multiplier * (inv_view_3x3 * direction);
                    displacement.z() = 0.0;
                } else
                    displacement = multiplier * direction;

                TransformationType trafo_type;
                trafo_type.set_relative();
                m_selection.translate(displacement, trafo_type);
                m_dirty = true;
            });
    }

    const int keyCode = evt.GetKeyCode();

    auto imgui = wxGetApp().imgui();
    if (imgui->update_key_data(evt)) {
        render();
    } else {
        if (!m_gizmos.on_key(evt)) {
            if (evt.GetEventType() == wxEVT_KEY_UP) {
                if (evt.ShiftDown() && evt.ControlDown() && keyCode == WXK_SPACE) {
#if !BBL_RELEASE_TO_PUBLIC
                    wxGetApp().plater()->toggle_render_statistic_dialog();
                    m_dirty = true;
#endif
                } else if ((evt.ShiftDown() && evt.ControlDown() && keyCode == WXK_RETURN) ||
                           evt.ShiftDown() && evt.AltDown() && keyCode == WXK_RETURN) {
                    wxGetApp().plater()->toggle_show_wireframe();
                    m_dirty = true;
                } else if (m_tab_down && keyCode == WXK_TAB && !evt.HasAnyModifiers()) {
                    // Enable switching between 3D and Preview with Tab
                    // m_canvas->HandleAsNavigationKey(evt);   // XXX: Doesn't work in some cases / on Linux
                    post_event(SimpleEvent(EVT_GLCANVAS_TAB));
                } else if (keyCode == WXK_TAB && evt.ShiftDown() && !evt.ControlDown() && !wxGetApp().is_gcode_viewer()) {
                    // Collapse side-panel with Shift+Tab
                    post_event(SimpleEvent(EVT_GLCANVAS_COLLAPSE_SIDEBAR));
                }
                /*else if (keyCode == WXK_SHIFT) {
                    translationProcessor.process(evt);

                    if (m_picking_enabled && m_rectangle_selection.is_dragging()) {
                        _update_selection_from_hover();
                        m_rectangle_selection.stop_dragging();
                        m_mouse.ignore_left_up = true;
                        m_dirty = true;
                    }
//                    set_cursor(Standard);
                }*/
                else if (keyCode == WXK_ALT) {
                    if (m_picking_enabled && m_rectangle_selection.is_dragging()) {
                        _update_selection_from_hover();
                        m_rectangle_selection.stop_dragging();
                        m_mouse.ignore_left_up = true;
                        m_dirty                = true;
                    }
                    //                    set_cursor(Standard);
                } else if (keyCode == WXK_CONTROL)
                    m_dirty = true;
                else if (m_gizmos.is_enabled() && !m_selection.is_empty() && m_canvas_type != CanvasAssembleView) {
                    translationProcessor.process(evt);

                    switch (keyCode) {
                    case WXK_NUMPAD_PAGEUP:
                    case WXK_PAGEUP:
                    case WXK_NUMPAD_PAGEDOWN:
                    case WXK_PAGEDOWN: {
                        do_rotate(L("Tool Rotate"));
                        m_gizmos.update_data();

                        // BBS
                        // wxGetApp().obj_manipul()->set_dirty();
                        // Let the plater know that the dragging finished, so a delayed refresh
                        // of the scene with the background processing data should be performed.
                        post_event(SimpleEvent(EVT_GLCANVAS_MOUSE_DRAGGING_FINISHED));
                        // updates camera target constraints
                        refresh_camera_scene_box();
                        m_dirty = true;

                        break;
                    }
                    default: {
                        break;
                    }
                    }
                }

                // BBS: add select view logic
                if (evt.ControlDown()) {
                    switch (keyCode) {
                    case '0':
                    case WXK_NUMPAD0: // 0 on numpad
                    {
                        reset_view();
                        break;
                    }
                    case '1':
                    case WXK_NUMPAD1: // 1 on numpad
                    {
                        select_view("top");
                        break;
                    }
                    case '2':
                    case WXK_NUMPAD2: // 2 on numpad
                    {
                        select_view("bottom");
                        break;
                    }
                    case '3':
                    case WXK_NUMPAD3: // 3 on numpad
                    {
                        select_view("front");
                        break;
                    }
                    case '4':
                    case WXK_NUMPAD4: // 4 on numpad
                    {
                        select_view("rear");
                        break;
                    }
                    case '5':
                    case WXK_NUMPAD5: // 5 on numpad
                    {
                        select_view("left");
                        break;
                    }
                    case '6':
                    case WXK_NUMPAD6: // 6 on numpad
                    {
                        select_view("right");
                        break;
                    }
                    case '7':
                    case WXK_NUMPAD7: // 7 on numpad
                    {
                        select_plate();
                        break;
                    }
                    default: break;
                    }
                }
            } else if (evt.GetEventType() == wxEVT_KEY_DOWN) {
                m_tab_down = keyCode == WXK_TAB && !evt.HasAnyModifiers();
                if (keyCode == WXK_SHIFT) {
                    translationProcessor.process(evt);

                    if (m_picking_enabled /*&& (m_gizmos.get_current_type() != GLGizmosManager::SlaSupports)*/) {
                        m_mouse.ignore_left_up = false;
                        //                        set_cursor(Cross);
                    }
                } else if (keyCode == WXK_ALT) {
                    if (m_picking_enabled /*&& (m_gizmos.get_current_type() != GLGizmosManager::SlaSupports)*/) {
                        m_mouse.ignore_left_up = false;
                        //                        set_cursor(Cross);
                    }
                } else if (keyCode == WXK_CONTROL)
                    m_dirty = true;
                else if (m_gizmos.is_enabled() && !m_selection.is_empty() && m_canvas_type != CanvasAssembleView &&
                         !wxGetApp().obj_list()->get_object_list_window_focus()) {
                    auto _do_rotate = [this](double angle_z_rad) {
                        m_selection.setup_cache();
                        m_selection.rotate(Vec3d(0.0, 0.0, angle_z_rad), TransformationType(TransformationType::World_Relative_Joint));
                        m_dirty = true;
                        //                        wxGetApp().obj_manipul()->set_dirty();
                    };

                    translationProcessor.process(evt);

                    switch (keyCode) {
                    case WXK_NUMPAD_PAGEUP:
                    case WXK_PAGEUP: {
                        _do_rotate(0.25 * M_PI);
                        break;
                    }
                    case WXK_NUMPAD_PAGEDOWN:
                    case WXK_PAGEDOWN: {
                        _do_rotate(-0.25 * M_PI);
                        break;
                    }
                    default: {
                        break;
                    }
                    }
                } else if (!m_gizmos.is_enabled()) {
                    // DoubleSlider navigation in Preview
                    if (m_canvas_type == CanvasPreview) {
                        IMSlider* m_layers_slider = get_gcode_viewer().get_layers_slider();
                        IMSlider* m_moves_slider  = get_gcode_viewer().get_moves_slider();
                        int       increment       = (evt.CmdDown() || evt.ShiftDown()) ? 5 : 1;
                        if (wxGetApp().obj_list()->get_object_list_window_focus()) {
                            wxGetApp().obj_list()->on_key(evt);
                        } else if ((evt.CmdDown() || evt.ShiftDown()) && evt.GetKeyCode() == 'G') {
                            m_layers_slider->show_go_to_layer(true);
                        } else if (keyCode == WXK_UP || keyCode == WXK_DOWN) {
                            int new_pos;
                            if (m_layers_slider->GetSelection() == ssHigher) {
                                new_pos = keyCode == WXK_UP ? m_layers_slider->GetHigherValue() + increment :
                                                              m_layers_slider->GetHigherValue() - increment;
                                m_layers_slider->SetHigherValue(new_pos);
                                m_moves_slider->SetHigherValue(m_moves_slider->GetMaxValue());
                            } else if (m_layers_slider->GetSelection() == ssLower) {
                                new_pos = keyCode == WXK_UP ? m_layers_slider->GetLowerValue() + increment :
                                                              m_layers_slider->GetLowerValue() - increment;
                                m_layers_slider->SetLowerValue(new_pos);
                            }
                        } else if (keyCode == WXK_LEFT) {
                            if (m_moves_slider->GetHigherValue() == m_moves_slider->GetMinValue() &&
                                (m_layers_slider->GetHigherValue() > m_layers_slider->GetMinValue())) {
                                m_layers_slider->SetHigherValue(m_layers_slider->GetHigherValue() - 1);
                                m_moves_slider->SetHigherValue(m_moves_slider->GetMaxValue());
                            } else {
                                m_moves_slider->SetHigherValue(m_moves_slider->GetHigherValue() - increment);
                            }
                        } else if (keyCode == WXK_RIGHT) {
                            if (m_moves_slider->GetHigherValue() == m_moves_slider->GetMaxValue() &&
                                (m_layers_slider->GetHigherValue() < m_layers_slider->GetMaxValue())) {
                                m_layers_slider->SetHigherValue(m_layers_slider->GetHigherValue() + 1);
                                m_moves_slider->SetHigherValue(m_moves_slider->GetMinValue());
                            } else {
                                m_moves_slider->SetHigherValue(m_moves_slider->GetHigherValue() + increment);
                            }
                        } else if (keyCode == WXK_HOME || keyCode == WXK_END) {
                            const int new_pos = keyCode == WXK_HOME ? m_moves_slider->GetMinValue() : m_moves_slider->GetMaxValue();
                            m_moves_slider->SetHigherValue(new_pos);
                            m_moves_slider->set_as_dirty();
                        }

                        if (m_layers_slider->is_dirty() && m_layers_slider->is_one_layer())
                            m_layers_slider->SetLowerValue(m_layers_slider->GetHigherValue());

                        m_dirty = true;
                    }
                } else if (m_gizmos.is_enabled() && m_canvas_type == CanvasView3D && !should_hide_easy_mode_scene_side_controls()) {
                    if (wxGetApp().obj_list()->get_object_list_window_focus()) {
                        wxGetApp().obj_list()->on_key(evt);

                    } else if (m_selection.is_empty()) {
                        if (keyCode == WXK_UP || keyCode == WXK_DOWN) {
                            IMSlider* cliper_slide = get_gcode_viewer().get_cliper_slider();
                            int       higher       = cliper_slide->GetHigherValue();
                            higher += ((keyCode == WXK_UP) ? 1 : -1);
                            cliper_slide->SetHigherValue(higher);
                            m_dirty = true;
                        }
                    }
                }
            }
        } else
            return;
    }

    if (keyCode != WXK_TAB && keyCode != WXK_LEFT && keyCode != WXK_UP && keyCode != WXK_RIGHT && keyCode != WXK_DOWN) {
        evt.Skip(); // Needed to have EVT_CHAR generated as well
    }
}

void GLCanvas3D::on_mouse_wheel(wxMouseEvent& evt)
{
    // An isolated test replay must not mix OS button state into its owned gesture.
    if (Test::enable_test && Test::gpu_paint_test_mouse_event_id != wxID_NONE &&
        evt.GetId() != Test::gpu_paint_test_mouse_event_id)
        return;
    if (evt.GetWheelRotation() == 0 || evt.GetWheelDelta() == 0)
        return;
    // Camera gestures can bypass the painter's on_mouse path. The hook is
    // atomic-only and performs no conversion or GUI-thread tree walk.
    if (evt.Dragging() || evt.GetWheelRotation() != 0 ||
        evt.LeftDown() || evt.RightDown() || evt.MiddleDown() ||
        evt.LeftUp() || evt.RightUp() || evt.MiddleUp()) {
        if (auto* painter = dynamic_cast<GLGizmoPainterBase*>(m_gizmos.get_current()))
            painter->pause_gpu_paint_optional_preparation();
    }
    m_paint_drain_input_refresh = true;
#ifdef WIN32
    // Try to filter out spurious mouse wheel events comming from 3D mouse.
    if (wxGetApp().plater()->get_mouse3d_controller().process_mouse_wheel()) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ":" << __LINE__ << "filter 3D mouse process_mouse_wheel";
        return;
    }
#endif

    if (!m_initialized)
        return;

    // Ignore the wheel events if the middle button is pressed.
    if (evt.MiddleIsDown())
        return;

#if ENABLE_RETINA_GL
    const float scale = m_retina_helper->get_scale_factor();
    evt.SetX(evt.GetX() * scale);
    evt.SetY(evt.GetY() * scale);
#endif

    if (get_prepare_toolbar_inset() > 0.0f && m_main_toolbar.is_enabled() && evt.GetWheelDelta() != 0 &&
        m_prepare_toolbar_tools_rect.Contains(evt.GetPosition())) {
        // Accumulate high-resolution wheel events into whole page turns.
        const double direction = evt.GetWheelAxis() == wxMOUSE_WHEEL_HORIZONTAL ? 1.0 : -1.0;
        m_prepare_toolbar_wheel_delta += direction * evt.GetWheelRotation() / evt.GetWheelDelta();
        const int pages = int(m_prepare_toolbar_wheel_delta);
        if (pages != 0) {
            m_prepare_toolbar_wheel_delta -= pages;
            m_main_toolbar.change_page(pages);
            set_as_dirty();
            request_extra_frames(2);
        }
        return;
    }

    if (wxGetApp().imgui()->update_mouse_data(evt)) {
        if (m_canvas_type == CanvasPreview) {
            IMSlider* m_layers_slider = get_gcode_viewer().get_layers_slider();
            IMSlider* m_moves_slider  = get_gcode_viewer().get_moves_slider();
            m_layers_slider->on_mouse_wheel(evt);
            m_moves_slider->on_mouse_wheel(evt);
        } else if (m_canvas_type == CanvasView3D && !should_hide_easy_mode_scene_side_controls()) {
            IMSlider* cliper = get_gcode_viewer().get_cliper_slider();
            cliper->on_mouse_wheel(evt);
        }
        render();
        m_dirty = true;
        return;
    }

#ifdef __WXMSW__
    // For some reason the Idle event is not being generated after the mouse scroll event in case of scrolling with the two fingers on the
    // touch pad, if the event is not allowed to be passed further. evt.Skip() used to trigger the needed screen refresh, but it does no
    // more. wxWakeUpIdle() seem to work now.
    wxWakeUpIdle();
#endif /* __WXMSW__ */

    // Performs layers editing updates, if enabled
    if (is_layers_editing_enabled()) {
        int object_idx_selected = m_selection.get_object_idx();
        if (object_idx_selected != -1) {
            // A volume is selected. Test, whether hovering over a layer thickness bar.
            if (m_layers_editing.bar_rect_contains(*this, (float) evt.GetX(), (float) evt.GetY())) {
                // Adjust the width of the selection.
                m_layers_editing.band_width = std::max(std::min(m_layers_editing.band_width * (1.0f + 0.1f * (float) evt.GetWheelRotation() /
                                                                                                          (float) evt.GetWheelDelta()),
                                                                10.0f),
                                                       1.5f);
                if (m_canvas != nullptr)
                    m_canvas->Refresh();

                return;
            }
        }
    }

    // Inform gizmos about the event so they have the opportunity to react.
    if (m_gizmos.on_mouse_wheel(evt))
        return;

    if (m_canvas_type == CanvasAssembleView && (evt.AltDown() || evt.CmdDown())) {
        float rotation = (float) evt.GetWheelRotation() / (float) evt.GetWheelDelta();
        if (evt.AltDown()) {
            auto* clipper = m_gizmos.m_assemble_view_data ? m_gizmos.m_assemble_view_data->model_objects_clipper() : nullptr;
            if (!clipper)
                return;
            auto clp_dist = clipper->get_position();
            clp_dist      = rotation < 0.f ? std::max(0., clp_dist - 0.01) : std::min(1., clp_dist + 0.01);
            clipper->set_position(clp_dist, true);
        } else if (evt.CmdDown()) {
            m_explosion_ratio = rotation < 0.f ? std::max(1., m_explosion_ratio - 0.01) : std::min(3., m_explosion_ratio + 0.01);
            if (m_explosion_ratio != GLVolume::explosion_ratio) {
                for (GLVolume* volume : m_volumes.volumes) {
                    volume->set_bounding_boxes_as_dirty();
                }
                GLVolume::explosion_ratio = m_explosion_ratio;
            }
        }
        return;
    }
    // Calculate the zoom delta and apply it to the current zoom factor
    if (evt.GetWheelDelta() == 0 || evt.GetWheelRotation() == 0)
        return;
    const double direction = wxGetApp().app_config->get_bool("reverse_mouse_wheel_zoom") ? -1.0 : 1.0;
    const Point mouse_pos(evt.GetX(), evt.GetY());
    _update_camera_zoom(direction * evt.GetWheelRotation() / evt.GetWheelDelta(), &mouse_pos);
}

void GLCanvas3D::on_timer(wxTimerEvent& evt)
{
    if (m_layers_editing.state == LayersEditing::Editing)
        _perform_layer_editing_action();
}

void GLCanvas3D::on_render_timer(wxTimerEvent& evt)
{
    // A scheduled frame must pass on_idle's dirty gate. In particular, surface
    // preview workers publish CPU results without generating mouse/UI events.
    m_dirty = true;
    wxWakeUpIdle();
}

void GLCanvas3D::on_set_color_timer(wxTimerEvent& evt)
{
    auto obj_list = wxGetApp().obj_list();
    if (m_gizmos.get_current_type() != GLGizmosManager::MmuSegmentation) {
        if (m_canvas_type == ECanvasType::CanvasAssembleView)
            wxGetApp().plater()->fill_color(1);
        else if (obj_list != nullptr)
            obj_list->set_extruder_for_selected_items(1);
    }
    m_timer_set_color.Stop();
}

void GLCanvas3D::schedule_extra_frame(int miliseconds)
{
    // Schedule idle event right now
    if (miliseconds == 0) {
        // We want to wakeup idle evnt but most likely this is call inside render cycle so we need to wait
        if (m_in_render)
            miliseconds = 33;
        else {
            m_dirty = true;
            wxWakeUpIdle();
            return;
        }
    }
    int remaining_time = m_render_timer.GetInterval();
    // Timer is not running
    if (!m_render_timer.IsRunning()) {
        m_render_timer.StartOnce(miliseconds);
        // Timer is running - restart only if new period is shorter than remaning period
    } else {
        if (miliseconds + 20 < remaining_time) {
            m_render_timer.Stop();
            m_render_timer.StartOnce(miliseconds);
        }
    }
}

#ifndef NDEBUG
// #define SLIC3R_DEBUG_MOUSE_EVENTS
#endif

#ifdef SLIC3R_DEBUG_MOUSE_EVENTS
std::string format_mouse_event_debug_message(const wxMouseEvent& evt)
{
    static int  idx = 0;
    char        buf[2048];
    std::string out;
    sprintf(buf, "Mouse Event %d - ", idx++);
    out = buf;

    if (evt.Entering())
        out += "Entering ";
    if (evt.Leaving())
        out += "Leaving ";
    if (evt.Dragging())
        out += "Dragging ";
    if (evt.Moving())
        out += "Moving ";
    if (evt.Magnify())
        out += "Magnify ";
    if (evt.LeftDown())
        out += "LeftDown ";
    if (evt.LeftUp())
        out += "LeftUp ";
    if (evt.LeftDClick())
        out += "LeftDClick ";
    if (evt.MiddleDown())
        out += "MiddleDown ";
    if (evt.MiddleUp())
        out += "MiddleUp ";
    if (evt.MiddleDClick())
        out += "MiddleDClick ";
    if (evt.RightDown())
        out += "RightDown ";
    if (evt.RightUp())
        out += "RightUp ";
    if (evt.RightDClick())
        out += "RightDClick ";

    sprintf(buf, "(%d, %d)", evt.GetX(), evt.GetY());
    out += buf;
    return out;
}
#endif /* SLIC3R_DEBUG_MOUSE_EVENTS */

void GLCanvas3D::on_gesture(wxGestureEvent& evt)
{
    m_paint_drain_input_refresh = true;
    if (!m_initialized || !_set_current())
        return;

    auto& camera = wxGetApp().plater()->get_camera();
    if (evt.GetEventType() == wxEVT_GESTURE_PAN) {
        m_camera_transition.reset();
        auto         p  = evt.GetPosition();
        auto         d  = static_cast<wxPanGestureEvent&>(evt).GetDelta();
        float        z  = 0;
        const Vec3d& p2 = _mouse_to_3d({p.x, p.y}, &z);
        const Vec3d& p1 = _mouse_to_3d({p.x - d.x, p.y - d.y}, &z);
        camera.set_target(camera.get_target() + p1 - p2);
    } else if (evt.GetEventType() == wxEVT_GESTURE_ZOOM) {
        const auto& gesture = static_cast<wxZoomGestureEvent&>(evt);
        if (evt.IsGestureStart()) {
            m_camera_transition.reset();
            m_pinch_start_zoom = camera.get_zoom();
        }
        const double previous_zoom = camera.get_zoom();
        camera.set_zoom(m_pinch_start_zoom * gesture.GetZoomFactor());
        if (camera.get_zoom() == previous_zoom)
            return;
        const auto from = camera.get_view();
        if (const auto center = _camera_zoom_center()) {
            if (m_camera_transition && (m_camera_transition->to.target - *center).squaredNorm() < 1e-14) {
                // Pinch scale follows the fingers while the focus moves independently.
                m_camera_transition->from.zoom = m_camera_transition->to.zoom = m_camera_transition->displayed.zoom = from.zoom;
            } else if ((from.target - *center).squaredNorm() >= 1e-14) {
                camera.set_target(*center);
                _start_camera_transition(from, std::chrono::milliseconds(160));
            }
        }
    } else if (evt.GetEventType() == wxEVT_GESTURE_ROTATE) {
        m_camera_transition.reset();
        PartPlate*    plate        = wxGetApp().plater()->get_partplate_list().get_curr_plate();
        bool          rotate_limit = current_printer_technology() != ptSLA;
        static double last_rotate  = 0;
        if (evt.IsGestureStart())
            last_rotate = 0;
        auto rotate = static_cast<wxRotateGestureEvent&>(evt).GetRotationAngle() - last_rotate;
        last_rotate += rotate;
        const auto* box = _selection_navigation_enabled() ? _camera_selection_box() : nullptr;
        if (box)
            camera.rotate_on_sphere_with_target(-rotate, 0, rotate_limit, box->center());
        else if (plate)
            camera.rotate_on_sphere_with_target(-rotate, 0, rotate_limit, camera.bed_rotation_target(plate->get_bounding_box().center()));
        else
            camera.rotate_on_sphere(-rotate, 0, rotate_limit);
    }
    m_dirty = true;
}

void GLCanvas3D::on_mouse(wxMouseEvent& evt)
{
    // An isolated test replay must not mix OS button state into its owned gesture.
    if (Test::enable_test && Test::gpu_paint_test_mouse_event_id != wxID_NONE &&
        evt.GetId() != Test::gpu_paint_test_mouse_event_id)
        return;

    const bool captured = canvas_drag.owns(m_canvas);
    // Crossing a child window is neither a release nor a new drag origin.
    // In particular, a Leave would make GLGizmoBase finish its grabber.
    if (captured && (evt.Entering() || evt.Leaving()))
        return;
    if (captured && evt.Moving()) {
        // A motion without any buttons means the matching Up was missed.
        // Finish at the last drag point without treating this as a new click.
        wxMouseEvent up = canvas_drag.release_event();
        up.SetId(evt.GetId());
        if (!canvas_drag.imgui)
            m_mouse.ignore_left_up = m_mouse.ignore_right_up = true;
        on_mouse(up);
        return;
    }
    if (captured && (evt.ButtonDown() || evt.ButtonDClick() || (evt.ButtonUp() && !evt.ButtonUp(canvas_drag.button))))
        return;
    if (captured && evt.Dragging())
        canvas_drag.last_position = evt.GetPosition();
    const bool scene_drag = captured && !canvas_drag.imgui;
    const bool imgui_drag = captured && canvas_drag.imgui;
    const bool ending_capture = captured && evt.ButtonUp(canvas_drag.button);
    Slic3r::ScopeGuard release_capture([this, ending_capture]() {
        if (ending_capture)
            canvas_drag.release(m_canvas);
    });

    _update_cursor();
    Slic3r::ScopeGuard cursor_guard([this]() { _update_cursor(); });
    (void) cursor_guard;

    // Camera gestures can bypass the painter's on_mouse path. The hook is
    // atomic-only and performs no conversion or GUI-thread tree walk.
    if (evt.Dragging() || evt.GetWheelRotation() != 0 ||
        evt.LeftDown() || evt.RightDown() || evt.MiddleDown() ||
        evt.LeftUp() || evt.RightUp() || evt.MiddleUp()) {
        if (auto* painter = dynamic_cast<GLGizmoPainterBase*>(m_gizmos.get_current()))
            painter->pause_gpu_paint_optional_preparation();
    }
    m_paint_drain_input_refresh = true;
    if (!m_initialized || !_set_current())
        return;

    if (evt.ButtonDown() || is_camera_rotate(evt) || is_camera_pan(evt))
        m_camera_transition.reset();

    // BBS: single snapshot
    Plater::SingleSnapshot single(wxGetApp().plater());

#if ENABLE_RETINA_GL
    const float scale = m_retina_helper->get_scale_factor();
    evt.SetX(evt.GetX() * scale);
    evt.SetY(evt.GetY() * scale);
#endif

    Point pos(evt.GetX(), evt.GetY());
    if (m_pressed_plate_action_id >= 0 && (!evt.LeftIsDown() || evt.Leaving())) {
        m_pressed_plate_action_id = -1;
        m_dirty = true;
    }

    ImGuiWrapper* imgui = wxGetApp().imgui();
    if (m_tooltip.is_in_imgui() && evt.LeftUp())
        // ignore left up events coming from imgui windows and not processed by them
        m_mouse.ignore_left_up = true;
    m_tooltip.set_in_imgui(false);
    if (evt.LeftDown()) {
        wxGetApp().obj_list()->set_object_list_window_focus(false);
    }
    bool imgui_consumed_mouse = imgui->update_mouse_data(evt);
    // A quick press can precede the hover frame. Give these floating buttons
    // the full click so paging cannot also change the selection in the scene.
    if (evt.LeftDown() && !captured && !imgui_consumed_mouse && wxGetApp().is_editor() && m_canvas_type != ECanvasType::CanvasAssembleView) {
        for (const char* name : {"##ai_chat_toggle", "##ai_chat_bubble", "##toolbar_previous_page", "##toolbar_next_page"}) {
            const auto* window = ImGui::FindWindowByName(name);
            if (window && window->Active && window->OuterRectClipped.Contains(ImGui::GetMousePos())) {
                imgui->new_frame();
                imgui_consumed_mouse = imgui->want_mouse();
                break;
            }
        }
    }
    if (imgui_consumed_mouse && (evt.LeftUp() || evt.RightUp()) &&
        m_gizmos.finish_paint_input_on_release(evt)) {
        mouse_up_cleanup(); m_mouse.position = pos.cast<double>(); return;
    }
    if (m_mouse.navigation_only_gesture &&
        (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())) {
        // An Up belongs to the navigation gesture even over a UI panel, or
        // after the pending commit has completed. Never reinterpret it as
        // model deselection, plate selection or a context-menu request.
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_pending_commit_input result=navigation_release"
                << " commit_pending=" << int(m_gizmos.wants_canvas_navigation_only())
                << " selection_preserved=1";
        });
        m_gizmos.finish_paint_input_on_release(evt);
        mouse_up_cleanup();
        m_mouse.position = pos.cast<double>();
        return;
    }
    if (m_mouse.navigation_only_gesture && evt.Moving() &&
        !evt.LeftIsDown() && !evt.MiddleIsDown() && !evt.RightIsDown())
        mouse_up_cleanup(); // Recover if the matching Up occurred outside Canvas.
    if (imgui_drag || (imgui_consumed_mouse && !scene_drag)) {
        // click on some imgui widgets
        if ((evt.LeftDown() || (evt.Moving() && (evt.AltDown() || evt.ShiftDown()))) && m_canvas != nullptr) {
            m_canvas->SetFocus();

            ImGuiWindow* object_window  = ImGui::FindWindowByName(wxGetApp().easy_mode() ? "##obj_drawer" : "##obj_tree");
            ImGuiWindow* hovered_window = ImGui::GetCurrentContext()->HoveredWindow;
            if (object_window != nullptr && hovered_window != nullptr && hovered_window->RootWindow == object_window) {
                if (!wxGetApp().obj_list()->get_left_panel_fold()) {
                    unregister_all_extra_render_event();
                }

                wxGetApp().obj_list()->set_object_list_window_focus(true);
            }
        }
        m_mouse.position = evt.Leaving() ? Vec2d(-1.0, -1.0) : pos.cast<double>();
        m_tooltip.set_in_imgui(true);
        render();
        // Custom ImGui title bars can drag without an active ImGui item.
        if (evt.LeftDown())
            canvas_drag.begin(m_canvas, evt, true);
#ifdef SLIC3R_DEBUG_MOUSE_EVENTS
        printf((format_mouse_event_debug_message(evt) + " - Consumed by ImGUI\n").c_str());
#endif /* SLIC3R_DEBUG_MOUSE_EVENTS */
        m_dirty = true;
        if (imgui_drag || evt.LeftDown())
            return;
        // do not return if dragging or tooltip not empty to allow for tooltip update
        // also, do not return if the mouse is moving and also is inside MM gizmo to allow update seed fill selection
        if (!m_mouse.dragging && m_tooltip.is_empty() && (m_gizmos.get_current_type() != GLGizmosManager::MmuSegmentation || !evt.Moving()))
            return;
    }

#ifdef __WXMSW__
    bool on_enter_workaround = false;
    if (!evt.Entering() && !evt.Leaving() && m_mouse.position.x() == -1.0) {
        // Workaround for SPE-832: There seems to be a mouse event sent to the window before evt.Entering()
        m_mouse.position = pos.cast<double>();
        render();
#ifdef SLIC3R_DEBUG_MOUSE_EVENTS
        printf((format_mouse_event_debug_message(evt) + " - OnEnter workaround\n").c_str());
#endif /* SLIC3R_DEBUG_MOUSE_EVENTS */
        on_enter_workaround = true;
    } else
#endif /* __WXMSW__ */
    {
#ifdef SLIC3R_DEBUG_MOUSE_EVENTS
        printf((format_mouse_event_debug_message(evt) + " - other\n").c_str());
#endif /* SLIC3R_DEBUG_MOUSE_EVENTS */
    }

    if (wxGetApp().easy_mode() && m_canvas_type != ECanvasType::CanvasAssembleView) {
        if (m_easymode_main_toolbar.on_mouse(evt, *this)) {
            if (m_easymode_main_toolbar.is_any_item_pressed())
                m_gizmos.reset_all_states(true);
            if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
                mouse_up_cleanup();
            m_mouse.set_start_position_3D_as_invalid();
            return;
        }

        if ((!m_selection.is_empty()) && m_object_manipulate_toolbar.on_mouse(evt, *this)) {
            if (m_object_manipulate_toolbar.is_any_item_pressed())
                m_gizmos.reset_all_states(true);
            if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
                mouse_up_cleanup();
            m_mouse.set_start_position_3D_as_invalid();
            return;
        }
    }
    else
    {
        if (m_main_toolbar.on_mouse(evt, *this)) {
            if (m_main_toolbar.is_any_item_pressed())
                m_gizmos.reset_all_states(true);
            if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
                mouse_up_cleanup();
            m_mouse.set_start_position_3D_as_invalid();
            return;
        }

        if (wxGetApp().plater()->get_process_toolbar().on_mouse(evt, *this)) {
            if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
                mouse_up_cleanup();
            m_mouse.set_start_position_3D_as_invalid();
            return;
        }
    }


    // BBS: GUI refactor: GLToolbar
    if (m_assemble_view_toolbar.on_mouse(evt, *this)) {
        if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
            mouse_up_cleanup();
        m_mouse.set_start_position_3D_as_invalid();
        return;
    }

    if (wxGetApp().plater()->get_collapse_toolbar().on_mouse(evt, *this)) {
        if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
            mouse_up_cleanup();
        m_mouse.set_start_position_3D_as_invalid();
        return;
    }

    // BBS
#if 0
    if (wxGetApp().plater()->get_view_toolbar().on_mouse(evt, *this)) {
        if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
            mouse_up_cleanup();
        m_mouse.set_start_position_3D_as_invalid();
        return;
    }
#endif

    for (GLVolume* volume : m_volumes.volumes) {
        volume->force_sinking_contours = false;
    }

    auto show_sinking_contours = [this]() {
        const Selection::IndicesList& idxs = m_selection.get_volume_idxs();
        for (unsigned int idx : idxs) {
            m_volumes.volumes[idx]->force_sinking_contours = true;
        }
        m_dirty = true;
    };

    // A scene refresh clears hover, and a press may arrive before the next
    // rendered frame. Resolve the press at its own coordinates, including gizmos.
    if (evt.LeftDown() && m_picking_enabled && !m_mouse.dragging && !m_gizmos.is_dragging() && !m_rectangle_selection.is_dragging()) {
        m_mouse.position = pos.cast<double>();
        _picking_pass();
    }

    const bool navigation_only = m_mouse.navigation_only_gesture ||
        m_gizmos.wants_canvas_navigation_only();
    if (!m_mouse.navigation_only_gesture && m_gizmos.on_mouse(evt)) {
        if (evt.ButtonDown() && (m_gizmos.is_dragging() || dynamic_cast<GLGizmoPainterBase*>(m_gizmos.get_current())))
            canvas_drag.begin(m_canvas, evt);
        if (m_gizmos.is_running()) {
            _deactivate_arrange_menu();
            _deactivate_orient_menu();
            _deactivate_layersediting_menu();
        }
        if (wxWindow::FindFocus() != m_canvas)
            // Grab keyboard focus for input in gizmo dialogs.
            m_canvas->SetFocus();

        if (evt.LeftDown()) {
            // Clear hover state in main toolbar
            wxMouseEvent evt2 = evt;
            evt2.SetEventType(wxEVT_MOTION);
            evt2.SetLeftDown(false);
            m_main_toolbar.on_mouse(evt2, *this);
        }

        if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
            mouse_up_cleanup();

        m_mouse.set_start_position_3D_as_invalid();
        m_mouse.position = pos.cast<double>();

        // It should be detection of volume change
        // Not only detection of some modifiers !!!
        if (evt.Dragging()) {
            GLGizmosManager::EType c = m_gizmos.get_current_type();
            if (current_printer_technology() == ptFFF && (fff_print()->config().print_sequence == PrintSequence::ByObject)) {
                if (c == GLGizmosManager::EType::Move || c == GLGizmosManager::EType::Scale || c == GLGizmosManager::EType::Rotate)
                    update_sequential_clearance();
            } else {
                if (c == GLGizmosManager::EType::Move || c == GLGizmosManager::EType::Scale || c == GLGizmosManager::EType::Rotate)
                    show_sinking_contours();
            }
        } else if (evt.LeftUp() && m_gizmos.get_current_type() == GLGizmosManager::EType::Scale &&
                   m_gizmos.get_current()->get_state() == GLGizmoBase::EState::On) {
            wxGetApp().obj_list()->selection_changed();
        }

        return;
    }

    bool any_gizmo_active = m_gizmos.get_current() != nullptr;

    int selected_object_idx      = m_selection.get_object_idx();
    int layer_editing_object_idx = is_layers_editing_enabled() ? selected_object_idx : -1;

    if (m_mouse.drag.move_requires_threshold && m_mouse.is_move_start_threshold_position_2D_defined() &&
        m_mouse.is_move_threshold_met(pos)) {
        m_mouse.drag.move_requires_threshold = false;
        m_mouse.set_move_start_threshold_position_2D_as_invalid();
    }

    if (evt.ButtonDown() && wxWindow::FindFocus() != m_canvas)
        // Grab keyboard focus on any mouse click event.
        m_canvas->SetFocus();

    if (navigation_only && (evt.LeftUp() || evt.RightUp() || evt.MiddleUp())) {
        mouse_up_cleanup();
        m_mouse.position = pos.cast<double>();
        return;
    }
    if (navigation_only && (evt.LeftDown() || evt.RightDown() || evt.MiddleDown() ||
                            evt.LeftDClick() || evt.RightDClick() || evt.MiddleDClick())) {
        canvas_drag.begin(m_canvas, evt);
        m_mouse.navigation_only_gesture = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_pending_commit_input result=navigation_begin"
                << " left=" << int(evt.LeftDown() || evt.LeftDClick())
                << " right=" << int(evt.RightDown() || evt.RightDClick())
                << " x=" << pos.x() << " y=" << pos.y()
                << " selection_preserved=1";
        });
        // A released paint stroke is still committing. Establish the normal
        // camera gesture origin without running volume selection/translation.
        m_mouse.position = pos.cast<double>();
        m_mouse.drag.move_volume_idx = -1;
        m_mouse.drag.start_position_2D = pos;
        m_mouse.drag.start_position_3D = Vec3d(double(pos(0)), double(pos(1)), 0.);
        m_layers_editing.state = LayersEditing::Unknown;
        return;
    }

    // on Windows, (left button down + shift) is used to move the bed;
    // on MacOS, (left button down + shift) is used to retangle select objects
    auto LeftIsDownWithoutKey = [](wxMouseEvent& evt) {
#ifdef __APPLE__
        return evt.LeftIsDown();
#else
        return evt.LeftIsDown() && !evt.HasAnyModifiers();
#endif // __APPLE__
    };
    auto isRectangleSelectable = [this](wxMouseEvent& evt) {
#if __APPLE__
        return evt.Dragging() && evt.ShiftDown() && evt.LeftIsDown();
#else
        if (m_mouse_scheme == 0) {
            // 方案1：左拖=框选
            return evt.Dragging() && !evt.ShiftDown() && evt.LeftIsDown();
        } else {
            // 方案2：Shift+左拖=框选
            return evt.Dragging() && evt.ShiftDown() && evt.LeftIsDown();
        }
#endif
    };

    bool b1 = evt.Dragging();
    bool b2 = evt.LeftIsDown();
    bool b3 = m_picking_enabled;
    bool b4 = m_rectangle_selection.is_dragging();

    if (evt.Entering()) {
        // #if defined(__WXMSW__) || defined(__linux__)
        //         // On Windows and Linux needs focus in order to catch key events
        //  Set focus in order to remove it from sidebar fields
        if (m_canvas != nullptr) {
            // Only set focus, if the top level window of this canvas is active.
            auto p = dynamic_cast<wxWindow*>(evt.GetEventObject());
            while (p->GetParent())
                p = p->GetParent();
            auto* top_level_wnd = dynamic_cast<wxTopLevelWindow*>(p);
            if (top_level_wnd && top_level_wnd->IsActive() && !wxGetApp().get_side_menu_popup_status())
                ; // m_canvas->SetFocus();
            m_mouse.position  = pos.cast<double>();
            m_tooltip_enabled = false;
            // 1) forces a frame render to ensure that m_hover_volume_idxs is updated even when the user right clicks while
            // the context menu is shown, ensuring it to disappear if the mouse is outside any volume and to
            // change the volume hover state if any is under the mouse
            // 2) when switching between 3d view and preview the size of the canvas changes if the side panels are visible,
            // so forces a resize to avoid multiple renders with different sizes (seen as flickering)
            _refresh_if_shown_on_screen();
            m_tooltip_enabled = true;
        }
        m_mouse.set_start_position_2D_as_invalid();
        // #endif
    } else if (evt.Leaving()) {
        // to remove hover on objects when the mouse goes out of this canvas
        m_mouse.position = Vec2d(-1.0, -1.0);
        m_dirty          = true;
    } else if (evt.LeftDClick()) {
        // MeshBoolean uses double click for selection workflow; do not switch sidebar panels.
        if (m_gizmos.get_current_type() == GLGizmosManager::MeshBoolean)
            return;

        // switch to object panel if double click on object, otherwise switch to global panel if double click on background
        if (selected_object_idx >= 0)
            post_event(SimpleEvent(EVT_GLCANVAS_SWITCH_TO_OBJECT));
        else
            post_event(SimpleEvent(EVT_GLCANVAS_SWITCH_TO_GLOBAL));
    } else if (!navigation_only && m_gizmos.get_current_type() != GLGizmosManager::MeshBoolean && isRectangleSelectable(evt) &&
               !m_rectangle_selection.is_dragging() && m_mouse.drag.move_volume_idx == -1 && m_hover_volume_idxs.empty() && m_picking_enabled &&
               m_layers_editing.state != LayersEditing::Editing &&
               // BBS: the assembly view has no rectangle selection. Starting it there would
               // latch m_rectangle_selection in the dragging state, because stop_dragging()
               // was skipped for CanvasAssembleView, and the picking pass would then keep
               // running the rectangular pass, leaving m_hover_volume_idxs empty forever.
               m_canvas_type != ECanvasType::CanvasAssembleView) // start rectangle selection.
    {
        auto t1 = evt.Dragging();
        auto t2 = evt.LeftIsDown();
        auto t3 = !m_rectangle_selection.is_dragging();
        auto t4 = m_hover_volume_idxs.empty();
        auto t5 = m_picking_enabled;
        auto t6 = m_layers_editing.state != LayersEditing::Editing;

        m_selection.set_volume_selection_mode(Selection::Instance);
        if (m_gizmos.get_current_type() != GLGizmosManager::FdmSupports && m_gizmos.get_current_type() != GLGizmosManager::Seam &&
            m_gizmos.get_current_type() != GLGizmosManager::Cut && m_gizmos.get_current_type() != GLGizmosManager::MmuSegmentation &&
            m_gizmos.get_current_type() != GLGizmosManager::BrimEars &&
            m_gizmos.get_current_type() != GLGizmosManager::FuzzySkin && !is_layers_editing_enabled()) {
            m_rectangle_selection.start_dragging(m_mouse.position,
                                                 evt.AltDown() ? GLSelectionRectangle::Deselect : GLSelectionRectangle::Select);
            m_dirty = true;
        }
    } else if (evt.LeftDown() || evt.RightDown() || evt.MiddleDown()) {
        // BBS: add orient deactivate logic
        if (!m_gizmos.on_mouse(evt)) {
            // the arrange menu need to be visible when left click the scene
            if (/*_deactivate_arrange_menu() ||*/ _deactivate_orient_menu())
                return;
        }

        // move object operation is forbidden when render clone preview
        if (m_extra_render_callbacks[static_cast<size_t>(ERenderEvent::ObjectCloneOptions)] ||
            m_extra_render_callbacks[static_cast<size_t>(ERenderEvent::FillBedOptions)]) {
            return;
        }

        // Only presses accepted by the scene reach this point. Capture before
        // the first motion, even if it lands directly over a native panel.
        canvas_drag.begin(m_canvas, evt);
        m_mouse.position = pos.cast<double>();
        m_mouse.drag.start_position_2D = pos;
        m_mouse.drag.start_position_3D = Vec3d(pos.x(), pos.y(), 0.0);
        if (evt.LeftDown() && m_canvas_type == CanvasView3D && m_picking_enabled && !is_layers_editing_enabled()) {
            m_pressed_plate_action_id = GetHoverId();
            if (m_pressed_plate_action_id >= 0)
                m_dirty = true;
        }

        // If user pressed left or right button we first check whether this happened on a volume or not.
        m_layers_editing.state = LayersEditing::Unknown;
        if (layer_editing_object_idx != -1 && m_layers_editing.bar_rect_contains(*this, pos(0), pos(1))) {
            // A volume is selected and the mouse is inside the layer thickness bar.
            // Start editing the layer height.
            m_layers_editing.state = LayersEditing::Editing;
            _perform_layer_editing_action(&evt);
        }

        else {
            // BBS: define Alt key to enable volume selection mode
            m_selection.set_volume_selection_mode(evt.AltDown() ? Selection::Volume : Selection::Instance);
            if (m_gizmos.get_current_type() != GLGizmosManager::MeshBoolean && evt.LeftDown() && m_moving && m_hover_volume_idxs.empty() &&
                !m_rectangle_selection.is_dragging() && m_picking_enabled && m_layers_editing.state != LayersEditing::Editing &&
                // BBS: no rectangle selection in the assembly view (see the note above).
                m_canvas_type != ECanvasType::CanvasAssembleView) {
                if (/*m_gizmos.get_current_type() != GLGizmosManager::SlaSupports
                    &&*/ m_gizmos.get_current_type() != GLGizmosManager::FdmSupports &&
                    m_gizmos.get_current_type() != GLGizmosManager::Seam && m_gizmos.get_current_type() != GLGizmosManager::Cut &&
                    m_gizmos.get_current_type() != GLGizmosManager::MmuSegmentation &&
                    m_gizmos.get_current_type() != GLGizmosManager::BrimEars &&
                    m_gizmos.get_current_type() != GLGizmosManager::FuzzySkin) {
                    m_rectangle_selection.start_dragging(m_mouse.position, GLSelectionRectangle::Select);
                    m_dirty = true;
                }
            } else {
                // Select volume in this 3D canvas.
                // Don't deselect a volume if layer editing is enabled or any gizmo is active. We want the object to stay selected
                // during the scene manipulation.

                // BBS: mark the selection origin so the assembly guide tree follows
                // canvas clicks (and clears when the canvas is clicked empty).
                if (m_canvas_type == ECanvasType::CanvasAssembleView && evt.LeftDown() && m_assembly_steps) {
                    m_assembly_steps->set_selection_origin(
                        !m_hover_volume_idxs.empty() ? SelectionOrigin::GLVolume : SelectionOrigin::None);
                }

                if (m_picking_enabled && (!any_gizmo_active || !evt.CmdDown()) && (!m_hover_volume_idxs.empty())) {
                    m_zoom_plate_id = {};
                    if (evt.LeftDown() && !m_hover_volume_idxs.empty()) {
                        if (m_canvas_type == ECanvasType::CanvasAssembleView && m_assembly_steps)
                            m_assembly_steps->set_selection_origin(SelectionOrigin::GLVolume);
                        int  volume_idx       = get_first_hover_volume_idx();
                        bool already_selected = m_selection.contains_volume(volume_idx);
                        bool ctrl_down        = evt.CmdDown();

                        Selection::IndicesList curr_idxs = m_selection.get_volume_idxs();

                        if (already_selected && ctrl_down)
                            m_selection.remove(volume_idx);
                        else {
                            m_selection.add(volume_idx, !ctrl_down, true);
                            m_mouse.drag.move_requires_threshold = !already_selected;
                            if (already_selected)
                                m_mouse.set_move_start_threshold_position_2D_as_invalid();
                            else
                                m_mouse.drag.move_start_threshold_position_2D = pos;
                        }

                        // propagate event through callback
                        if (curr_idxs != m_selection.get_volume_idxs()) {
                            if (m_selection.is_empty())
                                update_gizmo_after_selection_cleared(m_gizmos);
                            else
                                m_gizmos.refresh_on_off_state();

                            m_gizmos.update_data();
                            post_event(SimpleEvent(EVT_GLCANVAS_OBJECT_SELECT));
                            m_dirty = true;

                            // BBS: keep the assembly guide tree in sync with the canvas selection.
                            if (m_canvas_type == ECanvasType::CanvasAssembleView && m_assembly_steps)
                                m_assembly_steps->sync_tree_ui_selection_from_canvas();
                        }
                    }
                }

                if (!m_hover_volume_idxs.empty()) {
                    if (evt.LeftDown() && m_moving_enabled && m_mouse.drag.move_volume_idx == -1) {
                        // Only accept the initial position, if it is inside the volume bounding box.
                        int           volume_idx  = get_first_hover_volume_idx();
                        BoundingBoxf3 volume_bbox = m_volumes.volumes[volume_idx]->transformed_bounding_box();
                        volume_bbox.offset(1.0);
                        const bool is_cut_connector_selected = m_selection.is_any_connector();
                        if ((!any_gizmo_active || !evt.CmdDown()) && volume_bbox.contains(m_mouse.scene_position) &&
                            !is_cut_connector_selected) {
                            m_volumes.volumes[volume_idx]->hover = GLVolume::HS_None;
                            // The dragging operation is initiated.
                            m_mouse.drag.move_volume_idx = volume_idx;
                            m_selection.setup_cache();
                            m_mouse.drag.start_position_3D                  = m_mouse.scene_position;
                            m_sequential_print_clearance_first_displacement = true;
                            m_moving                                        = true;
                        }
                    }
                }
            }
        }
    } else if (!navigation_only && evt.Dragging() && LeftIsDownWithoutKey(evt) && m_mouse.drag.move_volume_idx != -1 &&
               m_layers_editing.state == LayersEditing::Unknown) {
        if (m_canvas_type != ECanvasType::CanvasAssembleView) {
            if (!m_mouse.drag.move_requires_threshold) {
                m_mouse.dragging = true;
                Vec3d cur_pos    = m_mouse.drag.start_position_3D;
                // we do not want to translate objects if the user just clicked on an object while pressing shift to remove it from the
                // selection and then drag
                if (m_selection.contains_volume(m_mouse.drag.move_volume_idx)) {
                    const Camera& camera = wxGetApp().plater()->get_camera();
                    if (std::abs(camera.get_dir_forward()(2)) < EPSILON) {
                        // side view -> move selected volumes orthogonally to camera view direction
                        Linef3 ray = mouse_ray(pos);
                        Vec3d  dir = ray.unit_vector();
                        // finds the intersection of the mouse ray with the plane parallel to the camera viewport and passing throught the
                        // starting position use ray-plane intersection see i.e.
                        // https://en.wikipedia.org/wiki/Line%E2%80%93plane_intersection algebric form in our case plane normal and ray
                        // direction are the same (orthogonal view) when moving to perspective camera the negative z unit axis of the camera
                        // needs to be transformed in world space and used as plane normal
                        Vec3d inters = ray.a + (m_mouse.drag.start_position_3D - ray.a).dot(dir) / dir.squaredNorm() * dir;
                        // vector from the starting position to the found intersection
                        Vec3d inters_vec = inters - m_mouse.drag.start_position_3D;

                        Vec3d camera_right = camera.get_dir_right();
                        Vec3d camera_up    = camera.get_dir_up();

                        // finds projection of the vector along the camera axes
                        double projection_x = inters_vec.dot(camera_right);
                        double projection_z = inters_vec.dot(camera_up);

                        // apply offset
                        cur_pos = m_mouse.drag.start_position_3D + projection_x * camera_right + projection_z * camera_up;
                    } else {
                        // Generic view
                        // Get new position at the same Z of the initial click point.
                        float z0 = 0.0f;
                        float z1 = 1.0f;
                        cur_pos = Linef3(_mouse_to_3d(pos, &z0), _mouse_to_3d(pos, &z1)).intersect_plane(m_mouse.drag.start_position_3D(2));
                    }
                }

                TransformationType trafo_type;
                trafo_type.set_relative();
                m_selection.translate(cur_pos - m_mouse.drag.start_position_3D, trafo_type);
                if (current_printer_technology() == ptFFF && (fff_print()->config().print_sequence == PrintSequence::ByObject))
                    update_sequential_clearance();
                // BBS
                // wxGetApp().obj_manipul()->set_dirty();
                m_dirty = true;
            }
        }
    } else if (isRectangleSelectable(evt) && m_picking_enabled && m_rectangle_selection.is_dragging()) {
        // BBS not in assemble view
        if (m_canvas_type != ECanvasType::CanvasAssembleView) {
            // The selection framebuffer must stay inside the visible viewport.
            const Size size = get_canvas_size();
            m_rectangle_selection.dragging(Vec2d(std::clamp<double>(pos.x(), 0, size.get_width()),
                                                 std::clamp<double>(pos.y(), 0, size.get_height())));
            m_dirty = true;
        }
    } else if (evt.Dragging() || is_camera_rotate(evt) || is_camera_pan(evt)) {
        m_mouse.dragging = true;

        if (m_layers_editing.state != LayersEditing::Unknown && layer_editing_object_idx != -1) {
            if (m_layers_editing.state == LayersEditing::Editing) {
                _perform_layer_editing_action(&evt);
                m_mouse.position = pos.cast<double>();
            }
        }
        // do not process the dragging if the left mouse was set down in another canvas
        else if (is_camera_rotate(evt)) {
            // Right click rotation of the mouse
            if (m_mouse.is_start_position_3D_defined()) {
                const Vec3d rot           = (Vec3d(pos.x(), pos.y(), 0.) - m_mouse.drag.start_position_3D) * (PI * TRACKBALLSIZE / 180.);
                Camera&     camera        = wxGetApp().plater()->get_camera();
                const auto* selection_box = _camera_selection_box();
                const bool focus_selection = selection_box && _selection_navigation_enabled();
                if (this->m_canvas_type == ECanvasType::CanvasAssembleView || m_gizmos.get_current_type() == GLGizmosManager::FdmSupports ||
                    m_gizmos.get_current_type() == GLGizmosManager::Seam ||
                    m_gizmos.get_current_type() == GLGizmosManager::MmuSegmentation ||
                    m_gizmos.get_current_type() == GLGizmosManager::FuzzySkin) {
                    const Vec3d pivot = selection_box ? selection_box->center() : volumes_bounding_box().center();
                    const Vec3d rotate_target = focus_selection ? pivot : camera.bed_rotation_target(pivot);
                    camera.rotate_on_sphere_with_target(rot.x(), rot.y(), false, rotate_target);
                } else {
                    if (wxGetApp().app_config->get_bool("use_free_camera")) {
                        // Virtual track ball (similar to the 3DConnexion mouse).
                        const Vec3d rotate_target = focus_selection ? selection_box->center() : camera.get_target();
                        camera.rotate_local_with_target(Vec3d(rot.y(), rot.x(), 0.), rotate_target);
                    } else {
                        // Forces camera right vector to be parallel to XY plane in case it has been misaligned using the 3D mouse free
                        // rotation. It is cheaper to call this function right away instead of testing
                        // wxGetApp().plater()->get_mouse3d_controller().connected(), which checks an atomics (flushes CPU caches). See GH
                        // issue #3816.
                        bool rotate_limit = current_printer_technology() != ptSLA;

                        camera.recover_from_free_camera();
                        if (focus_selection) {
                            camera.rotate_on_sphere_with_target(rot.x(), rot.y(), rotate_limit, selection_box->center());
                        } else if (evt.ControlDown() || evt.CmdDown()) {
                            if ((m_rotation_center.x() == 0.f) && (m_rotation_center.y() == 0.f) && (m_rotation_center.z() == 0.f)) {
                                auto  canvas_w = float(get_canvas_size().get_width());
                                auto  canvas_h = float(get_canvas_size().get_height());
                                Point screen_center(canvas_w / 2, canvas_h / 2);
                                m_rotation_center    = _mouse_to_3d(screen_center);
                                m_rotation_center(2) = 0.f;
                            }
                            camera.rotate_on_sphere_with_target(rot.x(), rot.y(), rotate_limit,
                                                                camera.bed_rotation_target(m_rotation_center));
                        } else {
                            Vec3d rotate_target = Vec3d::Zero();
                            if (selection_box)
                                rotate_target = selection_box->center();
                            else if (PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_curr_plate())
                                rotate_target = plate->get_bounding_box().center();
                            else if (m_canvas_type != CanvasPreview)
                                rotate_target = volumes_bounding_box().center();

                            if (!rotate_target.isZero())
                                camera.rotate_on_sphere_with_target(rot.x(), rot.y(), rotate_limit,
                                                                    camera.bed_rotation_target(rotate_target));
                            else
                                camera.rotate_on_sphere(rot.x(), rot.y(), rotate_limit);
                        }
                    }
                }

                m_dirty                 = true;
                m_mouse.ignore_right_up = true;
            } else {
                // only use right click
                m_mouse.ignore_right_up = false;
            }
            m_camera_movement              = true;
            m_mouse.drag.start_position_3D = Vec3d((double) pos(0), (double) pos(1), 0.0);

        } else if (is_camera_pan(evt)) {
            // If dragging over blank area with right button, pan.
            if (m_mouse.is_start_position_2D_defined()) {
                // get point in model space at Z = 0
                float        z       = 0.0f;
                const Vec3d& cur_pos = _mouse_to_3d(pos, &z);
                Vec3d        orig    = _mouse_to_3d(m_mouse.drag.start_position_2D, &z);
                Camera&      camera  = wxGetApp().plater()->get_camera();
                if (this->m_canvas_type != ECanvasType::CanvasAssembleView) {
                    if (wxGetApp().app_config->get_bool("use_free_camera"))
                        // Forces camera right vector to be parallel to XY plane in case it has been misaligned using the 3D mouse free
                        // rotation. It is cheaper to call this function right away instead of testing
                        // wxGetApp().plater()->get_mouse3d_controller().connected(), which checks an atomics (flushes CPU caches). See GH
                        // issue #3816.
                        camera.recover_from_free_camera();
                }
                camera.update_target_y_offset(orig - cur_pos);
                camera.set_target(camera.get_target() + orig - cur_pos);
                m_dirty                 = true;
                m_mouse.ignore_right_up = true;
            }

            m_camera_movement              = true;
            m_mouse.drag.start_position_2D = pos;
        }
    } else if ((evt.LeftUp() || evt.MiddleUp() || evt.RightUp()) || (m_camera_movement && !is_camera_rotate(evt) && !is_camera_pan(evt))) {
        m_mouse.position = pos.cast<double>();

        if (evt.LeftUp()) {
            m_rotation_center(0) = m_rotation_center(1) = m_rotation_center(2) = 0.f;
        }

        if (m_layers_editing.state != LayersEditing::Unknown) {
            m_layers_editing.state = LayersEditing::Unknown;
            _stop_timer();
            m_layers_editing.accept_changes(*this);
        } else if (m_mouse.drag.move_volume_idx != -1 && m_mouse.dragging) {
            do_move(L("Move Object"));
            // BBS
            // wxGetApp().obj_manipul()->set_dirty();
            // Let the plater know that the dragging finished, so a delayed refresh
            // of the scene with the background processing data should be performed.
            post_event(SimpleEvent(EVT_GLCANVAS_MOUSE_DRAGGING_FINISHED));
        } else if (evt.LeftUp() && m_picking_enabled && m_rectangle_selection.is_dragging() &&
                   m_layers_editing.state != LayersEditing::Editing && !this->is_layers_editing_enabled()) { // stop rectangle selection.
            // BBS: don't use alt as de-select
            if (m_canvas_type != ECanvasType::CanvasAssembleView)
                _update_selection_from_hover();
            // BBS: always release the rectangle state. Leaving it latched would keep the
            // rectangular picking pass running and disable single-volume picking forever.
            m_rectangle_selection.stop_dragging();
        } else if (evt.LeftUp() && !m_mouse.ignore_left_up && !m_mouse.dragging && m_mouse.drag.move_volume_idx == -1 && m_hover_volume_idxs.empty() &&
                   m_hover_plate_idxs.empty() && !is_layers_editing_enabled()) {
            // deselect and propagate event through callback
            if ((!any_gizmo_active || !evt.CmdDown()) && m_picking_enabled)
                deselect_all();
        }
        // BBS Select plate in this 3D canvas.
        else if (evt.LeftUp() && !m_mouse.dragging && m_mouse.drag.move_volume_idx == -1 && m_picking_enabled && !m_hover_plate_idxs.empty() && (m_canvas_type == CanvasView3D) &&
                 !is_layers_editing_enabled()) {
            const int hover_idx = m_hover_plate_idxs.front();
            auto* plater = wxGetApp().plater();
            const int current_plate = plater->get_partplate_list().get_curr_plate_index();
            const int current_surface = current_plate * PartPlate::GRABBER_COUNT + PartPlate::e_at_unlock_triangle;
            auto* object_list = wxGetApp().obj_list();
            const bool selection_unchanged = hover_idx == current_surface && !any_gizmo_active &&
                m_hover_volume_idxs.empty() && m_selection.is_empty() && object_list->GetSelectedItemsCount() == 1 &&
                object_list->GetSelection() == object_list->GetModel()->GetItemByPlateId(current_plate);
            bool plate_selected = selection_unchanged;
            if (!selection_unchanged) {
                plate_selected = plater->select_plate_by_hover_id(hover_idx) == 0;
                if (m_gizmos.get_current_type() != GLGizmosManager::MeshBoolean && m_hover_volume_idxs.empty())
                    deselect_all();
            }
            if (plate_selected && hover_idx % PartPlate::GRABBER_COUNT == PartPlate::e_at_unlock_triangle &&
                plater->get_partplate_list().get_curr_plate_index() == hover_idx / PartPlate::GRABBER_COUNT) {
                if (auto* plate = plater->get_partplate_list().get_curr_plate())
                    m_zoom_plate_id = plate->id();
            }
        } else if (evt.RightUp() && !is_layers_editing_enabled()) {
            // A camera drag must not select the previously hovered object or open
            // a context menu when the release lands over the sidebar.
            const Size size = get_canvas_size();
            if (m_mouse.dragging || m_mouse.ignore_right_up || pos.x() < 0 || pos.y() < 0 ||
                pos.x() >= size.get_width() || pos.y() >= size.get_height() ||
                m_gizmos.get_current_type() == GLGizmosManager::MeshBoolean) {
                mouse_up_cleanup();
                return;
            }

            // forces a frame render to ensure that m_hover_volume_idxs is updated even when the user right clicks while
            // the context menu is already shown
            render();
            if (!m_hover_volume_idxs.empty()) {
                // if right clicking on volume, propagate event through callback (shows context menu)
                int volume_idx = get_first_hover_volume_idx();
                if (!m_volumes.volumes[volume_idx]->is_wipe_tower                       // no context menu for the wipe tower
                    /*&& m_gizmos.get_current_type() != GLGizmosManager::SlaSupports*/) // disable context menu when the gizmo is open
                {
                    // forces the selection of the volume
                    /* m_selection.add(volume_idx); // #et_FIXME_if_needed
                     * To avoid extra "Add-Selection" snapshots,
                     * call add() with check_for_already_contained=true
                     * */
                    m_selection.add(volume_idx, true, true);
                    m_gizmos.refresh_on_off_state();
                    post_event(SimpleEvent(EVT_GLCANVAS_OBJECT_SELECT));
                    m_gizmos.update_data();
                    // BBS
                    // wxGetApp().obj_manipul()->set_dirty();
                    // forces a frame render to update the view before the context menu is shown
                    render();
                }
            }

            // BBS change plate selection
            if (!m_hover_plate_idxs.empty() && (m_canvas_type == CanvasView3D) && !m_mouse.dragging) {
                int hover_idx = m_hover_plate_idxs.front();
                wxGetApp().plater()->select_plate_by_hover_id(hover_idx, true);
                /* Do not unselect when the right mouse button pops up
                if (m_hover_volume_idxs.empty())
                    deselect_all();
                    */
                render();
            }

            Vec2d logical_pos = pos.cast<double>();
#if ENABLE_RETINA_GL
            const float factor = m_retina_helper->get_scale_factor();
            logical_pos        = logical_pos.cwiseQuotient(Vec2d(factor, factor));
#endif // ENABLE_RETINA_GL

            if (!m_mouse.ignore_right_up) {
                // BBS post right click event
                if (!m_hover_plate_idxs.empty()) {
                    post_event(RBtnPlateEvent(EVT_GLCANVAS_PLATE_RIGHT_CLICK, {logical_pos, m_hover_plate_idxs.front()}));
                } else {
                    // do not post the event if the user is panning the scene
                    // or if right click was done over the wipe tower
                    bool post_right_click_event = m_hover_volume_idxs.empty() ||
                                                  !m_volumes.volumes[get_first_hover_volume_idx()]->is_wipe_tower;
                    if (post_right_click_event)
                        post_event(RBtnEvent(EVT_GLCANVAS_RIGHT_CLICK, {logical_pos, m_hover_volume_idxs.empty()}));
                }
            }
        }

        mouse_up_cleanup();
    } else if (evt.Moving()) {
        m_mouse.position = pos.cast<double>();
        // updates gizmos overlay
        if (m_selection.is_empty())
            update_gizmo_after_selection_cleared(m_gizmos);

        m_dirty = true;
    } else
        evt.Skip();

    // Detection of doubleclick on text to open emboss edit window
    auto type = m_gizmos.get_current_type();
    if (evt.LeftDClick() && !m_hover_volume_idxs.empty() &&
        (type == GLGizmosManager::EType::Undefined || type == GLGizmosManager::EType::Move || type == GLGizmosManager::EType::Rotate ||
         type == GLGizmosManager::EType::Scale || type == GLGizmosManager::EType::Emboss || type == GLGizmosManager::EType::Svg)) {
        for (int hover_volume_id : m_hover_volume_idxs) {
            const GLVolume& hover_gl_volume = *m_volumes.volumes[hover_volume_id];
            int             object_idx      = hover_gl_volume.object_idx();
            if (object_idx < 0 || static_cast<size_t>(object_idx) >= m_model->objects.size())
                continue;
            const ModelObject* hover_object     = m_model->objects[object_idx];
            int                hover_volume_idx = hover_gl_volume.volume_idx();
            if (hover_volume_idx < 0 || static_cast<size_t>(hover_volume_idx) >= hover_object->volumes.size())
                continue;
            const ModelVolume* hover_volume = hover_object->volumes[hover_volume_idx];

            if (hover_volume->text_configuration.has_value()) {
                m_selection.add_volumes(Selection::EMode::Volume, {(unsigned) hover_volume_id});
                if (type != GLGizmosManager::EType::Emboss)
                    m_gizmos.open_gizmo(GLGizmosManager::EType::Emboss);
                wxGetApp().obj_list()->update_selections();
                return;
            } else if (hover_volume->emboss_shape.has_value()) {
                m_selection.add_volumes(Selection::EMode::Volume, {(unsigned) hover_volume_id});
                if (type != GLGizmosManager::EType::Svg)
                    m_gizmos.open_gizmo(GLGizmosManager::EType::Svg);
                wxGetApp().obj_list()->update_selections();
                return;
            }
        }
    }

    if (m_moving)
        show_sinking_contours();

#ifdef __WXMSW__
    if (on_enter_workaround)
        m_mouse.position = Vec2d(-1., -1.);
#endif /* __WXMSW__ */
}

void GLCanvas3D::on_paint(wxPaintEvent& evt)
{
    if (m_paint_drain_display_stroke != 0u)
        ++m_paint_drain_external_paint_count;
    m_paint_drain_input_refresh = true;
    const PaintProfiling::GuiWaitScope paint_wait_scope("canvas_paint");
    if (m_initialized) {
#ifdef __WXMSW__
        // Idle events are not dispatched during the Windows resize modal loop,
        // so render immediately to avoid blank frames.
        _refresh_if_shown_on_screen();
        m_dirty = m_extra_frames_to_render > 0;
#else
        m_dirty = true;
#endif
    } else {
        // Call render directly, so it gets initialized immediately, not from On Idle handler.
        this->render();
    }
}

void GLCanvas3D::force_set_focus() { m_canvas->SetFocus(); };

void GLCanvas3D::on_set_focus(wxFocusEvent& evt)
{
    m_tooltip_enabled = false;
    if (m_canvas_type == ECanvasType::CanvasPreview) {
        // update thumbnails and update plate toolbar
        wxGetApp().plater()->update_all_plate_thumbnails();
        _update_imgui_select_plate_toolbar();
    }
    _refresh_if_shown_on_screen();
    m_tooltip_enabled        = true;
    m_is_touchpad_navigation = wxGetApp().app_config->get_bool("camera_navigation_style");
}

bool GLCanvas3D::is_camera_rotate(const wxMouseEvent& evt) const
{
    if (m_is_touchpad_navigation) {
        return evt.Moving() && evt.AltDown() && !evt.ShiftDown();
    } else {
#if __APPLE__
        if (m_mouse_scheme == 0) {
            return evt.Dragging() && (evt.RightIsDown() || evt.LeftIsDown()) && !evt.HasAnyModifiers();
        } else {
            return evt.Dragging() && evt.LeftIsDown();
        }
#else
        if (m_mouse_scheme == 0) {
            return evt.Dragging() && evt.RightIsDown();
        } else {
            return evt.Dragging() && evt.LeftIsDown();
        }
#endif
    }
}

bool GLCanvas3D::is_camera_pan(const wxMouseEvent& evt) const
{
    if (m_is_touchpad_navigation) {
        return evt.Moving() && evt.ShiftDown() && !evt.AltDown();
    } else {
#if __APPLE__
        if (m_mouse_scheme == 0) {
            // 方案1：- control+单击：移动视角
            return evt.Dragging() && (evt.MiddleIsDown() || evt.RawControlDown());
        } else {
            // 方案2：鼠标右键
            return evt.Dragging() && (evt.MiddleIsDown() || evt.RightIsDown());
        }
#else
        if (m_mouse_scheme == 0) {
            // 方案1：shift+鼠标左键：移动视角
            return evt.Dragging() && (evt.MiddleIsDown() || (evt.ShiftDown() && evt.LeftIsDown()));
        } else {
            // 方案2：鼠标右键
            return evt.Dragging() && (evt.MiddleIsDown() || evt.RightIsDown());
        }
#endif
    }
}

Size GLCanvas3D::get_canvas_size() const
{
    int w = 0;
    int h = 0;

    if (m_canvas != nullptr)
        m_canvas->GetSize(&w, &h);
    w = std::max(0, w - m_sidebar_underlay_width);

#if ENABLE_RETINA_GL
    const float factor = m_retina_helper->get_scale_factor();
    w *= factor;
    h *= factor;
#else
    const float factor = 1.0f;
#endif

    return Size(w, h, factor);
}

Vec2d GLCanvas3D::get_local_mouse_position() const
{
    if (m_canvas == nullptr)
        return Vec2d::Zero();

    if (Test::enable_test) {
        // Synthesized wx events and cursor rendering must use the same canvas coordinates.
        if (!m_mouse.position.allFinite() || m_mouse.position.cwiseAbs().maxCoeff() == DBL_MAX)
            return Vec2d(-1.0, -1.0);
        return m_mouse.position;
    }

    wxPoint      mouse_pos = m_canvas->ScreenToClient(wxGetMousePosition());
    const double factor =
#if ENABLE_RETINA_GL
        m_retina_helper->get_scale_factor();
#else
        1.0;
#endif
    return Vec2d(factor * mouse_pos.x, factor * mouse_pos.y);
}

void GLCanvas3D::do_move(const std::string& snapshot_type)
{
    if (m_model == nullptr)
        return;

    const bool in_assembly_view = m_canvas_type == ECanvasType::CanvasAssembleView;

    if (!snapshot_type.empty())
        wxGetApp().plater()->take_snapshot(snapshot_type);

    if (m_selection.is_wipe_tower()) {
        const GLVolume* tower = m_selection.get_first_volume();
        WipeTowerInfo position;
        position.m_plate_idx = tower->object_idx() - 1000;
        position.m_pos = tower->get_volume_offset().head<2>();
        // The tower stays on screen while the background update is pending.
        for (const auto& item : *m_scene_raycaster.get_raycasters(SceneRaycaster::EType::Volume)) {
            if (item->get_raycaster() == tower->mesh_raycaster.get()) {
                item->set_transform(tower->world_matrix());
                break;
            }
        }
        position.apply_wipe_tower();
        m_selection.notify_instance_update(-1, 0); // Invalidate this plate's slice and thumbnails.
        _set_warning_notification(EWarning::ObjectClashed, check_volumes_outside_state() == ModelInstancePVS_Partly_Outside);
        reset_sequential_print_clearance();
        m_dirty = true;
        post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
        return;
    }

    std::set<std::pair<int, int>> done; // keeps track of modified instances
    bool                          object_moved = false;

    // BBS: support wipe-tower for multi-plates
    int                n_plates = wxGetApp().plater()->get_partplate_list().get_plate_count();
    std::vector<Vec3d> wipe_tower_origins(n_plates, Vec3d::Zero());

    Selection::EMode selection_mode = m_selection.get_mode();

    for (const GLVolume* v : m_volumes.volumes) {
        int object_idx   = v->object_idx();
        int instance_idx = v->instance_idx();
        int volume_idx   = v->volume_idx();

        if (volume_idx < 0)
            continue;

        std::pair<int, int> done_id(object_idx, instance_idx);

        if (0 <= object_idx && object_idx < (int) m_model->objects.size()) {
            done.insert(done_id);

            // Move instances/volumes
            ModelObject* model_object = m_model->objects[object_idx];
            if (model_object != nullptr) {
                if (selection_mode == Selection::Instance) {
                    if (in_assembly_view)
                        model_object->instances[instance_idx]->set_assemble_transformation(v->get_instance_transformation());
                    else
                        model_object->instances[instance_idx]->set_transformation(v->get_instance_transformation());
                }
                else if (selection_mode == Selection::Volume) {
                    ModelVolume* model_volume = model_object->volumes[volume_idx];
                    if (in_assembly_view) {
                        if (model_volume->get_assemble_transformation() != v->get_volume_transformation())
                            model_volume->set_assemble_transformation(v->get_volume_transformation());
                    } else if (model_volume->get_transformation() != v->get_volume_transformation()) {
                        model_volume->set_transformation(v->get_volume_transformation());
                        // BBS: backup
                        Slic3r::save_object_mesh(*model_object);
                    }
                }

                object_moved = true;
                model_object->invalidate_bounding_box();
            }
        } else if (object_idx >= 1000 && object_idx < 1000 + n_plates) {
            // Move a wipe tower proxy.
            wipe_tower_origins[object_idx - 1000] = v->get_volume_offset();
        }
    }

    if (!in_assembly_view) {
        // BBS: notify instance updates to part plater list
        m_selection.notify_instance_update(-1, 0);

        // Fixes flying instances. Assembly coordinates are independent from the
        // print bed and may intentionally leave parts floating.
        for (const std::pair<int, int>& i : done) {
            ModelObject* m       = m_model->objects[i.first];
            const double shift_z = m->get_instance_min_z(i.second);
            // BBS: don't call translate if the z is zero
            if (m->instances[i.second]->auto_drop && shift_z != 0.0 &&
                (current_printer_technology() == ptSLA || shift_z > SINKING_Z_THRESHOLD)) {
                const Vec3d shift(0.0, 0.0, -shift_z);
                m_selection.translate(i.first, i.second, shift);
                m->translate_instance(i.second, shift);
                // BBS: notify instance updates to part plater list
                m_selection.notify_instance_update(i.first, i.second);
            }
            wxGetApp().obj_list()->update_info_items(static_cast<size_t>(i.first));
        }
        // BBS: nofity object list to update
        wxGetApp().plater()->sidebar().obj_list()->update_plate_values_for_items();

        if (object_moved)
            post_event(SimpleEvent(EVT_GLCANVAS_INSTANCE_MOVED));

        // BBS: support wipe-tower for multi-plates
        for (int plate_id = 0; plate_id < wipe_tower_origins.size(); plate_id++) {
            Vec3d& wipe_tower_origin = wipe_tower_origins[plate_id];
            if (wipe_tower_origin == Vec3d::Zero())
                continue;

            WipeTowerInfo position;
            position.m_plate_idx = plate_id;
            position.m_pos = wipe_tower_origin.head<2>();
            position.apply_wipe_tower();
        }

        reset_sequential_print_clearance();
    }

    _try_update_selected_keyframe();

    m_dirty = true;
}

void GLCanvas3D::do_rotate(const std::string& snapshot_type)
{
    if (m_model == nullptr)
        return;

    const bool in_assembly_view = m_canvas_type == ECanvasType::CanvasAssembleView;

    if (!snapshot_type.empty())
        wxGetApp().plater()->take_snapshot(snapshot_type);

    // stores current min_z of instances
    std::map<std::pair<int, int>, double> min_zs;
    for (int i = 0; !in_assembly_view && i < static_cast<int>(m_model->objects.size()); ++i) {
        const ModelObject* obj = m_model->objects[i];
        for (int j = 0; j < static_cast<int>(obj->instances.size()); ++j) {
            if (snapshot_type == L("Gizmo-Place on Face") && m_selection.get_object_idx() == i) {
                // This means we are flattening this object. In that case pretend
                // that it is not sinking (even if it is), so it is placed on bed
                // later on (whatever is sinking will be left sinking).
                min_zs[{i, j}] = SINKING_Z_THRESHOLD;
            } else
                min_zs[{i, j}] = obj->instance_bounding_box(j).min.z();
        }
    }

    std::set<std::pair<int, int>> done; // keeps track of modified instances

    Selection::EMode selection_mode = m_selection.get_mode();

    for (const GLVolume* v : m_volumes.volumes) {
        const int object_idx = v->object_idx();
        if (object_idx < 0 || (int) m_model->objects.size() <= object_idx)
            continue;

        const int instance_idx = v->instance_idx();
        const int volume_idx   = v->volume_idx();

        if (volume_idx < 0)
            continue;

        done.insert(std::pair<int, int>(object_idx, instance_idx));

        // Rotate instances/volumes.
        ModelObject* model_object = m_model->objects[object_idx];
        if (model_object != nullptr) {
            if (selection_mode == Selection::Instance) {
                if (in_assembly_view)
                    model_object->instances[instance_idx]->set_assemble_transformation(v->get_instance_transformation());
                else
                    model_object->instances[instance_idx]->set_transformation(v->get_instance_transformation());
            }
            else if (selection_mode == Selection::Volume) {
                ModelVolume* model_volume = model_object->volumes[volume_idx];
                if (in_assembly_view) {
                    if (model_volume->get_assemble_transformation() != v->get_volume_transformation())
                        model_volume->set_assemble_transformation(v->get_volume_transformation());
                } else if (model_volume->get_transformation() != v->get_volume_transformation()) {
                    model_volume->set_transformation(v->get_volume_transformation());
                    // BBS: backup
                    Slic3r::save_object_mesh(*model_object);
                }
            }
            model_object->invalidate_bounding_box();
        }
    }

    if (!in_assembly_view) {
        // BBS: notify instance updates to part plater list
        m_selection.notify_instance_update(-1, -1);

        // Fixes sinking/flying instances. Assembly coordinates have no bed constraint.
        for (const std::pair<int, int>& i : done) {
            ModelObject* m = m_model->objects[i.first];

            // BBS: don't call translate if the z is zero
            const double shift_z = m->get_instance_min_z(i.second);
            // leave sinking instances as sinking
            if (m->instances[i.second]->auto_drop && shift_z != 0.0 &&
                (min_zs.find({i.first, i.second})->second >= SINKING_Z_THRESHOLD || shift_z > SINKING_Z_THRESHOLD)) {
                const Vec3d shift(0.0, 0.0, -shift_z);
                m_selection.translate(i.first, i.second, shift);
                m->translate_instance(i.second, shift);
                // BBS: notify instance updates to part plater list
                m_selection.notify_instance_update(i.first, i.second);
            }

            wxGetApp().obj_list()->update_info_items(static_cast<size_t>(i.first));
        }
        // BBS: nofity object list to update
        wxGetApp().plater()->sidebar().obj_list()->update_plate_values_for_items();
    }

    if (!in_assembly_view && !done.empty())
        post_event(SimpleEvent(EVT_GLCANVAS_INSTANCE_ROTATED));

    _try_update_selected_keyframe();

    m_dirty = true;
}

void GLCanvas3D::do_scale(const std::string& snapshot_type)
{
    if (m_model == nullptr)
        return;

    const bool in_assembly_view = m_canvas_type == ECanvasType::CanvasAssembleView;

    if (!snapshot_type.empty())
        wxGetApp().plater()->take_snapshot(snapshot_type);

    // stores current min_z of instances
    std::map<std::pair<int, int>, double> min_zs;
    if (!in_assembly_view && !snapshot_type.empty()) {
        for (int i = 0; i < static_cast<int>(m_model->objects.size()); ++i) {
            const ModelObject* obj = m_model->objects[i];
            for (int j = 0; j < static_cast<int>(obj->instances.size()); ++j) {
                min_zs[{i, j}] = obj->instance_bounding_box(j).min.z();
            }
        }
    }

    std::set<std::pair<int, int>> done; // keeps track of modified instances

    Selection::EMode selection_mode = m_selection.get_mode();

    for (const GLVolume* v : m_volumes.volumes) {
        const int object_idx = v->object_idx();
        if (object_idx < 0 || (int) m_model->objects.size() <= object_idx)
            continue;

        const int instance_idx = v->instance_idx();
        const int volume_idx   = v->volume_idx();

        if (volume_idx < 0)
            continue;

        done.insert(std::pair<int, int>(object_idx, instance_idx));

        // Rotate instances/volumes
        ModelObject* model_object = m_model->objects[object_idx];
        if (model_object != nullptr) {
            if (selection_mode == Selection::Instance) {
                if (in_assembly_view)
                    model_object->instances[instance_idx]->set_assemble_transformation(v->get_instance_transformation());
                else
                    model_object->instances[instance_idx]->set_transformation(v->get_instance_transformation());
            }
            else if (selection_mode == Selection::Volume) {
                ModelInstance* model_instance = model_object->instances[instance_idx];
                ModelVolume*   model_volume   = model_object->volumes[volume_idx];
                if (in_assembly_view) {
                    model_instance->set_assemble_transformation(v->get_instance_transformation());
                    if (model_volume->get_assemble_transformation() != v->get_volume_transformation())
                        model_volume->set_assemble_transformation(v->get_volume_transformation());
                } else if (model_volume->get_transformation() != v->get_volume_transformation()) {
                    model_instance->set_transformation(v->get_instance_transformation());
                    model_volume->set_transformation(v->get_volume_transformation());
                    // BBS: backup
                    Slic3r::save_object_mesh(*model_object);
                }
            }
            model_object->invalidate_bounding_box();
        }
    }

    if (!in_assembly_view) {
        // BBS: notify instance updates to part plater list
        m_selection.notify_instance_update(-1, -1);

        // Fixes sinking/flying instances. Assembly coordinates have no bed constraint.
        for (const std::pair<int, int>& i : done) {
            ModelObject* m = m_model->objects[i.first];

            // BBS: don't call translate if the z is zero
            double shift_z = m->get_instance_min_z(i.second);
            // leave sinking instances as sinking
            if (m->instances[i.second]->auto_drop && shift_z != 0.0 &&
                (min_zs.empty() || min_zs.find({i.first, i.second})->second >= SINKING_Z_THRESHOLD || shift_z > SINKING_Z_THRESHOLD)) {
                Vec3d shift(0.0, 0.0, -shift_z);
                m_selection.translate(i.first, i.second, shift);
                m->translate_instance(i.second, shift);
                // BBS: notify instance updates to part plater list
                m_selection.notify_instance_update(i.first, i.second);
            }
            wxGetApp().obj_list()->update_info_items(static_cast<size_t>(i.first));
        }
        // BBS: nofity object list to update
        wxGetApp().plater()->sidebar().obj_list()->update_plate_values_for_items();
        // BBS: notify object info update
        wxGetApp().plater()->show_object_info();
    }

    if (!in_assembly_view && !done.empty())
        post_event(SimpleEvent(EVT_GLCANVAS_INSTANCE_SCALED));

    _try_update_selected_keyframe();

    m_dirty = true;
}

void GLCanvas3D::do_center()
{
    if (m_model == nullptr)
        return;

    m_selection.center();
}

void GLCanvas3D::do_center_plate(const int plate_idx)
{
    if (m_model == nullptr)
        return;

    m_selection.center_plate(plate_idx);
}

void GLCanvas3D::do_mirror(const std::string& snapshot_type)
{
    if (m_model == nullptr)
        return;

    const bool in_assembly_view = m_canvas_type == ECanvasType::CanvasAssembleView;

    if (!snapshot_type.empty())
        wxGetApp().plater()->take_snapshot(snapshot_type);

    // stores current min_z of instances
    std::map<std::pair<int, int>, double> min_zs;
    if (!in_assembly_view && !snapshot_type.empty()) {
        for (int i = 0; i < static_cast<int>(m_model->objects.size()); ++i) {
            const ModelObject* obj = m_model->objects[i];
            for (int j = 0; j < static_cast<int>(obj->instances.size()); ++j) {
                min_zs[{i, j}] = obj->instance_bounding_box(j).min.z();
            }
        }
    }

    std::set<std::pair<int, int>> done; // keeps track of modified instances

    Selection::EMode selection_mode = m_selection.get_mode();

    for (const GLVolume* v : m_volumes.volumes) {
        int object_idx = v->object_idx();
        if (object_idx < 0 || (int) m_model->objects.size() <= object_idx)
            continue;

        int instance_idx = v->instance_idx();
        int volume_idx   = v->volume_idx();

        done.insert(std::pair<int, int>(object_idx, instance_idx));

        // Mirror instances/volumes
        ModelObject* model_object = m_model->objects[object_idx];
        if (model_object != nullptr) {
            if (selection_mode == Selection::Instance) {
                if (in_assembly_view)
                    model_object->instances[instance_idx]->set_assemble_transformation(v->get_instance_transformation());
                else
                    model_object->instances[instance_idx]->set_transformation(v->get_instance_transformation());
            }
            else if (selection_mode == Selection::Volume) {
                ModelVolume* model_volume = model_object->volumes[volume_idx];
                if (in_assembly_view) {
                    if (model_volume->get_assemble_transformation() != v->get_volume_transformation())
                        model_volume->set_assemble_transformation(v->get_volume_transformation());
                } else if (model_volume->get_transformation() != v->get_volume_transformation()) {
                    model_volume->set_transformation(v->get_volume_transformation());
                    // BBS: backup
                    Slic3r::save_object_mesh(*model_object);
                }
            }

            model_object->invalidate_bounding_box();
        }
    }

    if (!in_assembly_view) {
        // BBS: notify instance updates to part plater list
        m_selection.notify_instance_update(-1, -1);

        // Fixes sinking/flying instances. Assembly coordinates have no bed constraint.
        for (const std::pair<int, int>& i : done) {
            ModelObject* m = m_model->objects[i.first];

            // BBS: don't call translate if the z is zero
            double shift_z = m->get_instance_min_z(i.second);
            // leave sinking instances as sinking
            if (m->instances[i.second]->auto_drop && shift_z != 0.0 &&
                (min_zs.empty() || min_zs.find({i.first, i.second})->second >= SINKING_Z_THRESHOLD || shift_z > SINKING_Z_THRESHOLD)) {
                Vec3d shift(0.0, 0.0, -shift_z);
                m_selection.translate(i.first, i.second, shift);
                m->translate_instance(i.second, shift);
                // BBS: notify instance updates to part plater list
                m_selection.notify_instance_update(i.first, i.second);
            }
            wxGetApp().obj_list()->update_info_items(static_cast<size_t>(i.first));

            // BBS: notify instance updates to part plater list
            PartPlateList& plate_list = wxGetApp().plater()->get_partplate_list();
            plate_list.notify_instance_update(i.first, i.second);

            // BBS: nofity object list to update
            wxGetApp().plater()->sidebar().obj_list()->update_plate_values_for_items();
        }
        // BBS: nofity object list to update
        wxGetApp().plater()->sidebar().obj_list()->update_plate_values_for_items();
    }

    if (!in_assembly_view)
        post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));

    m_dirty = true;
}

void GLCanvas3D::on_object_list_selected()
{
    if (m_gizmos.get_current_type() == GLGizmosManager::EType::MeshBoolean) {
        auto boolean_gizmo = dynamic_cast<GLGizmoMeshBoolean*>(m_gizmos.get_current());
        bool needUpdate    = false;
        boolean_gizmo->handle_object_list_changed(m_selection, needUpdate);
        if (needUpdate)
            update_gizmos_on_off_state();
    } else {
        update_gizmos_on_off_state();
    }
}

void GLCanvas3D::update_gizmos_on_off_state()
{
    set_as_dirty();
    m_gizmos.update_data();
    m_gizmos.refresh_on_off_state();
}

void GLCanvas3D::handle_sidebar_focus_event(const std::string& opt_key, bool focus_on)
{
    m_sidebar_field = focus_on ? opt_key : "";

    // BBS: this event was sent from gizmo now, no need to clear gizmo
    // if (!m_sidebar_field.empty())
    //     m_gizmos.reset_all_states();

    m_dirty = true;
}

void GLCanvas3D::handle_layers_data_focus_event(const t_layer_height_range range, const EditorType type)
{
    std::string field = "layer_" + std::to_string(type) + "_" + std::to_string(range.first) + "_" + std::to_string(range.second);
    m_gizmos.reset_all_states();
    handle_sidebar_focus_event(field, true);
}

void GLCanvas3D::update_ui_from_settings()
{
    m_dirty = true;

#if __APPLE__
    // Update OpenGL scaling on OSX after the user toggled the "use_retina_opengl" settings in Preferences dialog.
    const float orig_scaling = m_retina_helper->get_scale_factor();

    const bool use_retina = true;
    BOOST_LOG_TRIVIAL(debug) << "GLCanvas3D: Use Retina OpenGL: " << use_retina;
    m_retina_helper->set_use_retina(use_retina);
    const float new_scaling = m_retina_helper->get_scale_factor();

    if (new_scaling != orig_scaling) {
        BOOST_LOG_TRIVIAL(debug) << "GLCanvas3D: Scaling factor: " << new_scaling;

        Camera& camera = wxGetApp().plater()->get_camera();
        camera.set_zoom(camera.get_zoom() * new_scaling / orig_scaling);
        _refresh_if_shown_on_screen();
    }
#endif // ENABLE_RETINA_GL
}

// BBS: add partplate logic
GLCanvas3D::WipeTowerInfo GLCanvas3D::get_wipe_tower_info(int plate_idx) const
{
    WipeTowerInfo wti;

    for (const GLVolume* vol : m_volumes.volumes) {
        if (vol->is_wipe_tower && vol->object_idx() - 1000 == plate_idx) {
            DynamicPrintConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
            wti.m_pos                    = Vec2d(proj_cfg.opt<ConfigOptionFloats>("wipe_tower_x")->get_at(plate_idx),
                                                 proj_cfg.opt<ConfigOptionFloats>("wipe_tower_y")->get_at(plate_idx));
            wti.m_rotation = vol->get_volume_rotation().z();
            const BoundingBoxf3 bb = vol->bounding_box();
            wti.m_bb = BoundingBoxf{to_2d(bb.min), to_2d(bb.max)};

            // BBS: add partplate logic
            wti.m_plate_idx = plate_idx;
            break;
        }
    }

    return wti;
}

Linef3 GLCanvas3D::mouse_ray(const Point& mouse_pos)
{
    float z0 = 0.0f;
    float z1 = 1.0f;
    return Linef3(_mouse_to_3d(mouse_pos, &z0), _mouse_to_3d(mouse_pos, &z1));
}

double GLCanvas3D::get_size_proportional_to_max_bed_size(double factor) const
{
    const BoundingBoxf& bbox = m_bed.build_volume().bounding_volume2d();
    return factor * std::max(bbox.size()[0], bbox.size()[1]);
}

// BBS
std::vector<Vec2f> GLCanvas3D::get_empty_cells(const Vec2f start_point,
                                               const Vec2f bbox_size /*    = {10, 10}*/,
                                               float       extra_offset /* = 1.0f*/,
                                               int         plate_index /* = 0*/)
{
    PartPlateList& partplate_list = wxGetApp().plater()->get_partplate_list();
    PartPlate*     plate          = nullptr;
    plate                         = partplate_list.get_plate(plate_index);
    if (!plate) {
        plate = partplate_list.get_curr_plate();
    }

    BoundingBoxf3 build_volume = plate->get_build_volume();
    Vec2d         vmin(build_volume.min.x(), build_volume.min.y());
    Vec2d         vmax(build_volume.max.x(), build_volume.max.y());
    BoundingBoxf  bbox(vmin, vmax);

    Vec2f step = Vec2f(bbox_size(0) + extra_offset, bbox_size(1) + extra_offset);

    // Generate grid points ----------------------------------------------------
    std::vector<Vec2f> cells;
    const float        min_x = start_point.x() - step.x() * int((start_point.x() - bbox.min.x()) / step.x());
    const float        min_y = start_point.y() - step.y() * int((start_point.y() - bbox.min.y()) / step.y());

    for (float x = min_x; x <= bbox.max.x() + EPSILON; x += step.x()) // Include boundary
        for (float y = min_y; y <= bbox.max.y() + EPSILON; y += step.y())
            cells.emplace_back(x, y);

    // Mark occupied cells -----------------------------------------------------
    std::unordered_set<size_t> occupied_indices;
    occupied_indices.clear();
    for (const auto& obj : m_model->objects) {
        if (obj->instances.empty())
            continue;

        // Generate base convex hull (using first instance as reference)
        const auto& inst0     = obj->instances.front();
        Polygon     base_hull = obj->convex_hull_2d(Geometry::assemble_transform({0.0, 0.0, inst0->get_offset().z()}, inst0->get_rotation(),
                                                                                 inst0->get_scaling_factor(), inst0->get_mirror()));
        if (base_hull.empty())
            continue;

        // Process all instances
        const double base_rot_z = inst0->get_rotation().z();
        for (const auto& inst : obj->instances) {
            // Calculate instance transformation
            Geometry::Transformation t;
            t.set_offset({scale_(inst->get_offset().x()), scale_(inst->get_offset().y()), 0.0});
            t.set_rotation(Z, inst->get_rotation().z() - base_rot_z);

            // Apply transformation to convex hull
            Polygon inst_hull = base_hull.transform(t.get_matrix());

            // Check if grid point is inside convex hull
            for (size_t i = 0; i < cells.size(); ++i) {
                const auto& cell = cells[i];

                // 创建以 cell 为中心点，step 为尺寸的 bounding-box
                BoundingBox bounding_box(Point(cell.x() - bbox_size.x() / 2, cell.y() - bbox_size.y() / 2),
                                         Point(cell.x() + bbox_size.x() / 2, cell.y() + bbox_size.y() / 2));

                BoundingBox hull_bbox     = inst_hull.bounding_box();
                Vec2d       hull_bbox_min = unscaled(Vec2d(hull_bbox.min.x(), hull_bbox.min.y()));
                Vec2d       hull_bbox_max = unscaled(Vec2d(hull_bbox.max.x(), hull_bbox.max.y()));
                BoundingBox hull_bbox2(Point(hull_bbox_min.cast<float>().x(), hull_bbox_min.cast<float>().y()),
                                       Point(hull_bbox_max.cast<float>().x(), hull_bbox_max.cast<float>().y()));
                if (bounding_box.overlap(hull_bbox2)) {
                    occupied_indices.insert(i);
                }

                // const Point p(scale_(cell.x()), scale_(cell.y()));

                // if (inst_hull.contains(p)) {
                //     occupied_indices.insert(i);
                // }
            }
        }
    }

    // Collect empty cells ------------------------------------------------------
    std::vector<Vec2f> cells_ret;
    for (size_t i = 0; i < cells.size(); ++i)
        if (!occupied_indices.count(i))
            cells_ret.push_back(cells[i]);

    // Sorting logic -----------------------------------------------------------
    // Vec2f sort_center = (start_point.x() < 0 || start_point.y() < 0)
    //    ? Vec2f(bbox.center().x(), bbox.center().y())
    //    : start_point;
    Vec2f sort_center = start_point; // always use the model-object bbox'center as sort_center

    std::sort(cells_ret.begin(), cells_ret.end(),
              [&sort_center](const Vec2f& a, const Vec2f& b) { return (a - sort_center).squaredNorm() < (b - sort_center).squaredNorm(); });

    return cells_ret;
}

Vec2f GLCanvas3D::get_nearest_empty_cell(const Vec2f start_point,
                                         const Vec2f bbox_size /*    = {10, 10}*/,
                                         float       extra_offset /* = 1.0f*/,
                                         int         plate_index /* = 0*/)
{
    std::vector<Vec2f> empty_cells = get_empty_cells(start_point, bbox_size, extra_offset, plate_index);
    if (!empty_cells.empty())
        return empty_cells.front();
    else {
        double offset = get_size_proportional_to_max_bed_size(0.05);
        return {start_point(0) + offset, start_point(1) + offset};
    }
}

bool GLCanvas3D::is_bbox_overlap_with_any_object(const BoundingBox& check_bbox)
{
    if (m_model->objects.size() <= 0) {
        return false;
    }

    for (const auto& obj : m_model->objects) {
        if (obj->instances.empty())
            continue;

        // Generate base convex hull (using first instance as reference)
        const auto& inst0     = obj->instances.front();
        Polygon     base_hull = obj->convex_hull_2d(Geometry::assemble_transform({0.0, 0.0, inst0->get_offset().z()}, inst0->get_rotation(),
                                                                                 inst0->get_scaling_factor(), inst0->get_mirror()));
        if (base_hull.empty())
            continue;

        // Process all instances
        const double base_rot_z = inst0->get_rotation().z();
        for (const auto& inst : obj->instances) {
            // Calculate instance transformation
            Geometry::Transformation t;
            t.set_offset({scale_(inst->get_offset().x()), scale_(inst->get_offset().y()), 0.0});
            t.set_rotation(Z, inst->get_rotation().z() - base_rot_z);

            // Apply transformation to convex hull
            Polygon inst_hull = base_hull.transform(t.get_matrix());

            BoundingBox hull_bbox     = inst_hull.bounding_box();
            Vec2d       hull_bbox_min = unscaled(Vec2d(hull_bbox.min.x(), hull_bbox.min.y()));
            Vec2d       hull_bbox_max = unscaled(Vec2d(hull_bbox.max.x(), hull_bbox.max.y()));
            BoundingBox hull_bbox2(Point(hull_bbox_min.cast<float>().x(), hull_bbox_min.cast<float>().y()),
                                   Point(hull_bbox_max.cast<float>().x(), hull_bbox_max.cast<float>().y()));

            if (check_bbox.overlap(hull_bbox2)) {
                return true;
            }
        }
    }

    return false;
}

std::vector<Vec2f> GLCanvas3D::get_expand_cells(const Vec2f&         start_point,
                                                int                  max_cells,
                                                const Vec2f          bbox_size /*    = {10, 10*/,
                                                float                extra_offset /* = 1.0f*/,
                                                const BoundingBoxf3* plate_bbox /*   = nullptr*/,
                                                bool                 ignore_others /* = false*/)
{
    std::vector<Vec2f> all_empty_cells;
    int                expansion_step = 1;
    constexpr float    EPS            = 1e-3f; // Tolerance for floating-point comparison

    struct Vec2fHash
    {
        size_t operator()(const Vec2f& v) const
        {
            // Discretize coordinates into integer grid
            long x = static_cast<long>(std::round(v.x() / EPS));
            long y = static_cast<long>(std::round(v.y() / EPS));
            return std::hash<long>{}(x) ^ (std::hash<long>{}(y) << 1);
        }
    };

    // Custom equality function for Vec2f to handle floating-point precision
    struct Vec2fEqual
    {
        bool operator()(const Vec2f& a, const Vec2f& b) const { return std::abs(a.x() - b.x()) < EPS && std::abs(a.y() - b.y()) < EPS; }
    };

    // Set to track already added points and prevent duplicates
    std::unordered_set<Vec2f, Vec2fHash, Vec2fEqual> added_set;

    auto make_bounding_box = [](const Vec2f& cell, const Vec2f& bbox_size) -> BoundingBox {
        return BoundingBox(Point(cell.x() - bbox_size.x() / 2, cell.y() - bbox_size.y() / 2),
                           Point(cell.x() + bbox_size.x() / 2, cell.y() + bbox_size.y() / 2));
    };

    // Lambda to try adding a cell with duplicate checking
    auto try_add_cell = [&](std::vector<Vec2f>& cells, float x, float y) {
        Vec2f cell(x, y);

        // Skip if already added
        if (added_set.find(cell) != added_set.end())
            return;

        if (ignore_others || !is_bbox_overlap_with_any_object(make_bounding_box({x, y}, bbox_size))) {
            cells.emplace_back(x, y);
            added_set.insert(cell);
        }
    };

    Vec2f step = Vec2f(bbox_size(0) + extra_offset, bbox_size(1) + extra_offset);

    // Expand outward in rings until we reach max_cells or expansion limit
    while (all_empty_cells.size() < max_cells) {
        // Calculate current expansion boundaries
        float expanded_min_x = start_point.x() - expansion_step * step.x();
        float expanded_max_x = start_point.x() + expansion_step * step.x();
        float expanded_min_y = start_point.y() - expansion_step * step.y();
        float expanded_max_y = start_point.y() + expansion_step * step.y();

        // Use plate bounding box if provided
        if (plate_bbox) {
            expanded_min_x = plate_bbox->min.x() - expansion_step * step.x();
            expanded_max_x = plate_bbox->max.x() + expansion_step * step.x();
            expanded_min_y = plate_bbox->min.y() - expansion_step * step.y();
            expanded_max_y = plate_bbox->max.y() + expansion_step * step.y();
        }

        std::vector<Vec2f> expanded_cells;

        // Calculate range of current expansion ring
        const float range_x = expanded_max_x - expanded_min_x;
        const float range_y = expanded_max_y - expanded_min_y;

        // Calculate number of steps in each direction (using ceiling to cover all points)
        const int steps_x = (range_x > EPS) ? static_cast<int>(std::ceil(range_x / step.x())) : 0;
        const int steps_y = (range_y > EPS) ? static_cast<int>(std::ceil(range_y / step.y())) : 0;

        // Add cells in ring pattern: bottom, right, top, left
        // 1. Bottom edge (y = min_y)
        try_add_cell(expanded_cells, expanded_min_x, expanded_min_y); // Bottom-left corner
        for (int i = 1; i < steps_x; i++) {                           // Skip corners
            const float x = expanded_min_x + i * step.x();
            try_add_cell(expanded_cells, x, expanded_min_y);
            if (all_empty_cells.size() + expanded_cells.size() >= max_cells)
                break;
        }

        try_add_cell(expanded_cells, expanded_max_x, expanded_min_y); // Bottom-right corner
        // 2. Right edge (x = max_x)
        for (int j = 1; j < steps_y; j++) { // Skip corners
            const float y = expanded_min_y + j * step.y();
            try_add_cell(expanded_cells, expanded_max_x, y);
            if (all_empty_cells.size() + expanded_cells.size() >= max_cells)
                break;
        }

        try_add_cell(expanded_cells, expanded_max_x, expanded_max_y); // Top-right corner
        // 3. Top edge (y = max_y)
        for (int i = 1; i < steps_x; i++) { // Skip corners
            const float x = expanded_max_x - i * step.x();
            try_add_cell(expanded_cells, x, expanded_max_y);
            if (all_empty_cells.size() + expanded_cells.size() >= max_cells)
                break;
        }

        try_add_cell(expanded_cells, expanded_min_x, expanded_max_y); // Top-left corner
        // 4. Left edge (x = min_x)
        for (int j = 1; j < steps_y; j++) { // Skip corners
            const float y = expanded_max_y - j * step.y();
            try_add_cell(expanded_cells, expanded_min_x, y);
            if (all_empty_cells.size() + expanded_cells.size() >= max_cells)
                break;
        }

        // Merge new cells into main collection
        all_empty_cells.insert(all_empty_cells.end(), expanded_cells.begin(), expanded_cells.end());

        expansion_step++;
    }

    return all_empty_cells;
}

void GLCanvas3D::set_cursor(ECursorType type)
{
    if (m_cursor_type != type) {
        m_cursor_type = type;
        _update_cursor(true);
    }
}

void GLCanvas3D::_update_cursor(bool force)
{
    if (m_canvas == nullptr)
        return;
    const bool busy = m_gizmos.wants_busy_cursor();
    if (!force && busy == m_busy_cursor_active)
        return;

    // Set the cache before entering native window code. A local cursor leaves
    // event dispatch and GPU progress running without a global wxBusyCursor.
    if (!busy && m_busy_cursor_active)
        request_extra_frame(); // Remove a pending stroke hint even with a stationary pointer.
    m_busy_cursor_active = busy;
    if (busy)
        m_canvas->SetCursor(wxCursor(wxCURSOR_ARROWWAIT));
    else {
        switch (m_cursor_type) {
        case Cross: m_canvas->SetCursor(*wxCROSS_CURSOR); break;
        case Hand: m_canvas->SetCursor(wxCursor(wxCURSOR_HAND)); break;
        case Move: m_canvas->SetCursor(wxCursor(wxCURSOR_SIZING)); break;
        case ResizeNWSE: m_canvas->SetCursor(wxCursor(wxCURSOR_SIZENWSE)); break;
        case ResizeNESW: m_canvas->SetCursor(wxCursor(wxCURSOR_SIZENESW)); break;
        default: m_canvas->SetCursor(*wxSTANDARD_CURSOR); break;
        }
    }
}

void GLCanvas3D::msw_rescale() {
    // Allow auto-sized ImGui windows to settle after their contents change DPI.
    request_extra_frames(2);
    m_dirty = true;
    if (m_canvas != nullptr)
        m_canvas->Refresh();
}

bool GLCanvas3D::has_toolpaths_to_export() const { return m_gcode_viewer.can_export_toolpaths(); }

void GLCanvas3D::export_toolpaths_to_obj(const char* filename) const { m_gcode_viewer.export_toolpaths_to_obj(filename); }

void GLCanvas3D::mouse_up_cleanup()
{
    m_moving                     = false;
    m_camera_movement            = false;
    m_mouse.drag.move_volume_idx = -1;
    m_mouse.set_start_position_3D_as_invalid();
    m_mouse.set_start_position_2D_as_invalid();
    m_mouse.dragging        = false;
    m_mouse.ignore_left_up  = false;
    m_mouse.ignore_right_up = false;
    m_mouse.navigation_only_gesture = false;
    m_dirty                 = true;

    canvas_drag.release(m_canvas);
}

void GLCanvas3D::update_sequential_clearance()
{
    if (current_printer_technology() != ptFFF || (fff_print()->config().print_sequence == PrintSequence::ByLayer))
        return;

    if (m_gizmos.is_dragging())
        return;

    // collects instance transformations from volumes
    // first define temporary cache
    unsigned int                                                      instances_count = 0;
    std::vector<std::vector<std::optional<Geometry::Transformation>>> instance_transforms;
    for (size_t obj = 0; obj < m_model->objects.size(); ++obj) {
        instance_transforms.emplace_back(std::vector<std::optional<Geometry::Transformation>>());
        const ModelObject* model_object = m_model->objects[obj];
        for (size_t i = 0; i < model_object->instances.size(); ++i) {
            instance_transforms[obj].emplace_back(std::optional<Geometry::Transformation>());
            ++instances_count;
        }
    }

    // if (instances_count == 1)
    //     return;

    // second fill temporary cache with data from volumes
    for (const GLVolume* v : m_volumes.volumes) {
        if (v->is_modifier || v->is_wipe_tower)
            continue;

        auto& transform = instance_transforms[v->object_idx()][v->instance_idx()];
        if (!transform.has_value())
            transform = v->get_instance_transformation();
    }

    // calculates objects 2d hulls (see also: Print::sequential_print_horizontal_clearance_valid())
    // this is done only the first time this method is called while moving the mouse,
    // the results are then cached for following displacements
    if (m_sequential_print_clearance_first_displacement) {
        m_sequential_print_clearance.m_hull_2d_cache.clear();
        // bool  all_objects_are_short = std::all_of(fff_print()->objects().begin(), fff_print()->objects().end(), [&](PrintObject* obj) {
        //     return obj->height() < scale_(fff_print()->config().nozzle_height.value - MARGIN_HEIGHT);
        // });
        auto [object_skirt_offset, _] = fff_print()->object_skirt_offset();
        float shrink_factor;
        if (fff_print()->is_all_objects_are_short())
            shrink_factor = scale_(std::max(0.5f * MAX_OUTER_NOZZLE_DIAMETER, object_skirt_offset) - 0.1);
        else
            shrink_factor = static_cast<float>(
                scale_(0.5 * fff_print()->config().extruder_clearance_radius.value + object_skirt_offset - EPSILON));

        double mitter_limit = scale_(0.1);
        m_sequential_print_clearance.m_hull_2d_cache.reserve(m_model->objects.size());
        for (size_t i = 0; i < m_model->objects.size(); ++i) {
            ModelObject*   model_object    = m_model->objects[i];
            ModelInstance* model_instance0 = model_object->instances.front();
            Polygon        hull_no_offset  = model_object->convex_hull_2d(
                Geometry::assemble_transform({0.0, 0.0, model_instance0->get_offset().z()}, model_instance0->get_rotation(),
                                                     model_instance0->get_scaling_factor(), model_instance0->get_mirror()));
            auto    tmp     = offset(hull_no_offset,
                                     // Shrink the extruder_clearance_radius a tiny bit, so that if the object arrangement algorithm placed the
                                     // objects exactly by satisfying the extruder_clearance_radius, this test will not trigger collision.
                                     shrink_factor, jtRound, mitter_limit);
            Polygon hull_2d = !tmp.empty() ? tmp.front() : hull_no_offset; // tmp may be empty due to clipper's bug, see STUDIO-2452

            Pointf3s& cache_hull_2d = m_sequential_print_clearance.m_hull_2d_cache.emplace_back(Pointf3s());
            cache_hull_2d.reserve(hull_2d.points.size());
            for (const Point& p : hull_2d.points) {
                cache_hull_2d.emplace_back(unscale<double>(p.x()), unscale<double>(p.y()), 0.0);
            }
        }
        m_sequential_print_clearance_first_displacement = false;
    }

    // calculates instances 2d hulls (see also: Print::sequential_print_horizontal_clearance_valid())
    // BBS: add the height logic
    PartPlate*                             plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
    Polygons                               polygons;
    std::vector<std::pair<Polygon, float>> height_polygons;
    polygons.reserve(instances_count);
    height_polygons.reserve(instances_count);
    std::vector<struct height_info> convex_and_bounding_boxes;
    struct height_info
    {
        double      instance_height;
        BoundingBox bounding_box;
        Polygon     hull_polygon;
    };
    for (size_t i = 0; i < instance_transforms.size(); ++i) {
        const auto& instances   = instance_transforms[i];
        double      rotation_z0 = instances.front()->get_rotation().z();
        int         index       = 0;
        for (const auto& instance : instances) {
            Geometry::Transformation transformation;
            const Vec3d&             offset = instance->get_offset();
            transformation.set_offset({offset.x(), offset.y(), 0.0});
            transformation.set_rotation(Z, instance->get_rotation().z() - rotation_z0);
            const Transform3d& trafo   = transformation.get_matrix();
            const Pointf3s&    hull_2d = m_sequential_print_clearance.m_hull_2d_cache[i];
            Points             inst_pts;
            inst_pts.reserve(hull_2d.size());
            for (size_t j = 0; j < hull_2d.size(); ++j) {
                const Vec3d p = trafo * hull_2d[j];
                inst_pts.emplace_back(scaled<double>(p.x()), scaled<double>(p.y()));
            }
            Polygon     convex_hull(std::move(inst_pts));
            BoundingBox bouding_box     = convex_hull.bounding_box();
            BoundingBox plate_bb        = plate->get_bounding_box_crd();
            double      instance_height = m_model->objects[i]->get_instance_max_z(index++);
            // skip the object for not current plate
            if (!plate_bb.overlap(bouding_box))
                continue;
            convex_and_bounding_boxes.push_back({instance_height, bouding_box, convex_hull});
            polygons.emplace_back(std::move(convex_hull));
        }
    }

    // sort the print instance
    std::sort(convex_and_bounding_boxes.begin(), convex_and_bounding_boxes.end(), [](auto& l, auto& r) {
        auto ly1       = l.bounding_box.min.y();
        auto ly2       = l.bounding_box.max.y();
        auto ry1       = r.bounding_box.min.y();
        auto ry2       = r.bounding_box.max.y();
        auto inter_min = std::max(ly1, ry1);
        auto inter_max = std::min(ly2, ry2);
        auto lx        = l.bounding_box.min.x();
        auto rx        = r.bounding_box.min.x();
        if (inter_max - inter_min > 0)
            return (lx < rx) || ((lx == rx) && (ly1 < ry1));
        else
            return (ly1 < ry1);
    });

    /*bool has_interlaced_objects = false;
    for (int k = 0; k < bounding_box_count; k++)
    {
        Polygon& convex = convex_and_bounding_boxes[k].hull_polygon;
        BoundingBox& bbox = convex_and_bounding_boxes[k].bounding_box;
        auto iy1 = bbox.min.y();
        auto iy2 = bbox.max.y();

        for (int i = k+1; i < bounding_box_count; i++)
        {
            Polygon&     next_convex = convex_and_bounding_boxes[i].hull_polygon;
            BoundingBox& next_bbox   = convex_and_bounding_boxes[i].bounding_box;
            auto py1 = next_bbox.min.y();
            auto py2 = next_bbox.max.y();
            auto inter_min = std::max(iy1, py1); // min y of intersection
            auto inter_max = std::min(iy2, py2); // max y of intersection. length=max_y-min_y>0 means intersection exists
            if (inter_max - inter_min > 0) {
                has_interlaced_objects = true;
                break;
            }
        }
        if (has_interlaced_objects)
            break;
    }*/

    int    bounding_box_count = convex_and_bounding_boxes.size();
    double printable_height   = fff_print()->config().printable_height;
    double hc1                = fff_print()->config().extruder_clearance_height_to_lid;
    double hc2                = fff_print()->config().extruder_clearance_height_to_rod;
    for (int k = 0; k < bounding_box_count; k++) {
        Polygon&     convex = convex_and_bounding_boxes[k].hull_polygon;
        BoundingBox& bbox   = convex_and_bounding_boxes[k].bounding_box;
        auto         iy1    = bbox.min.y();
        auto         iy2    = bbox.max.y();
        double       height = (k == (bounding_box_count - 1)) ? printable_height : hc1;

        /*if (has_interlaced_objects) {
            if ((k < (bounding_box_count - 1)) && (convex_and_bounding_boxes[k].instance_height > hc2)) {
                height_polygons.emplace_back(std::make_pair(convex, hc2));
            }
        }
        else {
            if ((k < (bounding_box_count - 1)) && (convex_and_bounding_boxes[k].instance_height > hc1)) {
                height_polygons.emplace_back(std::make_pair(convex, hc1));
            }
        }*/

        for (int i = k + 1; i < bounding_box_count; i++) {
            Polygon&     next_convex = convex_and_bounding_boxes[i].hull_polygon;
            BoundingBox& next_bbox   = convex_and_bounding_boxes[i].bounding_box;
            auto         py1         = next_bbox.min.y();
            auto         py2         = next_bbox.max.y();
            auto         inter_min   = std::max(iy1, py1); // min y of intersection
            auto         inter_max   = std::min(iy2, py2); // max y of intersection. length=max_y-min_y>0 means intersection exists
            if (inter_max - inter_min > 0) {
                height = hc2;
                break;
            }
        }
        if (height < convex_and_bounding_boxes[k].instance_height)
            height_polygons.emplace_back(std::make_pair(convex, height));
    }

    // sends instances 2d hulls to be rendered
    set_sequential_print_clearance_visible(true);
    set_sequential_print_clearance_render_fill(false);
    set_sequential_print_clearance_polygons(polygons, height_polygons);
}

bool GLCanvas3D::is_object_sinking(int object_idx) const
{
    for (const GLVolume* v : m_volumes.volumes) {
        if (v->object_idx() == object_idx && (v->is_sinking() || (!v->is_modifier && v->is_below_printbed())))
            return true;
    }
    return false;
}

void GLCanvas3D::apply_retina_scale(Vec2d& screen_coordinate) const
{
#if ENABLE_RETINA_GL
    double scale = static_cast<double>(m_retina_helper->get_scale_factor());
    screen_coordinate *= scale;
#endif // ENABLE_RETINA_GL
}

bool GLCanvas3D::_is_shown_on_screen() const
{
    if (m_canvas == nullptr)
        return false;
#ifdef __linux__
    if (is_running_on_wayland()) {
        const wxSize size = m_canvas->GetSize();
        return m_canvas->IsShown() && size.GetWidth() > 0 && size.GetHeight() > 0;
    }
#endif
    return m_canvas->IsShownOnScreen();
}

// Getter for the const char*[]
static bool string_getter(const bool is_undo, int idx, const char** out_text)
{
    return wxGetApp().plater()->undo_redo_string_getter(is_undo, idx, out_text);
}

// Getter for the const char*[] for the search list
static bool search_string_getter(int idx, const char** label, const char** tooltip)
{
    return wxGetApp().plater()->search_string_getter(idx, label, tooltip);
}

// BBS: GUI refactor: adjust main toolbar position
bool GLCanvas3D::_render_orient_menu(float left, float right, float bottom, float top)
{
    const ImGuiWrapper::ToolPopupStyle popup_style(get_scale(), m_is_dark);
    ImGuiWrapper* imgui = wxGetApp().imgui();

    // auto canvas_w = float(get_canvas_size().get_width());
    // auto canvas_h = float(get_canvas_size().get_height());
    // BBS: GUI refactor: move main toolbar to the right
    // original use center as {0.0}, and top is (canvas_h/2), bottom is (-canvas_h/2), also plus inv_camera
    // now change to left_up as {0,0}, and top is 0, bottom is canvas_h
#if BBS_TOOLBAR_ON_TOP
    // const float x = (1 + left) * canvas_w / 2;
    const ImVec2 popup_pos = get_toolbar_popup_position();
    ImGuiWrapper::push_toolbar_style(get_scale());
    imgui->set_draggable_window_pos(popup_pos.x, popup_pos.y, ImGuiCond_Always, 0.0f, 0.0f);
#else
    const float x = canvas_w - m_main_toolbar.get_width();
    const float y = 0.5f * canvas_h - top * float(wxGetApp().plater()->get_camera().get_zoom());
    // imgui->set_next_window_pos(x, y, ImGuiCond_Always, 1.0f, 0.0f);
    imgui->set_draggable_window_pos(x, y, ImGuiCond_Always, 1.0f, 0.0f);
#endif

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 12.0f) * get_scale());
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, (30.0f * get_scale() - ImGui::GetFontSize()) / 2.0)); // use for titlebar
    imgui->begin_with_drag(_L("Auto Orientation options"),
                           ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse);
    ImGui::PopStyleVar(2);

    OrientSettings  settings     = get_orient_settings();
    OrientSettings& settings_out = get_orient_settings();

    auto&             appcfg = wxGetApp().app_config;
    PrinterTechnology ptech  = current_printer_technology();

    bool        settings_changed = false;
    float       angle_min        = 45.f;
    std::string angle_key = "overhang_angle", rot_key = "enable_rotation";
    std::string key_min_area   = "min_area";
    std::string key_min_volume = "min_volume";
    std::string key_min_time   = "min_time";
    std::string postfix        = "_fff";

    if (ptech == ptSLA) {
        angle_min = 45.f;
        postfix   = "_sla";
    }

    angle_key += postfix;
    rot_key += postfix;

    // if (imgui->slider_float(_L("Overhang Angle"), &settings.overhang_angle, angle_min, 90.0f, "%5.2f") || angle_min >
    // settings.overhang_angle) {
    //     settings.overhang_angle = std::max(angle_min, settings.overhang_angle);
    //     settings_out.overhang_angle = settings.overhang_angle;
    //     appcfg->set("orient", angle_key, std::to_string(settings_out.overhang_angle));
    //     settings_changed = true;
    // }

    // if (imgui->checkbox(_L("Enable rotation"), settings.enable_rotation)) {
    //     settings_out.enable_rotation = settings.enable_rotation;
    //     appcfg->set("orient", rot_key, settings_out.enable_rotation ? "1" : "0");
    //     settings_changed = true;
    // }
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 8.0f * get_scale()));
    if (ImGui::ToolPopupRadioButton(_u8L("Default Orient").c_str(), settings.min_area)) {
        settings.min_area     = true;
        settings_out.min_area = settings.min_area;
        settings_out.min_time = settings_out.min_volume = false;
        appcfg->set("orient", key_min_area, settings_out.min_area ? "1" : "0");
        settings_changed = true;
    }

    if (ImGui::ToolPopupRadioButton(_u8L("Minimize support volume").c_str(), settings.min_volume)) {
        settings.min_volume     = true;
        settings_out.min_volume = settings.min_volume;
        settings_out.min_time = settings_out.min_area = false;
        appcfg->set("orient", key_min_volume, settings.min_volume ? "1" : "0");
        settings_changed = true;
    }

    if (ImGui::ToolPopupRadioButton(_u8L("Minimize print time").c_str(), settings.min_time)) {
        settings.min_time       = true;
        settings_out.min_time   = settings.min_time;
        settings_out.min_volume = settings_out.min_area = false;
        appcfg->set("orient", key_min_time, settings_out.min_time ? "1" : "0");
        settings_changed = true;
    }
    ImGui::PopStyleVar();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4.0f * get_scale());
    ImGui::Separator();

    if (imgui->button(_L("Orient"))) {
        wxGetApp().plater()->set_prepare_state(Job::PREPARE_STATE_DEFAULT);
        wxGetApp().plater()->orient();
    }

    ImGui::SameLine();

    if (imgui->button(_L("Reset"))) {
        settings_out                = OrientSettings{};
        settings_out.overhang_angle = 60.f;
        appcfg->set("orient", angle_key, std::to_string(settings_out.overhang_angle));
        appcfg->set("orient", rot_key, settings_out.enable_rotation ? "1" : "0");
        appcfg->set("orient", key_min_area, "1");
        appcfg->set("orient", key_min_volume, "0");
        appcfg->set("orient", key_min_time, "0");
        settings_changed = true;
    }

    imgui->end();
    ImGuiWrapper::pop_toolbar_style();
    return settings_changed;
}

template <typename Input, typename Step>
static bool render_tool_popup_number(const std::string& label, float width, float scale, Input input, Step step, const char* unit = nullptr)
{
    const float height = 20.0f * scale;
    const float arrow_width = 16.0f * scale;
    const ImVec2 pos = ImGui::GetCursorScreenPos();

    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4());
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4());
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4());
    ImGui::PushStyleVar(ImGuiStyleVar_ToolPopupInputLeftInset, arrow_width);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f * scale, std::max(0.0f, (height - ImGui::GetFontSize()) * 0.5f)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));

    ImGui::BeginGroup();
    // Submit the input first so SetKeyboardFocusHere still targets it.
    ImGui::SetCursorScreenPos(pos + ImVec2(arrow_width, 0.0f));
    ImGui::SetNextItemWidth(width - arrow_width);
    const ImVec2 unit_size = unit ? ImGui::CalcTextSize(unit) : ImVec2(0, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_ToolPopupInputSuffixWidth, unit ? unit_size.x + 8.0f * scale : 0.0f);
    bool changed = input();
    ImGui::PopStyleVar();
    if (unit)
    {
        const ImVec2 unit_pos(pos.x + width - unit_size.x - 4.0f * scale, pos.y + (height - unit_size.y) * 0.5f);
        ImGui::GetWindowDrawList()->AddText(unit_pos, ImGui::GetColorU32(ImGuiCol_TextDisabled), unit);
    }

    ImGui::SetCursorScreenPos(pos);
    const ImVec2 arrow_size(arrow_width, height * 0.5f);
    const auto arrow_button = [&](const char* suffix, ImGuiDir direction) {
        return ImGui::ArrowButtonEX_CP((label + suffix).c_str(), direction, arrow_size);
    };
    if (arrow_button("##up", ImGuiDir_Up))
        changed |= step(1);
    if (arrow_button("##down", ImGuiDir_Down))
        changed |= step(-1);
    ImGui::PopStyleVar(); // Restore row spacing before advancing past the composite field.
    ImGui::EndGroup();

    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(3);
    return changed;
}

bool GLCanvas3D::draw_input_double(const std::string& label, double* v, double stride, const Vec2d& size, const char* format, const char* unit)
{
    const float popup_scale = ImGui::GetStyle().ToolPopupScale;
    if (popup_scale > 0.0f) {
        return render_tool_popup_number(label, float(size.x()), popup_scale,
            [&] { return ImGui::InputDouble(label.c_str(), v, 0.0, 0.0, format); },
            [&](int direction) {
                *v += stride * direction;
                return true;
            }, unit);
    }

    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4());
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4());
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4());

    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImVec2 bd = ImVec2(0, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5, 4));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, bd);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, bd);

    float height = ImGui::GetFrameHeight();

    {
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        ImVec2      pos       = ImGui::GetCursorScreenPos();
        ImVec2      pos_max   = ImVec2(pos.x + size.x() + 4.0f, pos.y + height);
        draw_list->AddRect(pos, pos_max, m_is_dark ? IM_COL32(110, 110, 114, 255) : IM_COL32(214, 214, 220, 255), 5.0f,
                           ImDrawFlags_RoundCornersAll);
    }

    const ImVec2 updown_button_size = ImVec2(15.0f * get_scale(), height / 2.0f);
    ImGui::PushItemWidth(size.x() - updown_button_size.x);
    bool drag_input = ImGui::InputDouble(label.c_str(), v, 0.0f, 0.0f, format);
    ImGui::PopItemWidth();
    {
        ImGui::SameLine();
        ImGui::BeginGroup();

        ImVec2 pos   = ImGui::GetCursorScreenPos();
        bool   hover = ImGui::IsMouseHoveringRect(pos, ImVec2(pos.x + updown_button_size.x, pos.y + updown_button_size.y));

        if (hover)
            ImGui::PushStyleColor(ImGuiCol_Text, ImGuiWrapper::COL_CREALITY);

        if (ImGui::ArrowButtonEX_CP((label + "##up").c_str(), ImGuiDir_Up, updown_button_size)) {
            *v += stride;
            drag_input |= true;
        }
        if (hover)
            ImGui::PopStyleColor();

        pos   = ImGui::GetCursorScreenPos();
        hover = ImGui::IsMouseHoveringRect(pos, ImVec2(pos.x + updown_button_size.x, pos.y + updown_button_size.y));

        if (hover)
            ImGui::PushStyleColor(ImGuiCol_Text, ImGuiWrapper::COL_CREALITY);

        if (ImGui::ArrowButtonEX_CP((label + "##down").c_str(), ImGuiDir_Down, updown_button_size)) {
            *v -= stride;
            drag_input |= true;
        }

        if (hover)
            ImGui::PopStyleColor();

        ImGui::EndGroup();

        ImGui::PopStyleVar(4);
        ImGui::PopStyleColor(3);
    }

    return drag_input;
}

bool GLCanvas3D::draw_input_int(const std::string& label, int* v, int stride, const int* p_min, const int* p_max, const Vec2d& size)
{
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4());
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4());
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4());

    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImVec2 bd = ImVec2(0, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5, 4));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, bd);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, bd);

    float height = ImGui::GetFrameHeight();

    {
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        ImVec2      pos       = ImGui::GetCursorScreenPos();
        ImVec2      pos_max   = ImVec2(pos.x + size.x() + 4.0f, pos.y + height);
        draw_list->AddRect(pos, pos_max, m_is_dark ? IM_COL32(110, 110, 114, 255) : IM_COL32(214, 214, 220, 255), 5.0f,
                           ImDrawFlags_RoundCornersAll);
    }

    const ImVec2 updown_button_size = ImVec2(15.0f * get_scale(), height / 2.0f);
    ImGui::PushItemWidth(size.x() - updown_button_size.x);
    // bool drag_input = ImGui::InputDouble(label.c_str(), v, 0.0f, 0.0f, "%.2f");
    bool drag_input = ImGui::BBLDragScalar(label.c_str(), ImGuiDataType_S32, v, stride, p_min, p_max);
    ImGui::PopItemWidth();
    {
        ImGui::SameLine();
        ImGui::BeginGroup();

        ImVec2 pos   = ImGui::GetCursorScreenPos();
        bool   hover = ImGui::IsMouseHoveringRect(pos, ImVec2(pos.x + updown_button_size.x, pos.y + updown_button_size.y));

        if (hover)
            ImGui::PushStyleColor(ImGuiCol_Text, ImGuiWrapper::COL_CREALITY);

        if (ImGui::ArrowButtonEX_CP((label + "##up").c_str(), ImGuiDir_Up, updown_button_size)) {
            if (p_max == nullptr || (*v + stride <= *p_max)) {
                *v += stride;
                drag_input |= true;
            }
        }
        if (hover)
            ImGui::PopStyleColor();

        pos   = ImGui::GetCursorScreenPos();
        hover = ImGui::IsMouseHoveringRect(pos, ImVec2(pos.x + updown_button_size.x, pos.y + updown_button_size.y));

        if (hover)
            ImGui::PushStyleColor(ImGuiCol_Text, ImGuiWrapper::COL_CREALITY);

        if (ImGui::ArrowButtonEX_CP((label + "##down").c_str(), ImGuiDir_Down, updown_button_size)) {
            if (p_min == nullptr || (*v - stride >= *p_min)) {
                *v -= stride;
                drag_input |= true;
            }
        }

        if (hover)
            ImGui::PopStyleColor();

        ImGui::EndGroup();

        ImGui::PopStyleVar(4);
        ImGui::PopStyleColor(3);
    }

    return drag_input;
}

bool GLCanvas3D::draw_input_int_v2(const std::string& label, int* v, int stride, const int* p_min, const int* p_max, const Vec2d& size)
{
    const float popup_scale = ImGui::GetStyle().ToolPopupScale;
    if (popup_scale > 0.0f) {
        return render_tool_popup_number(label, float(size.x()), popup_scale,
            [&] {
                const int before = *v;
                const bool edited = ImGui::InputScalar(label.c_str(), ImGuiDataType_S32, v, nullptr, nullptr, "%d");
                const int entered = *v;
                if (p_min)
                    *v = std::max(*v, *p_min);
                if (p_max)
                    *v = std::min(*v, *p_max);
                if (*v != entered && *v != before)
                    ImGui::SetKeyboardFocusHere(-1);
                return edited;
            },
            [&](int direction) {
                const int next = *v + stride * direction;
                if ((p_min && next < *p_min) || (p_max && next > *p_max))
                    return false;
                *v = next;
                return true;
            });
    }

    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4());
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4());
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4());

    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImVec2 bd = ImVec2(0, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5, 4));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, bd);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, bd);

    float height = ImGui::GetFrameHeight();

    {
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        ImVec2      pos       = ImGui::GetCursorScreenPos();
        ImVec2      pos_max   = ImVec2(pos.x + size.x() + 4.0f, pos.y + height);
        draw_list->AddRect(pos, pos_max, m_is_dark ? IM_COL32(110, 110, 114, 255) : IM_COL32(214, 214, 220, 255), 5.0f,
                           ImDrawFlags_RoundCornersAll);
    }

    const ImVec2 updown_button_size = ImVec2(15.0f * get_scale(), height / 2.0f);
    ImGui::SetNextItemWidth(size.x() - updown_button_size.x);

    // 记录输入前的值
    int v_before = *v;

    bool drag_input = ImGui::InputScalar(label.c_str(), ImGuiDataType_S32, v, nullptr, nullptr, "%d");

    // 实时限制输入值在范围内，并且如果超出范围，立刻回退显示
    bool clamped = false;
    if (p_min && *v < *p_min) {
        *v      = *p_min;
        clamped = true;
    }
    if (p_max && *v > *p_max) {
        *v      = *p_max;
        clamped = true;
    }
    if (clamped && *v != v_before) {
        ImGui::SetKeyboardFocusHere(-1);
    }

    {
        ImGui::SameLine();
        ImGui::BeginGroup();

        ImVec2 pos   = ImGui::GetCursorScreenPos();
        bool   hover = ImGui::IsMouseHoveringRect(pos, ImVec2(pos.x + updown_button_size.x, pos.y + updown_button_size.y));

        if (hover)
            ImGui::PushStyleColor(ImGuiCol_Text, ImGuiWrapper::COL_CREALITY);

        if (ImGui::ArrowButtonEX_CP((label + "##up").c_str(), ImGuiDir_Up, updown_button_size)) {
            if (p_max == nullptr || (*v + stride <= *p_max)) {
                *v += stride;
                drag_input |= true;
            }
        }
        if (hover)
            ImGui::PopStyleColor();

        pos   = ImGui::GetCursorScreenPos();
        hover = ImGui::IsMouseHoveringRect(pos, ImVec2(pos.x + updown_button_size.x, pos.y + updown_button_size.y));

        if (hover)
            ImGui::PushStyleColor(ImGuiCol_Text, ImGuiWrapper::COL_CREALITY);

        if (ImGui::ArrowButtonEX_CP((label + "##down").c_str(), ImGuiDir_Down, updown_button_size)) {
            if (p_min == nullptr || (*v - stride >= *p_min)) {
                *v -= stride;
                drag_input |= true;
            }
        }

        if (hover)
            ImGui::PopStyleColor();

        ImGui::EndGroup();

        ImGui::PopStyleVar(4);
        ImGui::PopStyleColor(3);
    }

    // 再次确保最终值在范围内
    if (p_min)
        *v = std::max(*v, *p_min);
    if (p_max)
        *v = std::min(*v, *p_max);

    return drag_input;
}

// BBS: GUI refactor: adjust main toolbar position
bool GLCanvas3D::_render_arrange_menu(float left, float right, float bottom, float top)
{
    const ImGuiWrapper::ToolPopupStyle popup_style(get_scale(), m_is_dark);
    ImGuiWrapper* imgui = wxGetApp().imgui();

    // auto canvas_w = float(get_canvas_size().get_width());
    // auto canvas_h = float(get_canvas_size().get_height());
    // BBS: GUI refactor: move main toolbar to the right
    // original use center as {0.0}, and top is (canvas_h/2), bottom is (-canvas_h/2), also plus inv_camera
    // now change to left_up as {0,0}, and top is 0, bottom is canvas_h
    static bool is_init = false;
    if (!is_init) {
        is_init = true;
#if BBS_TOOLBAR_ON_TOP
        // float left_pos = m_main_toolbar.get_item("arrange")->render_left_pos;
        const ImVec2 popup_pos = get_toolbar_popup_position();
        imgui->set_draggable_window_pos(popup_pos.x, popup_pos.y, ImGuiCond_Always, 0.f, 0.0f);
#else
        const float x = canvas_w - m_main_toolbar.get_width();
        const float y = 0.5f * canvas_h - top * float(wxGetApp().plater()->get_camera().get_zoom());
        // imgui->set_next_window_pos(x, y, ImGuiCond_Always, 1.0f, 0.0f);
        imgui->set_draggable_window_pos(x, y, ImGuiCond_Always, 1.0f, 0.0f);
#endif
    }

    // BBS
    ImGuiWrapper::push_toolbar_style(get_scale());

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, (30.0f * get_scale() - ImGui::GetFontSize()) / 2.0)); // use for titlebar
    // imgui->begin(_L("Arrange options"), ImGuiWrapper::TOOLBAR_WINDOW_FLAGS);
    const bool arrange_window_open = imgui->begin_with_drag(_L("Arrange options"), ImGuiWrapper::TOOLBAR_WINDOW_FLAGS);
    if (arrange_window_open)
        render_simple_arrange_close_button(*this);
    ImGui::PopStyleVar(1);

    ArrangeSettings   settings             = get_arrange_settings();
    ArrangeSettings&  settings_out         = get_arrange_settings();
    const float       slider_icon_width    = imgui->get_slider_icon_size().x;
    const float       slider_width         = m_is_dark ? 78.0f * get_scale() : imgui->scaled(4.0f) + slider_icon_width;
    const float       spacing_row_gap      = m_is_dark ? 12.0f * get_scale() : -1.0f;
    auto&             appcfg               = wxGetApp().app_config;
    PrinterTechnology ptech                = current_printer_technology();

    bool        settings_changed = false;
    float       dist_min         = 0.f; // 0 means auto
    std::string dist_key = "min_object_distance", rot_key = "enable_rotation";
    std::string bed_shrink_x_key = "bed_shrink_x", bed_shrink_y_key = "bed_shrink_y";
    std::string multi_material_key  = "allow_multi_materials_on_same_plate";
    std::string avoid_extrusion_key = "avoid_extrusion_cali_region";
    std::string align_to_y_axis_key = "align_to_y_axis";
    std::string postfix;
    // BBS:
    bool seq_print = false;

    if (ptech == ptSLA) {
        postfix = "_sla";
    } else if (ptech == ptFFF) {
        seq_print = &settings == &m_arrange_settings_fff_seq_print;
        if (seq_print) {
            postfix = "_fff_seq_print";
        } else {
            postfix = "_fff";
        }
    }

    dist_key += postfix;
    rot_key += postfix;
    bed_shrink_x_key += postfix;
    bed_shrink_y_key += postfix;

    ImGui::AlignTextToFramePadding();
    imgui->text(_L("Spacing"));
    ImGui::SameLine(0.0f, spacing_row_gap);
    ImGui::PushItemWidth(slider_width);
    float before_dist = settings.distance;
    bool  b_Spacing   = imgui->bbl_slider_float_style("##Spacing", &settings.distance, dist_min, 100.0f, "%5.2f") ||
                     dist_min > settings.distance;
    ImGui::PushItemWidth(1.5 * slider_icon_width);
    // bool b_spacing_input = ImGui::BBLDragFloat("##spacing_input", &settings.distance, 0.05f, 0.0f, 0.0f, "%.2f");

    double dist = settings.distance;

    ImGui::SameLine(0.0f, spacing_row_gap);
    draw_input_double("##spacing_input", &dist, 0.10f, Vec2d(76.0f * get_scale(), 30.f));
    settings.distance = (float) dist;

    if (settings.distance != before_dist) {
        settings.distance     = std::max(dist_min, settings.distance);
        settings_out.distance = settings.distance;
        appcfg->set("arrange", dist_key.c_str(), float_to_string_decimal_point(settings_out.distance));
        settings_changed = true;
    }

    // if (b_Spacing /*|| b_spacing_input*/)
    //{
    //     settings.distance = std::max(dist_min, settings.distance);
    //     settings_out.distance = settings.distance;
    //     appcfg->set("arrange", dist_key.c_str(), float_to_string_decimal_point(settings_out.distance));
    //     settings_changed = true;
    // }
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4.0f * get_scale());
    imgui->text(_L("0 means auto spacing."));

    ImGui::Separator();
    if (imgui->bbl_checkbox(_L("Auto rotate for arrangement"), settings.enable_rotation)) {
        settings_out.enable_rotation = settings.enable_rotation;
        appcfg->set("arrange", rot_key.c_str(), settings_out.enable_rotation);
        settings_changed = true;
    }

    if (imgui->bbl_checkbox(_L("Allow multiple materials on same plate"), settings.allow_multi_materials_on_same_plate)) {
        settings_out.allow_multi_materials_on_same_plate = settings.allow_multi_materials_on_same_plate;
        appcfg->set("arrange", multi_material_key.c_str(), settings_out.allow_multi_materials_on_same_plate);
        settings_changed = true;
    }

    // only show this option if the printer has micro Lidar and can do first layer scan
    DynamicPrintConfig& current_config = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    const bool          has_lidar      = wxGetApp().preset_bundle->is_bbl_vendor();
    auto                op             = current_config.option("scan_first_layer");
    if (has_lidar && op && op->getBool()) {
        if (imgui->bbl_checkbox(_L("Avoid extrusion calibration region"), settings.avoid_extrusion_cali_region)) {
            settings_out.avoid_extrusion_cali_region = settings.avoid_extrusion_cali_region;
            appcfg->set("arrange", avoid_extrusion_key.c_str(), settings_out.avoid_extrusion_cali_region ? "1" : "0");
            settings_changed = true;
        }
    } else {
        settings_out.avoid_extrusion_cali_region = false;
    }

    // Align to Y axis. Only enable this option when auto rotation not enabled
    {
        if (settings_out.enable_rotation) { // do not allow align to Y axis if rotation is enabled
            imgui->disabled_begin(true);
            settings_out.align_to_y_axis = false;
        }

        if (imgui->bbl_checkbox(_L("Align to Y axis"), settings.align_to_y_axis)) {
            settings_out.align_to_y_axis = settings.align_to_y_axis;
            appcfg->set("arrange", align_to_y_axis_key, settings_out.align_to_y_axis ? "1" : "0");
            settings_changed = true;
        }

        if (settings_out.enable_rotation == true) {
            imgui->disabled_end();
        }
    }

    ImGui::ToolPopupFooterSeparator();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGuiWrapper::tool_popup_button_gap(15.0f), 10.0f));
    if (imgui->button(_L("Reset"))) {
        settings_out          = ArrangeSettings{};
        settings_out.distance = std::max(dist_min, settings_out.distance);
        // BBS: add specific arrange settings
        if (seq_print)
            settings_out.is_seq_print = true;

        if (auto printer_structure_opt =
                wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<PrinterStructure>>(
                    "printer_structure")) {
            settings_out.align_to_y_axis = (printer_structure_opt->value == PrinterStructure::psI3);
        } else
            settings_out.align_to_y_axis = false;

        appcfg->set("arrange", dist_key, float_to_string_decimal_point(settings_out.distance));
        appcfg->set("arrange", rot_key, settings_out.enable_rotation ? "1" : "0");
        appcfg->set("arrange", align_to_y_axis_key, settings_out.align_to_y_axis ? "1" : "0");
        settings_changed = true;
    }

    ImGui::SameLine();

    if (imgui->button(_L("Arrange"))) {
        if (wxGetApp().plater()->model().objects.size() > 0) {
            wxGetApp().plater()->set_prepare_state(Job::PREPARE_STATE_DEFAULT);
            wxGetApp().plater()->arrange();
        }
    }

    ImGui::SameLine();

    PartPlateList& plate_list = wxGetApp().plater()->get_partplate_list();
    PartPlate*     curr_plate = plate_list.get_curr_plate();

    bool cur_plate_follow_global = true;
    auto curr_plate_print_seq    = curr_plate->get_print_seq();
    if (curr_plate_print_seq != PrintSequence::ByDefault) {
        cur_plate_follow_global = false;
    }

    bool disable_arrange_selected_button = true;
    if (wxGetApp().plater()->canvas3D()->get_canvas_type() == GLCanvas3D::ECanvasType::CanvasView3D) {
        const Slic3r::DynamicPrintConfig& global_config = wxGetApp().preset_bundle->full_config();

        bool print_sequence_by_object = cur_plate_follow_global ?
                                            (global_config.option<ConfigOptionEnum<PrintSequence>>("print_sequence")->value ==
                                             PrintSequence::ByObject) :
                                            (curr_plate_print_seq == PrintSequence::ByObject);

        disable_arrange_selected_button = m_selection.is_empty() || m_selection.is_any_volume() || m_selection.is_wipe_tower() ||
                                          print_sequence_by_object;
    }

    imgui->disabled_begin(disable_arrange_selected_button);
    if (imgui->button(_L("Arrange Selected"))) {
        wxGetApp().plater()->set_prepare_state(Job::PREPARE_STATE_EXTRA);
        wxGetApp().plater()->arrange();
    }
    imgui->disabled_end();

    ImGui::PopStyleVar(1);
    imgui->end();

    // BBS
    ImGuiWrapper::pop_toolbar_style();

    return settings_changed;
}

bool GLCanvas3D::_render_object_clone_options(float left, float right, float bottom, float top)
{
    const ImGuiWrapper::ToolPopupStyle popup_style(get_scale(), m_is_dark);
    ImGuiWrapper* imgui = wxGetApp().imgui();

    // auto canvas_w = float(get_canvas_size().get_width());
    // auto canvas_h = float(get_canvas_size().get_height());
    // BBS: GUI refactor: move main toolbar to the right
    // original use center as {0.0}, and top is (canvas_h/2), bottom is (-canvas_h/2), also plus inv_camera
    // now change to left_up as {0,0}, and top is 0, bottom is canvas_h
#if BBS_TOOLBAR_ON_TOP
    // float left_pos = m_main_toolbar.get_item("arrange")->render_left_pos;
    const ImVec2 popup_pos = get_toolbar_popup_position();
    imgui->set_next_window_pos(popup_pos.x, popup_pos.y, ImGuiCond_FirstUseEver, 0.0f, 0.0f);

#else
    const float x = canvas_w - m_main_toolbar.get_width();
    const float y = 0.5f * canvas_h - top * float(wxGetApp().plater()->get_camera().get_zoom());
    imgui->set_next_window_pos(x, y, ImGuiCond_FirstUseEver, 1.0f, 0.0f);
#endif

    // BBS
    ImGuiWrapper::push_toolbar_style(get_scale());

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, (30.0f * get_scale() - ImGui::GetFontSize()) / 2.0)); // use for titlebar
    // imgui->begin(_L("Object Clone Options"), ImGuiWrapper::TOOLBAR_WINDOW_FLAGS);
    // ImGui::PopStyleVar(1);
    ImGuiWindowFlags clone = ImGuiWrapper::TOOLBAR_WINDOW_FLAGS;
    clone &= ~ImGuiWindowFlags_NoMove;
    imgui->begin(_L("Object Clone Options"), clone);
    ImGui::PopStyleVar(1);

    const float slider_icon_width    = imgui->get_slider_icon_size().x;
    const float cursor_slider_left   = imgui->calc_text_size(_L("Number of copies:")).x + imgui->scaled(1.5f);
    const float minimal_slider_width = imgui->scaled(4.f);
    float       window_width         = minimal_slider_width + 2 * slider_icon_width;

    ImGui::AlignTextToFramePadding();
    imgui->text(_L("Number of copies:"));
    ImGui::SameLine(1.2 * cursor_slider_left);
    ImGui::PushItemWidth(window_width - slider_icon_width);
    // float before_dist = settings.distance;

    int v_min = 1, v_max = 99;

    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(238 / 255.0f, 238 / 255.0f, 238 / 255.0f, 0.00f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(238 / 255.0f, 238 / 255.0f, 238 / 255.0f, 0.00f));
    ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.81f, 0.81f, 0.81f, 1.0f));
    const ImVec4 COL_CREALITY = ImVec4{0.090f, 0.80f, 0.373, 1.0f};
    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, COL_CREALITY);

    // bool slider_number_change = imgui->bbl_slider_int_style("##Number of copies:", &m_clone_settings.clone_num, 1, 100, "%d", true,
    // _L("Copies of the selected object"));
    // fix bug:[#8878], "##Number of copies" is the same with "draw_input_int_v2" would cause ui cover problem.
    bool slider_number_change = ImGui::BBLSliderScalar("##Number of copies1:", ImGuiDataType_S32, &m_clone_settings.clone_num, &v_min,
                                                       &v_max);

    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(1);

    ImGui::SameLine(window_width - slider_icon_width + 1.3 * cursor_slider_left);
    ImGui::PushItemWidth(1.5 * slider_icon_width);
    // bool b_spacing_input = ImGui::BBLDragFloat("##spacing_input", &settings.distance, 0.05f, 0.0f, 0.0f, "%.2f");

    ImGui::SameLine(0.f);
    if (m_clone_settings.focus_input_on_open_frames > 0) {
        --m_clone_settings.focus_input_on_open_frames;
        request_extra_frame();
    } else if (m_clone_settings.focus_input_on_open_frames == 0) {
        ImGui::SetKeyboardFocusHere(0);
        m_clone_settings.focus_input_on_open_frames = -1;
    }
    bool input_number_change = draw_input_int_v2("##Number of copies2:", &m_clone_settings.clone_num, 1, &v_min, &v_max,
                                                 Vec2d(70.f * get_scale(), 30.f));

    if (slider_number_change || input_number_change) {
        m_selection.calculate_clone_preview_offsets(m_clone_settings.clone_num);
    }

    ImGui::ToolPopupFooterSeparator();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGuiWrapper::tool_popup_button_gap(15.0f), 10.0f));

    if (imgui->button(_L("Confirm"))) {
        wxGetApp().plater()->clone_selection();
        m_selection.release_clone_preview_info();
        this->unregister_extra_render_event(ERenderEvent::ObjectCloneOptions);
    }

    ImGui::SameLine();

    if (imgui->button(_L("Cancel"))) {
        m_selection.release_clone_preview_info();
        this->unregister_extra_render_event(ERenderEvent::ObjectCloneOptions);
    }

    ImGui::PopStyleVar(1);
    imgui->end();

    // BBS
    ImGuiWrapper::pop_toolbar_style();

    return true;
}

bool GLCanvas3D::_render_fill_bed_options(float left, float right, float bottom, float top)
{
    const ImGuiWrapper::ToolPopupStyle popup_style(get_scale(), m_is_dark);
    ImGuiWrapper* imgui = wxGetApp().imgui();

    // auto canvas_w = float(get_canvas_size().get_width());
    // auto canvas_h = float(get_canvas_size().get_height());
    // BBS: GUI refactor: move main toolbar to the right
    // original use center as {0.0}, and top is (canvas_h/2), bottom is (-canvas_h/2), also plus inv_camera
    // now change to left_up as {0,0}, and top is 0, bottom is canvas_h
#if BBS_TOOLBAR_ON_TOP
    // float left_pos = m_main_toolbar.get_item("arrange")->render_left_pos;
    const ImVec2 popup_pos = get_toolbar_popup_position();
    imgui->set_next_window_pos(popup_pos.x, popup_pos.y, ImGuiCond_Always, 0.0f, 0.0f);

#else
    const float x = canvas_w - m_main_toolbar.get_width();
    const float y = 0.5f * canvas_h - top * float(wxGetApp().plater()->get_camera().get_zoom());
    imgui->set_next_window_pos(x, y, ImGuiCond_Always, 1.0f, 0.0f);
#endif

    // BBS
    ImGuiWrapper::push_toolbar_style(get_scale());

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, (30.0f * get_scale() - ImGui::GetFontSize()) / 2.0)); // use for titlebar
    imgui->begin(_L("Fill in bed options"), ImGuiWrapper::TOOLBAR_WINDOW_FLAGS);
    ImGui::PopStyleVar(1);

    ArrangeSettings   settings             = get_arrange_settings();
    ArrangeSettings&  settings_out         = get_arrange_settings();
    const float       slider_icon_width    = imgui->get_slider_icon_size().x;
    const float       slider_width         = m_is_dark ? 78.0f * get_scale() : imgui->scaled(4.0f) + slider_icon_width;
    const float       spacing_row_gap      = m_is_dark ? 12.0f * get_scale() : -1.0f;
    auto&             appcfg               = wxGetApp().app_config;
    PrinterTechnology ptech                = current_printer_technology();

    bool        settings_changed = false;
    float       dist_min         = 0.f; // 0 means auto
    std::string dist_key = "min_object_distance", rot_key = "enable_rotation";
    std::string bed_shrink_x_key = "bed_shrink_x", bed_shrink_y_key = "bed_shrink_y";
    std::string multi_material_key  = "allow_multi_materials_on_same_plate";
    std::string avoid_extrusion_key = "avoid_extrusion_cali_region";
    std::string align_to_y_axis_key = "align_to_y_axis";
    std::string postfix;
    // BBS:
    bool seq_print = false;

    if (ptech == ptSLA) {
        postfix = "_sla";
    } else if (ptech == ptFFF) {
        seq_print = &settings == &m_arrange_settings_fff_seq_print;
        if (seq_print) {
            postfix = "_fff_seq_print";
        } else {
            postfix = "_fff";
        }
    }

    dist_key += postfix;
    rot_key += postfix;
    bed_shrink_x_key += postfix;
    bed_shrink_y_key += postfix;

    ImGui::AlignTextToFramePadding();
    imgui->text(_L("Spacing"));
    ImGui::SameLine(0.0f, spacing_row_gap);
    ImGui::PushItemWidth(slider_width);
    float before_dist = settings.distance;
    bool  b_Spacing   = imgui->bbl_slider_float_style("##Spacing", &settings.distance, dist_min, 100.0f, "%5.2f") ||
                     dist_min > settings.distance;
    ImGui::PushItemWidth(1.5 * slider_icon_width);
    // bool b_spacing_input = ImGui::BBLDragFloat("##spacing_input", &settings.distance, 0.05f, 0.0f, 0.0f, "%.2f");

    double dist = settings.distance;

    ImGui::SameLine(0.0f, spacing_row_gap);
    draw_input_double("##spacing_input", &dist, 0.05f, Vec2d(76.0f * get_scale(), 30.f));
    settings.distance = (float) dist;

    if (settings.distance != before_dist) {
        settings.distance     = std::max(dist_min, settings.distance);
        settings_out.distance = settings.distance;
        appcfg->set("arrange", dist_key.c_str(), float_to_string_decimal_point(settings_out.distance));
        settings_changed = true;

        if (settings.checkerboard_layout) {
            m_selection.calculate_checkerboard_preview_offsets(settings.distance);
        }
    }

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4.0f * get_scale());
    imgui->text(_L("0 means auto spacing."));

    ImGui::Separator();

    if (settings.checkerboard_layout) { // do not allow "Auto rotate for arrangement"if checkerboard_layout is enabled
        imgui->disabled_begin(true);
        settings_out.enable_rotation = false;
    }

    if (imgui->bbl_checkbox(_L("Auto rotate for arrangement"), settings.enable_rotation)) {
        settings_out.enable_rotation = settings.enable_rotation;
        appcfg->set("arrange", rot_key.c_str(), settings_out.enable_rotation);
        settings_changed = true;
    }

    if (settings.checkerboard_layout) {
        imgui->disabled_end();
    }

    // only show this option if the printer has micro Lidar and can do first layer scan
    DynamicPrintConfig& current_config = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    const bool          has_lidar      = wxGetApp().preset_bundle->is_bbl_vendor();
    auto                op             = current_config.option("scan_first_layer");
    if (has_lidar && op && op->getBool()) {
        if (imgui->bbl_checkbox(_L("Avoid extrusion calibration region"), settings.avoid_extrusion_cali_region)) {
            settings_out.avoid_extrusion_cali_region = settings.avoid_extrusion_cali_region;
            appcfg->set("arrange", avoid_extrusion_key.c_str(), settings_out.avoid_extrusion_cali_region ? "1" : "0");
            settings_changed = true;
        }
    } else {
        settings_out.avoid_extrusion_cali_region = false;
    }

    // Align to Y axis. Only enable this option when auto rotation not enabled
    {
        if (settings_out.enable_rotation || settings.checkerboard_layout) { // do not allow align to Y axis if rotation is enabled
            imgui->disabled_begin(true);
            settings_out.align_to_y_axis = false;
        }

        if (imgui->bbl_checkbox(_L("Align to Y axis"), settings.align_to_y_axis)) {
            settings_out.align_to_y_axis = settings.align_to_y_axis;
            appcfg->set("arrange", align_to_y_axis_key, settings_out.align_to_y_axis ? "1" : "0");
            settings_changed = true;
        }

        if (settings_out.enable_rotation || settings.checkerboard_layout) {
            imgui->disabled_end();
        }
    }

    {
        bool checkerboard_layout = true;

        if (imgui->bbl_checkbox(_L("Checkerboard Layout"), settings.checkerboard_layout)) {
            settings_out.checkerboard_layout = settings.checkerboard_layout;
            settings_changed                 = true;
            if (settings_out.checkerboard_layout) {
                m_selection.calculate_checkerboard_preview_offsets(settings.distance);
            }

            m_selection.toggle_selection_visible(!settings_out.checkerboard_layout);
        }
    }

    ImGui::ToolPopupFooterSeparator();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGuiWrapper::tool_popup_button_gap(15.0f), 10.0f));
    if (imgui->button(_L("Reset"))) {
        settings_out          = ArrangeSettings{};
        settings_out.distance = std::max(dist_min, settings_out.distance);
        // BBS: add specific arrange settings
        if (seq_print)
            settings_out.is_seq_print = true;

        if (auto printer_structure_opt =
                wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<PrinterStructure>>(
                    "printer_structure")) {
            settings_out.align_to_y_axis = (printer_structure_opt->value == PrinterStructure::psI3);
        } else
            settings_out.align_to_y_axis = false;

        appcfg->set("arrange", dist_key, float_to_string_decimal_point(settings_out.distance));
        appcfg->set("arrange", rot_key, settings_out.enable_rotation ? "1" : "0");
        appcfg->set("arrange", align_to_y_axis_key, settings_out.align_to_y_axis ? "1" : "0");
        settings_changed = true;
    }

    ImGui::SameLine();

    if (imgui->button(_L("Confirm"))) {
        m_selection.toggle_selection_visible(true);
        if (settings.checkerboard_layout) {
            m_selection.paste_objects_from_checkerboard_layout();
        } else {
            wxGetApp().plater()->fill_bed_with_instances();
        }

        this->unregister_extra_render_event(ERenderEvent::FillBedOptions);
        m_selection.clear_clone_offsets();
    }

    ImGui::SameLine();
    if (imgui->button(_L("Cancel"))) {
        this->unregister_extra_render_event(ERenderEvent::FillBedOptions);
        m_selection.clear_clone_offsets();
        m_selection.toggle_selection_visible(true);
    }

    ImGui::PopStyleVar(1);
    imgui->end();

    // BBS
    ImGuiWrapper::pop_toolbar_style();

    return settings_changed;
}

void GLCanvas3D::_render_extra_popup()
{
    if (wxGetApp().plater()->is_selection_empty()) {
        unregister_all_extra_render_event();
        return;
    }

    for (const auto& callback : m_extra_render_callbacks) {
        if (callback) {
            callback();
            break; // only one extra render is allowed at the same time
        }
    }
}

void GLCanvas3D::triger_extra_render_event(ERenderEvent render_event)
{
    size_t index = static_cast<size_t>(render_event);

    if (index >= m_extra_render_callbacks.size()) {
        return;
    }

    m_gizmos.reset_all_states();

    // 关闭其它已注册的回调
    for (size_t i = 0; i < m_extra_render_callbacks.size(); ++i) {
        if (i != index && m_extra_render_callbacks[i]) {
            if (static_cast<ERenderEvent>(i) == ERenderEvent::FillBedOptions) {
                m_selection.toggle_selection_visible(true);
            }

            unregister_extra_render_event(static_cast<ERenderEvent>(i));
        }
    }

    switch (render_event) {
    case ERenderEvent::FillBedOptions: {
        m_extra_render_callbacks[index] = [this]() { this->_render_fill_bed_options(0, 0, 100, 100); };
        ArrangeSettings& settings       = get_arrange_settings();
        settings.checkerboard_layout    = true; // set default value to true each time open the fill bed ui
        m_selection.calculate_checkerboard_preview_offsets(settings.distance);
        m_selection.toggle_selection_visible(false);
        m_main_toolbar.on_set_virtual_item("virtual-fill-bed-item");

        break;
    }

    case ERenderEvent::ObjectCloneOptions: {
        if (m_selection.volumes_count() >= 1) {
            m_extra_render_callbacks[index] = [this]() { this->_render_object_clone_options(0, 0, 100, 100); };
            m_selection.copy_to_clipboard();
            m_clone_settings.clone_num                  = 1;
            m_clone_settings.focus_input_on_open_frames = 2;
            m_selection.calculate_clone_preview_offsets(m_clone_settings.clone_num);
            m_main_toolbar.on_set_virtual_item("virtual-clone-item");
        }
        break;
    }

    default: break;
    }
}

void GLCanvas3D::unregister_extra_render_event(ERenderEvent event)
{
    size_t index = static_cast<size_t>(event);
    if (index >= m_extra_render_callbacks.size()) {
        return;
    }

    m_extra_render_callbacks[index] = nullptr;
    m_main_toolbar.on_set_virtual_item("");
}

bool GLCanvas3D::unregister_all_extra_render_event()
{
    bool has_callback = false;
    for (size_t i = 0; i < m_extra_render_callbacks.size(); i++) {
        if (m_extra_render_callbacks[i]) {
            has_callback                = true;
            m_extra_render_callbacks[i] = nullptr;
        }
    }

    if (has_callback) {
        m_main_toolbar.on_set_virtual_item("");

        m_selection.clear_clone_offsets();
        m_selection.toggle_selection_visible(true);
    }

    return has_callback;
}

Transform3d GLCanvas3D::get_preview_extra_transform()
{
    Transform3d transform = Transform3d::Identity();
    // cr30 need inverse transform
    if (wxGetApp().preset_bundle->machine_is_belt()) {
        DynamicPrintConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
        float               Z_offset = proj_cfg.opt_float("belt_Z_offset");

        Vec3d                    xf3Data(0.0f, -Z_offset, 0.0f);
        Geometry::Transformation trans_offset;
        trans_offset.set_offset(xf3Data);
        transform = beltXForm(trans_offset.get_matrix(), 45.0f).inverse();
    }
    return transform;
}

void GLCanvas3D::_push_render_stage(ERenderPipelineStage stage) { m_render_pipeline_stage_stack.push(stage); }

void GLCanvas3D::_pop_render_stage()
{
    if (m_render_pipeline_stage_stack.size() > 1) {
        m_render_pipeline_stage_stack.pop();
    }
}

ERenderPipelineStage GLCanvas3D::_get_current_render_stage() const { return m_render_pipeline_stage_stack.top(); }

void GLCanvas3D::_render_silhouette_effect()
{
    RenderPipelineStageModifier render_pipeline_stage_modifier(*this, ERenderPipelineStage::Silhouette);

    OpenGLManager& ogl_manager      = wxGetApp().get_opengl_manager();
    float          t_viewport_scale = 1.0f;
    uint32_t       viewport_width   = 0;
    uint32_t       viewport_height  = 0;
    ogl_manager.get_viewport_size(viewport_width, viewport_height);
    viewport_width  = viewport_width * t_viewport_scale;
    viewport_height = viewport_height * t_viewport_scale;
    {
        OpenGLManager::FrameBufferModifier frame_buffer_modifier(ogl_manager, "silhouette", EMSAAType::X4);
        frame_buffer_modifier.set_width(viewport_width).set_height(viewport_height);
    }
    // BBS: render silhouette
    glViewport(0, 0, viewport_width, viewport_height);
    glsafe(::glClearColor(0.0f, 0.0f, 0.0f, 0.0f));
    glsafe(::glClearDepth(1.0f));
    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDisable(GL_BLEND));
    glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));
    GLShaderProgram* p_silhouette_shader = wxGetApp().get_shader("silhouette");
    if (!p_silhouette_shader) {
        BOOST_LOG_TRIVIAL(error) << "Invalid shader: silhouette. Failed to render highlight effect.";
        return;
    }

    p_silhouette_shader->start_using();

    const auto& picking_color = wxGetApp().get_picking_color();
    p_silhouette_shader->set_uniform("u_base_color", picking_color);

    const Camera&      camera            = wxGetApp().plater()->get_camera();
    const Transform3d& view_matrix       = camera.get_view_matrix();
    const Transform3d& projection_matrix = camera.get_projection_matrix();
    const Matrix4d     view_proj         = projection_matrix.matrix() * view_matrix.matrix();
    p_silhouette_shader->set_uniform("u_view_projection_matrix", view_proj);
    _render_objects(GLVolumeCollection::ERenderType::Opaque, false);
    _render_objects(GLVolumeCollection::ERenderType::Transparent, false);

    p_silhouette_shader->stop_using();

    // BBS: end render silhouette

    std::string input_fb_name  = "silhouette";
    const auto& p_frame_buffer = ogl_manager.get_frame_buffer(input_fb_name);
    if (!p_frame_buffer) {
        BOOST_LOG_TRIVIAL(error) << "Invalid framebuffer. Failed to render highlight effect.";
        return;
    }

    int stage = 0;

    const std::array<float, 2> viewport_size{static_cast<float>(viewport_width), static_cast<float>(viewport_height)};

    {
        glViewport(0, 0, viewport_width, viewport_height);
        glsafe(::glDisable(GL_DEPTH_TEST));
        _init_fullscreen_mesh();
        // BBS: gaussian blur
        {
            OpenGLManager::FrameBufferModifier frame_buffer_gaussian_blur33(ogl_manager, "silhouette_gaussian_blur33", EMSAAType::Disabled);
            frame_buffer_gaussian_blur33.set_width(viewport_width).set_height(viewport_height);
        }
        GLShaderProgram* p_gaussian_blur33_shader = wxGetApp().get_shader("gaussian_blur33");
        if (!p_gaussian_blur33_shader) {
            BOOST_LOG_TRIVIAL(error) << "Invalid gaussian_blur33 shader. Failed to render highlight effect.";
            return;
        }

        p_gaussian_blur33_shader->start_using();

        p_gaussian_blur33_shader->set_uniform("u_viewport_size", viewport_size);

        Matrix3f gaussian_blur33_convolution_matrix;
        // https://lodev.org/cgtutor/filtering.html#Gaussian_Blur_
        gaussian_blur33_convolution_matrix.data()[3 * 0 + 0] = 0.077847;
        gaussian_blur33_convolution_matrix.data()[3 * 0 + 1] = 0.123317;
        gaussian_blur33_convolution_matrix.data()[3 * 0 + 2] = 0.077847;
        gaussian_blur33_convolution_matrix.data()[3 * 1 + 0] = 0.123317;
        gaussian_blur33_convolution_matrix.data()[3 * 1 + 1] = 0.195346;
        gaussian_blur33_convolution_matrix.data()[3 * 1 + 2] = 0.123317;
        gaussian_blur33_convolution_matrix.data()[3 * 2 + 0] = 0.077847;
        gaussian_blur33_convolution_matrix.data()[3 * 2 + 1] = 0.123317;
        gaussian_blur33_convolution_matrix.data()[3 * 2 + 2] = 0.077847;
        p_gaussian_blur33_shader->set_uniform("u_convolution_matrix", gaussian_blur33_convolution_matrix);

        const auto color_texture_id = p_frame_buffer->get_color_texture();
        if (!p_frame_buffer->is_texture_valid(color_texture_id)) {
            BOOST_LOG_TRIVIAL(error) << "Invalid silhouette texture. Failed to render highlight effect.";
            return;
        }
        int stage = 0;
        p_gaussian_blur33_shader->set_uniform("u_sampler", stage);
        glsafe(::glActiveTexture(GL_TEXTURE0 + stage));
        glsafe(::glBindTexture(GL_TEXTURE_2D, color_texture_id));

        s_full_screen_mesh.render();

        p_gaussian_blur33_shader->stop_using();

        glsafe(::glEnable(GL_DEPTH_TEST));
        // BBS: end gaussian blur
    }
    ogl_manager.get_viewport_size(viewport_width, viewport_height);
    glViewport(0, 0, viewport_width, viewport_height);
}

void GLCanvas3D::_composite_silhouette_effect()
{
    // BBS: composite silhouette

    OpenGLManager& ogl_manager = wxGetApp().get_opengl_manager();

    const auto& p_frame_buffer = ogl_manager.get_frame_buffer("silhouette_gaussian_blur33");
    if (!p_frame_buffer) {
        BOOST_LOG_TRIVIAL(error) << "Invalid framebuffer. Failed to render highlight effect.";
        return;
    }

    const auto color_texture_id = p_frame_buffer->get_color_texture();
    if (!p_frame_buffer->is_texture_valid(color_texture_id)) {
        BOOST_LOG_TRIVIAL(error) << "Invalid silhouette texture. Failed to render highlight effect.";
        return;
    }

    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));

    GLShaderProgram* p_silhouette_composite_shader = wxGetApp().get_shader("silhouette_composite");
    if (!p_silhouette_composite_shader) {
        BOOST_LOG_TRIVIAL(error) << "Invalid silhouette shader. Failed to render highlight effect.";
        return;
    }
    p_silhouette_composite_shader->start_using();

    uint32_t viewport_width  = 0;
    uint32_t viewport_height = 0;
    ogl_manager.get_viewport_size(viewport_width, viewport_height);

    const float alpha = 0.4f;
    Matrix3f    convolution_matrix;
    convolution_matrix.data()[3 * 0 + 0] = -alpha;
    convolution_matrix.data()[3 * 0 + 1] = -alpha;
    convolution_matrix.data()[3 * 0 + 2] = -alpha;

    convolution_matrix.data()[3 * 1 + 0] = -alpha;
    convolution_matrix.data()[3 * 1 + 1] = alpha * 9.0f;
    convolution_matrix.data()[3 * 1 + 2] = -alpha;

    convolution_matrix.data()[3 * 2 + 0] = -alpha;
    convolution_matrix.data()[3 * 2 + 1] = -alpha;
    convolution_matrix.data()[3 * 2 + 2] = -alpha;
    p_silhouette_composite_shader->set_uniform("u_convolution_matrix", convolution_matrix);

    const std::array<float, 3> viewport_size_alpha{static_cast<float>(viewport_width), static_cast<float>(viewport_height), alpha};
    p_silhouette_composite_shader->set_uniform("u_viewport_size_alpha", viewport_size_alpha);

    const auto& picking_color = wxGetApp().get_picking_color();
    p_silhouette_composite_shader->set_uniform("u_picking_color", picking_color);

    const int stage = 0;
    p_silhouette_composite_shader->set_uniform("u_sampler", stage);
    glsafe(::glActiveTexture(GL_TEXTURE0 + stage));
    glsafe(::glBindTexture(GL_TEXTURE_2D, color_texture_id));

    _init_fullscreen_mesh();

    s_full_screen_mesh.render();

    p_silhouette_composite_shader->stop_using();

    glsafe(::glDisable(GL_BLEND));
    // BBS: end composite silhouette
}

void GLCanvas3D::_init_fullscreen_mesh()
{
    if (s_full_screen_mesh.is_initialized()) {
        return;
    }
    GLModel::Geometry geo;
    geo.format.type          = GLModel::Geometry::EPrimitiveType::Triangles;
    geo.format.vertex_layout = GLModel::Geometry::EVertexLayout::P3T2;

    geo.add_vertex(Vec3f{-1.0f, -1.0f, 0.0f}, Vec2f{0.0f, 0.0f});
    geo.add_vertex(Vec3f{3.0f, -1.0f, 0.0f}, Vec2f{2.0f, 0.0f});
    geo.add_vertex(Vec3f{-1.0f, 3.0f, 0.0f}, Vec2f{0.0f, 2.0f});

    geo.add_triangle(0, 1, 2);

    s_full_screen_mesh.init_from(std::move(geo));
}

void GLCanvas3D::_rebuild_postprocessing_pipeline(OpenGLManager&     ogl_manager,
                                                  const std::string& input_framebuffer_name,
                                                  std::string&       output_framebuffer_name,
                                                  uint32_t           width,
                                                  uint32_t           height)
{
    const bool offscreen_rendering = input_framebuffer_name != OpenGLManager::s_back_frame;
    if (!offscreen_rendering && !ogl_manager.is_fxaa_enabled()) {
        return;
    }

    _init_fullscreen_mesh();

    uint32_t output_texture_id = UINT32_MAX;
    if (ogl_manager.is_fxaa_enabled()) {
        if (!offscreen_rendering) {
            {
                OpenGLManager::FrameBufferModifier fxaa_frame(ogl_manager, "fxaaframe_temp", EMSAAType::Disabled);
                fxaa_frame.set_width(width).set_height(height);
            }

            ogl_manager.blit_framebuffer(OpenGLManager::s_back_frame, "fxaaframe_temp");
        }

        {
            OpenGLManager::FrameBufferModifier fxaa_frame(ogl_manager, "fxaaframe", EMSAAType::Disabled);
            fxaa_frame.set_width(width).set_height(height);
        }

        // BBS: composite main frame
        glsafe(::glDisable(GL_DEPTH_TEST));
        glsafe(::glDisable(GL_BLEND));

        const auto& p_main_frame_buffer = ogl_manager.get_frame_buffer(offscreen_rendering ? input_framebuffer_name : "fxaaframe_temp");
        if (p_main_frame_buffer) {
            output_texture_id = p_main_frame_buffer->get_color_texture();
            if (p_main_frame_buffer->is_texture_valid(output_texture_id)) {
                GLShaderProgram* p_fxaa_shader = ogl_manager.get_shader("fxaa");
                if (p_fxaa_shader) {
                    p_fxaa_shader->start_using();

                    const int stage = 0;
                    p_fxaa_shader->set_uniform("u_sampler", stage);
                    glsafe(::glActiveTexture(GL_TEXTURE0 + stage));
                    glsafe(::glBindTexture(GL_TEXTURE_2D, output_texture_id));

                    const std::array<float, 4> viewport_size{static_cast<float>(width), static_cast<float>(height), 1.0f / width,
                                                             1.0f / height};
                    p_fxaa_shader->set_uniform("u_viewport_size", viewport_size);

                    s_full_screen_mesh.render();

                    // ogl_manager.unbind_shader();
                    p_fxaa_shader->stop_using();

                    const auto& p_fxaa_frame_buffer = ogl_manager.get_frame_buffer("fxaaframe");
                    if (p_fxaa_frame_buffer) {
                        output_texture_id = p_fxaa_frame_buffer->get_color_texture();
                        if (!p_fxaa_frame_buffer->is_texture_valid(output_texture_id)) {
                            BOOST_LOG_TRIVIAL(error) << "Invalid fxaa texture.";
                        }
                    } else {
                        BOOST_LOG_TRIVIAL(error) << "Invalid fxaa framebuffer.";
                    }
                } else {
                    BOOST_LOG_TRIVIAL(error) << "Invalid fxaa shader.";
                }
            } else {
                BOOST_LOG_TRIVIAL(error) << "Invalid main frame texture. Failed to composite main frame.";
            }
        }
    } else if (offscreen_rendering) {
        const auto& p_main_frame_buffer = ogl_manager.get_frame_buffer(input_framebuffer_name);
        if (p_main_frame_buffer) {
            output_texture_id = p_main_frame_buffer->get_color_texture();
        }
    }

    {
        OpenGLManager::FrameBufferModifier output_frame(ogl_manager, output_framebuffer_name);
        output_frame.set_width(width).set_height(height);
    }

    GLShaderProgram* p_mainframe_composite_shader = ogl_manager.get_shader("mainframe_composite");
    if (!p_mainframe_composite_shader) {
        BOOST_LOG_TRIVIAL(error) << "Invalid mainframe composite shader. Failed to composite main frame.";
        return;
    }
    // ogl_manager.bind_shader(p_mainframe_composite_shader);
    p_mainframe_composite_shader->start_using();

    const int stage = 0;
    p_mainframe_composite_shader->set_uniform("u_sampler", stage);
    glsafe(::glActiveTexture(GL_TEXTURE0 + stage));
    glsafe(::glBindTexture(GL_TEXTURE_2D, output_texture_id));

    s_full_screen_mesh.render();

    // ogl_manager.unbind_shader();
    p_mainframe_composite_shader->stop_using();

    // BBS: end composite mainframe
}

static float       identityMatrix[16]   = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
static const float cameraProjection[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};

void GLCanvas3D::_render_3d_navigator()
{
    float          sc                  = get_scale();
    const ImGuiIO& io                  = ImGui::GetIO();
    const float    viewManipulateRight = io.DisplaySize.x;
    auto           config              = DispConfig();
    ImVec2         home_icon_size      = config.getWindowSize(DispConfig::e_wt_reset, sc);
    // Force reset button to be square
    {
        float side     = (home_icon_size.x > home_icon_size.y) ? home_icon_size.x : home_icon_size.y;
        home_icon_size = ImVec2(side, side);
    }
    const bool prepare_view = m_canvas_type == ECanvasType::CanvasView3D;
    const float toolbar_bottom = m_main_toolbar.is_enabled() ? float(get_main_toolbar_height()) : 0.0f;
    const float icon_ygap = prepare_view ? std::max(58.0f * sc, toolbar_bottom + 8.0f * sc) : toolbar_bottom + 10.0f;

    const float prepare_offset_x = prepare_view ? 16.0f * sc : 0.0f;
    const float xgap = 50.0f - prepare_offset_x + _right_leaning_widget_margin();

    const float manipulate_size = 100 * sc;
    float manipulate_xpos = viewManipulateRight - manipulate_size - xgap;
    float manipulate_ypos = icon_ygap;

    // In Assembly View, keep the direction cube and its reset button beside
    // the active right-side Assembly list / Guide panel, top-aligned with it.
    if (m_canvas_type == ECanvasType::CanvasAssembleView && m_assembly_steps) {
        const ImVec2 panel_anchor = m_assembly_steps->get_right_panel_anchor();
        if (panel_anchor.x > 0.0f) {
            const float panel_gap = 12.0f * sc;
            manipulate_xpos = std::max(5.0f * sc, panel_anchor.x - panel_gap - manipulate_size);
            manipulate_ypos = std::max(5.0f * sc, panel_anchor.y);
        }
    }

    const float icon_xpos = manipulate_xpos + (manipulate_size - home_icon_size.x) * 0.5f;
    const float icon_ypos = manipulate_ypos + manipulate_size + 10.0f; // small margin below cube

    m_view_manipulate_rect = ImVec4(manipulate_xpos, manipulate_ypos, manipulate_size, manipulate_size);

    if (!wxGetApp().show_3d_navigator()) {
        if (m_canvas_type == ECanvasType::CanvasAssembleView && m_assembly_steps)
            m_assembly_steps->set_assembly_overlay_rect(
                AssemblyStepsUtils::AssemblyOverlayRect::Navigator, ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f));
        return;
    }

    if (m_canvas_type == ECanvasType::CanvasAssembleView && m_assembly_steps) {
        const float navigator_bottom = icon_ypos + home_icon_size.y;
        m_assembly_steps->set_assembly_overlay_rect(
            AssemblyStepsUtils::AssemblyOverlayRect::Navigator,
            ImVec2(manipulate_xpos, manipulate_ypos),
            ImVec2(manipulate_xpos + manipulate_size, navigator_bottom));
    }

    ImGuizmo::BeginFrame();
    ImGuizmo::AllowAxisFlip(false);

    auto& style = ImGuizmo::GetStyle();
    //     style.Colors[ImGuizmo::COLOR::DIRECTION_X] = ImGuiWrapper::to_ImVec4(ColorRGBA::Y());
    //     style.Colors[ImGuizmo::COLOR::DIRECTION_Y] = ImGuiWrapper::to_ImVec4(ColorRGBA::Z());
    //     style.Colors[ImGuizmo::COLOR::DIRECTION_Z] = ImGuiWrapper::to_ImVec4(ColorRGBA::X());
    const auto color = [](ImU32 rgba) { return ImGui::ColorConvertU32ToFloat4(rgba); };
    const auto feedback = [this, &color](bool pressed) {
        const wxColour ink = toolbar_button_feedback_colour(m_is_dark, pressed);
        return color(IM_COL32(ink.Red(), ink.Green(), ink.Blue(), ink.Alpha()));
    };
    style.Colors[ImGuizmo::TEXT] = color(m_is_dark ? IM_COL32(219, 219, 219, 255) : IM_COL32(78, 89, 105, 255));
    style.Colors[ImGuizmo::TEXT_SELECT] = style.Colors[ImGuizmo::TEXT];
    style.Colors[ImGuizmo::FACE_FRONT_SHADE] = color(m_is_dark ? IM_COL32(52, 61, 73, 255) : IM_COL32(210, 217, 227, 255));
    style.Colors[ImGuizmo::FACE] = color(m_is_dark ? IM_COL32(44, 52, 62, 255) : IM_COL32(198, 207, 219, 255));
    style.Colors[ImGuizmo::FACE_HOVER] = feedback(false);
    style.Colors[ImGuizmo::FACE_SELECT] = feedback(true);
    //     strcpy(style.AxisLabels[ImGuizmo::Axis::Axis_X], "y");
    //     strcpy(style.AxisLabels[ImGuizmo::Axis::Axis_Y], "z");
    //     strcpy(style.AxisLabels[ImGuizmo::Axis::Axis_Z], "x");
    const bool chinese_ui = wxGetApp().current_language_code().BeforeFirst('_') == "zh";
    style.FaceLabelSize = (chinese_ui ? 16.0f : 10.0f) * sc;
    strcpy(style.FaceLabels[ImGuizmo::FACES::FACE_FRONT], _u8L("FRONT").c_str());
    strcpy(style.FaceLabels[ImGuizmo::FACES::FACE_BACK], _u8L("BACK").c_str());
    strcpy(style.FaceLabels[ImGuizmo::FACES::FACE_TOP], _u8L("TOP").c_str());
    strcpy(style.FaceLabels[ImGuizmo::FACES::FACE_BOTTOM], _u8L("BOTTOM").c_str());
    strcpy(style.FaceLabels[ImGuizmo::FACES::FACE_LEFT], _u8L("LEFT").c_str());
    strcpy(style.FaceLabels[ImGuizmo::FACES::FACE_RIGHT], _u8L("RIGHT").c_str());

    const float viewManipulateLeft = 0;
    const float viewManipulateTop  = io.DisplaySize.y;
    const float camDistance        = 8.f;
    ImGuizmo::SetID(0);

    Camera&     camera           = wxGetApp().plater()->get_camera();
    Transform3d m                = Transform3d::Identity();
    m.matrix().block(0, 0, 3, 3) = camera.get_view_rotation().toRotationMatrix();
    // Rotate along X and Z axis for 90 degrees to have Y-up
    const auto coord_mapping_transform = Geometry::rotation_transform(Vec3d(0.5 * PI, 0, 0.5 * PI));
    m                                  = m * coord_mapping_transform;
    float cameraView[16];
    for (unsigned int c = 0; c < 4; ++c) {
        for (unsigned int r = 0; r < 4; ++r) {
            cameraView[c * 4 + r] = m(r, c);
        }
    }

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    imgui.push_bold_font();
    const bool dirty = ImGuizmo::ViewManipulate(cameraView, cameraProjection, ImGuizmo::OPERATION::ROTATE, ImGuizmo::MODE::WORLD,
                                                identityMatrix, camDistance, ImVec2(manipulate_xpos, manipulate_ypos),
                                                ImVec2(manipulate_size, manipulate_size), 0x00101010);
    imgui.pop_bold_font();

    if (dirty) {
        for (unsigned int c = 0; c < 4; ++c) {
            for (unsigned int r = 0; r < 4; ++r) {
                m(r, c) = cameraView[c * 4 + r];
            }
        }
        // Rotate back
        m = m * (coord_mapping_transform.inverse());
        const auto* box = _selection_navigation_enabled() ? _camera_selection_box() : nullptr;
        camera.set_rotation(m, box ? box->center() : camera.bed_rotation_target(camera.get_target()));
        request_extra_frame();
    }

    DispConfig::WindowConfig cfg;
    cfg.bgalpha = 0;
    cfg.padding = {0, 0};
    // config.prepareWindow(DispConfig::e_wt_reset, {xpos,ypos});
    ImVec2 bias = config.getWindowBias(DispConfig::e_wt_reset);
    ImGui::SetNextWindowPos({icon_xpos, icon_ypos}, ImGuiCond_Always, bias);
    ImGui::SetNextWindowSize(home_icon_size);

    config.processWindows(
        "home_icon",
        [&]() {
            // auto size = config.getWindowSize(DispConfig::e_wt_reset, sc);
            if (ImGui::ImageButton3(config.getTextureId(DispConfig::e_tt_home, false), config.getTextureId(DispConfig::e_tt_home, true),
                                    home_icon_size)) {
                reset_view();
                request_extra_frame();
            }
            if (ImGui::IsItemHovered()) {
                const std::string tip_str  = _u8L("angle reset");
                const char*       tip_txt  = tip_str.c_str();
                ImVec2            text_sz  = ImGui::CalcTextSize(tip_txt);
                ImVec2            padding  = ImVec2(8.0f * sc, 6.0f * sc);
                float             bubble_w = text_sz.x + padding.x * 2.0f;
                float             bubble_h = text_sz.y + padding.y * 2.0f;
                float             margin   = 6.0f * sc;

                ImVec2 icon_min = ImGui::GetItemRectMin();
                ImVec2 icon_max = ImGui::GetItemRectMax();
                float  icon_cy  = 0.5f * (icon_min.y + icon_max.y);
                ImVec2 bubble_min(icon_min.x - margin - bubble_w, icon_cy - bubble_h * 0.5f);
                ImVec2 bubble_max(bubble_min.x + bubble_w, bubble_min.y + bubble_h);

                ImDrawList* dl       = ImGui::GetForegroundDrawList();
                ImU32       tip_bg   = IM_COL32(78, 89, 105, 255);
                float       rounding = 6.0f * sc;
                dl->AddRectFilled(bubble_min, bubble_max, tip_bg, rounding, ImDrawFlags_RoundCornersAll);

                float  tri_w = 8.0f * sc;
                float  tri_h = 10.0f * sc;
                float  cy    = 0.5f * (bubble_min.y + bubble_max.y);
                ImVec2 p1(bubble_max.x, cy - tri_h * 0.5f);
                ImVec2 p2(bubble_max.x, cy + tri_h * 0.5f);
                ImVec2 p3(bubble_max.x + tri_w, cy);
                dl->AddTriangleFilled(p1, p2, p3, tip_bg);

                ImU32  white = IM_COL32(255, 255, 255, 255);
                ImVec2 text_pos(bubble_min.x + padding.x, bubble_min.y + padding.y);
                dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), text_pos, white, tip_txt);
            }
        },
        cfg);
}

#define ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT 0
#if ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT
static void debug_output_thumbnail(const ThumbnailData& thumbnail_data)
{
    // debug export of generated image
    wxImage image(thumbnail_data.width, thumbnail_data.height);
    image.InitAlpha();

    for (unsigned int r = 0; r < thumbnail_data.height; ++r) {
        unsigned int rr = (thumbnail_data.height - 1 - r) * thumbnail_data.width;
        for (unsigned int c = 0; c < thumbnail_data.width; ++c) {
            unsigned char* px = (unsigned char*) thumbnail_data.pixels.data() + 4 * (rr + c);
            image.SetRGB((int) c, (int) r, px[0], px[1], px[2]);
            image.SetAlpha((int) c, (int) r, px[3]);
        }
    }

    image.SaveFile("C:/bambu/test/test.png", wxBITMAP_TYPE_PNG);
}
#endif // ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT

static Transform3d thumbnail_volume_world_matrix(const GLVolume& volume,
                                                  const ModelObjectPtrs& model_objects,
                                                  bool assembly_view)
{
    if (!assembly_view)
        return volume.world_matrix();

    const int object_idx   = volume.composite_id.object_id;
    const int volume_idx   = volume.composite_id.volume_id;
    const int instance_idx = volume.composite_id.instance_id;
    if (object_idx < 0 || volume_idx < 0 || instance_idx < 0 ||
        object_idx >= static_cast<int>(model_objects.size()) || model_objects[object_idx] == nullptr)
        return volume.world_matrix();

    const ModelObject* object = model_objects[object_idx];
    if (volume_idx >= static_cast<int>(object->volumes.size()) ||
        instance_idx >= static_cast<int>(object->instances.size()) ||
        object->volumes[volume_idx] == nullptr || object->instances[instance_idx] == nullptr)
        return volume.world_matrix();

    return object->instances[instance_idx]->get_assemble_transformation().get_matrix() *
           object->volumes[volume_idx]->get_assemble_transformation().get_matrix();
}

bool GLCanvas3D::render_thumbnail_internal(ThumbnailData&            thumbnail_data,
                                           const ThumbnailsParams&   thumbnail_params,
                                           PartPlateList&            partplate_list,
                                           ModelObjectPtrs&          model_objects,
                                           const GLVolumeCollection& volumes,
                                           std::vector<ColorRGBA>&   extruder_colors,
                                           GLShaderProgram*          shader,
                                           Camera::EType             camera_type,
                                           bool                      use_top_view,
                                           bool                      for_picking,
                                           bool                      ban_light,
                                           const std::string&        view_type,
                                           GLCanvas3D*               context_canvas)
{
    const bool assembly_thumbnail = view_type == "assembly" || view_type.rfind("assembly_", 0) == 0;
    const std::string camera_view = view_type.rfind("assembly_", 0) == 0
        ? view_type.substr(std::string("assembly_").size())
        : (view_type.empty() || assembly_thumbnail ? "iso" : view_type);
    auto volume_world_matrix = [&model_objects, assembly_thumbnail](const GLVolume& volume) {
        return thumbnail_volume_world_matrix(volume, model_objects, assembly_thumbnail);
    };

    // BBS modify visible calc function
    int           plate_idx          = thumbnail_params.plate_id;
    PartPlate*    plate = plate_idx >= 0 ? partplate_list.get_plate(plate_idx) : nullptr;
    BoundingBoxf3 plate_build_volume;
    if (plate) {
        plate_build_volume = plate->get_build_volume();
    } else {
        // Global and assembly-overview thumbnails frame every model part in one scene.
        for (const GLVolume* volume : volumes.volumes) {
            if (volume != nullptr && !volume->is_modifier && !volume->is_wipe_tower &&
                (!thumbnail_params.printable_only || volume->printable))
                plate_build_volume.merge(volume->bounding_box().transformed(volume_world_matrix(*volume)));
        }
    }
    if (!plate_build_volume.defined) return false;
    plate_build_volume.min(0) -= Slic3r::BuildVolume::SceneEpsilon;
    plate_build_volume.min(1) -= Slic3r::BuildVolume::SceneEpsilon;
    plate_build_volume.min(2) -= Slic3r::BuildVolume::SceneEpsilon;
    plate_build_volume.max(0) += Slic3r::BuildVolume::SceneEpsilon;
    plate_build_volume.max(1) += Slic3r::BuildVolume::SceneEpsilon;
    plate_build_volume.max(2) += Slic3r::BuildVolume::SceneEpsilon;
    /*if (m_config != nullptr) {
        double h = m_config->opt_float("printable_height");
        plate_build_volume.min(2) = std::min(plate_build_volume.min(2), -h);
        plate_build_volume.max(2) = std::max(plate_build_volume.max(2), h);
    }*/

    auto is_visible = [plate_idx, plate_build_volume, &thumbnail_params](const GLVolume& v) {
        bool ret = !thumbnail_params.printable_only || v.printable;
        if (plate_idx >= 0) {
            bool          contained          = false;
            BoundingBoxf3 plate_bbox         = plate_build_volume;
            plate_bbox.min(2)                = -1e10;
            const BoundingBoxf3& volume_bbox = v.transformed_convex_hull_bounding_box();
            if (plate_bbox.contains(volume_bbox) && (volume_bbox.max(2) > 0)) {
                contained = true;
            }
            ret &= contained;
        }
        return ret;
    };

    static ColorRGBA curr_color;

    GLVolumePtrs visible_volumes;
    std::unordered_map<const GLVolume*, size_t> pick_ids_by_volume;
    const bool filter_to_sliced_instances = !thumbnail_params.plate_object_instances.empty();
    std::unordered_map<size_t, size_t> loaded_id_to_labeled_id;
    std::unordered_map<size_t, size_t> labeled_ids;
    for (const PlateObjectBitmapInstance& instance : thumbnail_params.plate_object_instances) {
        labeled_ids.emplace(instance.labeled_id, instance.labeled_id);
        if (instance.loaded_id > 0)
            loaded_id_to_labeled_id.emplace(instance.loaded_id, instance.labeled_id);
    }

    auto resolve_sliced_labeled_id = [&](const GLVolume& volume, size_t& labeled_id) {
        if (!filter_to_sliced_instances) {
            labeled_id = volume.model_object_ID;
            return true;
        }

        const GLVolume::CompositeID& composite_id = volume.composite_id;
        for (const PlateObjectBitmapInstance& sliced_instance : thumbnail_params.plate_object_instances) {
            if (sliced_instance.object_index == composite_id.object_id &&
                sliced_instance.instance_index == composite_id.instance_id) {
                labeled_id = sliced_instance.labeled_id;
                return true;
            }
        }

        if (composite_id.object_id >= 0 && composite_id.instance_id >= 0 &&
            static_cast<size_t>(composite_id.object_id) < model_objects.size()) {
            const ModelObject* model_object = model_objects[composite_id.object_id];
            if (model_object != nullptr && static_cast<size_t>(composite_id.instance_id) < model_object->instances.size()) {
                const ModelInstance* model_instance = model_object->instances[composite_id.instance_id];
                if (model_instance != nullptr) {
                    if (model_instance->loaded_id > 0) {
                        auto loaded_it = loaded_id_to_labeled_id.find(model_instance->loaded_id);
                        if (loaded_it != loaded_id_to_labeled_id.end()) {
                            labeled_id = loaded_it->second;
                            return true;
                        }
                    }

                    const Transform3d gui_transformation = model_instance->get_transformation().get_matrix();
                    for (const PlateObjectBitmapInstance& sliced_instance : thumbnail_params.plate_object_instances) {
                        if (!sliced_instance.object_name.empty() && model_object->name != sliced_instance.object_name)
                            continue;
                        bool same_transformation = true;
                        for (size_t row = 0; row < 4 && same_transformation; ++row) {
                            for (size_t col = 0; col < 4; ++col) {
                                if (std::abs(gui_transformation(row, col) - sliced_instance.transformation[row * 4 + col]) > 1e-6) {
                                    same_transformation = false;
                                    break;
                                }
                            }
                        }
                        if (same_transformation) {
                            labeled_id = sliced_instance.labeled_id;
                            return true;
                        }
                    }
                }
            }
        }

        auto labeled_it = labeled_ids.find(volume.model_object_ID);
        if (labeled_it != labeled_ids.end()) {
            labeled_id = labeled_it->second;
            return true;
        }
        return false;
    };

    for (GLVolume* vol : volumes.volumes) {
        if (!vol->is_modifier && !vol->is_wipe_tower && (!thumbnail_params.parts_only || vol->composite_id.volume_id >= 0)) {
            const bool volume_is_visible = is_visible(*vol);
            size_t sliced_labeled_id = 0;
            const bool matched = volume_is_visible && resolve_sliced_labeled_id(*vol, sliced_labeled_id);
            if (matched) {
                visible_volumes.emplace_back(vol);
                if (filter_to_sliced_instances)
                    pick_ids_by_volume.emplace(vol, sliced_labeled_id);
            }
        }
    }

    BOOST_LOG_TRIVIAL(info) << boost::format(
                                   "render_thumbnail: plate_idx %1% volumes size %2%, shader %3%, use_top_view=%4%, for_picking=%5%") %
                                   plate_idx % visible_volumes.size() % shader % use_top_view % for_picking;
    // BoundingBoxf3 volumes_box = plate_build_volume;
    BoundingBoxf3 volumes_box;
    volumes_box.min.z() = 0;
    volumes_box.max.z() = 0;
    if (!visible_volumes.empty()) {
        for (const GLVolume* vol : visible_volumes)
            volumes_box.merge(vol->bounding_box().transformed(volume_world_matrix(*vol)));
    }
    if (assembly_thumbnail && !volumes_box.defined)
        return false;
    if (!assembly_thumbnail)
        volumes_box.min.z() = -Slic3r::BuildVolume::SceneEpsilon;
    double width        = volumes_box.max.x() - volumes_box.min.x();
    double depth        = volumes_box.max.y() - volumes_box.min.y();
    double height       = volumes_box.max.z() - volumes_box.min.z();
    volumes_box.max.x() = volumes_box.max.x() + width * 0.01f;
    volumes_box.min.x() = volumes_box.min.x() - width * 0.01f;
    volumes_box.max.y() = volumes_box.max.y() + depth * 0.01f;
    volumes_box.min.y() = volumes_box.min.y() - depth * 0.01f;
    volumes_box.max.z() = volumes_box.max.z() + height * 0.01f;
    volumes_box.min.z() = volumes_box.min.z() - height * 0.01f;

    Camera camera;
    camera.set_type(camera_type);
    // BBS modify scene box to plate scene bounding box
    // plate_build_volume.min(2) = - plate_build_volume.max(2);
    camera.set_scene_box(plate_build_volume);
    camera.set_viewport(0, 0, thumbnail_data.width, thumbnail_data.height);
    camera.apply_viewport();

    // BoundingBoxf3 plate_box = plate->get_bounding_box(false);
    // plate_box.min.z() = 0.0;
    // plate_box.max.z() = 0.0;

    if (use_top_view) {
        const BoundingBoxf3& top_view_box = volumes_box.defined ? volumes_box : plate_build_volume;
        const double box_w = std::max(1e-3, double(top_view_box.max(0) - top_view_box.min(0)));
        const double box_h = std::max(1e-3, double(top_view_box.max(1) - top_view_box.min(1)));
        const float center_x = (top_view_box.max(0) + top_view_box.min(0)) * 0.5f;
        const float center_y = (top_view_box.max(1) + top_view_box.min(1)) * 0.5f;
        const float distance_z = std::max(plate_build_volume.max(2) - plate_build_volume.min(2),
                                          top_view_box.max(2) - top_view_box.min(2));
        const Vec3d center(center_x, center_y, 0.f);
        const double scale_x = double(thumbnail_data.width) / box_w;
        const double scale_y = double(thumbnail_data.height) / box_h;
        const double zoom_ratio = std::min(scale_x, scale_y) * 0.9;
        camera.look_at(center + distance_z * Vec3d::UnitZ(), center, Vec3d::UnitY());
        camera.set_zoom(zoom_ratio);
        // camera.select_view("top");
    } else {
        camera.select_view(camera_view);
        camera.zoom_to_box(volumes_box);
    }

    const Transform3d& view_matrix = camera.get_view_matrix();

    camera.apply_projection(plate_build_volume);

    // GLShaderProgram* shader = wxGetApp().get_shader("gouraud_light");
    if (!for_picking && (shader == nullptr)) {
        BOOST_LOG_TRIVIAL(info) << boost::format("render_thumbnail with no picking: shader is null, return directly");
        return false;
    }

    // if (thumbnail_params.transparent_background)
    glsafe(::glClearColor(0.f, 0.f, 0.f, 0.f));

    glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));
    glsafe(::glEnable(GL_DEPTH_TEST));
    if (ban_light) {
        glsafe(::glDisable(GL_BLEND));
    }
    const Transform3d& projection_matrix = camera.get_projection_matrix();

    bool content_complete = true;
    if (for_picking) {
        // if (OpenGLManager::can_multisample())
        //  This flag is often ignored by NVIDIA drivers if rendering into a screen buffer.
        //    glsafe(::glDisable(GL_MULTISAMPLE));
        shader->start_using();

        glsafe(::glDisable(GL_BLEND));

        static const GLfloat INV_255 = 1.0f / 255.0f;

        // do not cull backfaces to show broken geometry, if any
        glsafe(::glDisable(GL_CULL_FACE));

        for (GLVolume* vol : visible_volumes) {
            // Object picking mode. Render the object with a color encoding the object index.
            // we reserve color = (0,0,0) for occluders (as the printbed)
            // so we shift volumes' id by 1 to get the proper color
            // BBS: remove the bed picking logic
            auto pick_id_it = pick_ids_by_volume.find(vol);
            unsigned int id = static_cast<unsigned int>(pick_id_it != pick_ids_by_volume.end() ? pick_id_it->second : vol->model_object_ID);
            // unsigned int id = 1 + volume.second.first;
            unsigned int r = (id & (0x000000FF << 0)) >> 0;
            unsigned int g = (id & (0x000000FF << 8)) >> 8;
            unsigned int b = (id & (0x000000FF << 16)) >> 16;
            unsigned int a = 0xFF;
            vol->model.set_color({(GLfloat) r * INV_255, (GLfloat) g * INV_255, (GLfloat) b * INV_255, (GLfloat) a * INV_255});
            /*curr_color[0] = (GLfloat)r * INV_255;
            curr_color[1] = (GLfloat)g * INV_255;
            curr_color[2] = (GLfloat)b * INV_255;
            curr_color[3] = (GLfloat)a * INV_255;
            shader->set_uniform("uniform_color", curr_color);*/

            const bool is_active           = vol->is_active;
            const bool is_picking          = vol->picking;
            vol->is_active                 = true;
            vol->picking                   = true;
            const Transform3d model_matrix = volume_world_matrix(*vol);
            shader->set_uniform("view_model_matrix", view_matrix * model_matrix);
            shader->set_uniform("projection_matrix", projection_matrix);
            vol->simple_render(shader, model_objects, extruder_colors);
            vol->picking   = is_picking;
            vol->is_active = is_active;
        }

        // glsafe(::glDisableClientState(GL_NORMAL_ARRAY));
        // glsafe(::glDisableClientState(GL_VERTEX_ARRAY));

        glsafe(::glEnable(GL_CULL_FACE));

        // if (OpenGLManager::can_multisample())
        //     glsafe(::glEnable(GL_MULTISAMPLE));
    } else {
        shader->start_using();
        shader->set_uniform("emission_factor", 0.1f);
        shader->set_uniform("ban_light", ban_light);
        shader->set_uniform("assembly_thumbnail", assembly_thumbnail);

        // Creality: add layer color
        Model& model = wxGetApp().plater()->model();
        const bool saving_paint = wxGetApp().plater()->gpu_paint_project_save().exporting();
        const bool painting = !assembly_thumbnail && context_canvas && context_canvas->get_gizmos_manager().is_paint_gizmo();
        auto info = thumbnail_params.plate_id >= 0 ? model.plates_custom_gcodes[thumbnail_params.plate_id]
                                                  : decltype(model.plates_custom_gcodes)::mapped_type{};
        std::vector<ColorRGBA> thumbnail_layer_colors;
        if (!info.gcodes.empty()) {
            const Slic3r::DynamicPrintConfig* config = &wxGetApp().preset_bundle->project_config;
            if (config->has("filament_colour")) {
                std::vector<std::string> filament_colors = (config->option<ConfigOptionStrings>("filament_colour"))->values;
                GLVolumeCollection::apply_custom_gcode(shader, info, filament_colors);
                decode_colors(filament_colors, thumbnail_layer_colors);
            }
        } else {
            shader->set_uniform("layersCount", 0);
        }

        for (GLVolume* vol : visible_volumes) {
            // Painting temporarily makes the scene opaque, including unpainted
            // parts on the same plate. Restore material alpha only in the thumbnail.
            curr_color = vol->color;
            if (painting && !vol->preserve_mmuseg_colors && vol->extruder_id > 0 && size_t(vol->extruder_id) <= extruder_colors.size())
                curr_color.a(extruder_colors[size_t(vol->extruder_id - 1)].a());

            ColorRGBA new_color = adjust_color_for_rendering(curr_color);
            if (ban_light) {
                new_color[3] = (255 - (vol->extruder_id - 1)) / 255.0f;
            }
            vol->model.set_color(new_color);
            const Transform3d model_matrix = volume_world_matrix(*vol);
            shader->set_uniform("volume_world_matrix", model_matrix);
            // BBS set all volume to orange
            // shader->set_uniform("uniform_color", orange);
            /*if (plate_idx > 0) {
                shader->set_uniform("uniform_color", orange);
            }
            else {
                shader->set_uniform("uniform_color", (vol->printable && !vol->is_outside) ? orange : gray);
            }*/
            // MMU hides the source volume. Support, seam and fuzzy skin show
            // it in a neutral color. Neither editor override belongs in a 3MF.
            const bool active = vol->is_active;
            const bool neutral = vol->force_neutral_color;
            Slic3r::ScopeGuard restore_volume([vol, active, neutral] {
                vol->is_active = active;
                vol->force_neutral_color = neutral;
            });
            vol->is_active = true;
            if (saving_paint) vol->force_neutral_color = false;
            shader->set_uniform("view_model_matrix", view_matrix * model_matrix);
            shader->set_uniform("projection_matrix", projection_matrix);
            const Matrix3d view_normal_matrix = view_matrix.matrix().block(0, 0, 3, 3) *
                                                model_matrix.matrix().block(0, 0, 3, 3).inverse().transpose();
            shader->set_uniform("view_normal_matrix", view_normal_matrix);
            bool use_native_thumbnail = false;
            if (gpu_paint_scene_thumbnail_native_required(*vol)) {
                const ModelVolume* source_volume = nullptr;
                if (vol->object_idx() >= 0 && size_t(vol->object_idx()) < model_objects.size()) {
                    const auto* object = model_objects[vol->object_idx()];
                    if (object && vol->volume_idx() >= 0 && size_t(vol->volume_idx()) < object->volumes.size())
                        source_volume = object->volumes[vol->volume_idx()];
                }
                const bool legacy_allowed = source_volume && gpu_paint_thumbnail_legacy_allowed(*vol, *source_volume);
                // Small active-painter saves retain their original CPU path.
                // A large Page never enters get_facets() to create a thumbnail.
                if (!legacy_allowed) {
                    GpuPaintSceneThumbnailOptions options;
                    options.canvas = context_canvas;
                    options.ban_light = ban_light;
                    options.custom_gcode = &info;
                    options.layer_colors = &thumbnail_layer_colors;
                    options.assembly_world_matrix = assembly_thumbnail ? &model_matrix : nullptr;
                    // Assembly coordinates have no print-bed plane.
                    const float min_z = assembly_thumbnail ? std::numeric_limits<float>::lowest() : 0.0f;
                    const double bed_plane_normal_z = assembly_thumbnail ? 0.0 : 1.0;
                    bool pending = false;
                    use_native_thumbnail = gpu_paint_render_committed_scene_overlay(
                        *vol, view_matrix, projection_matrix,
                        {min_z, std::numeric_limits<float>::max()}, {0.0, 0.0, bed_plane_normal_z, 0.0},
                        true, &pending, nullptr, &options) && !pending;
                    shader->start_using();
                    if (!use_native_thumbnail) content_complete = false;
                }
            }
            if (content_complete && !use_native_thumbnail)
                vol->simple_render(shader, model_objects, extruder_colors, ban_light);
            if (!content_complete) break;
        }
        shader->stop_using();
    }

    glsafe(::glDisable(GL_DEPTH_TEST));

    // don't render plate in thumbnail
    // plate->render( false, true, true);

    // restore background color
    // if (thumbnail_params.transparent_background)
    //    glsafe(::glClearColor(1.0f, 1.0f, 1.0f, 1.0f));
    BOOST_LOG_TRIVIAL(info) << boost::format("render_thumbnail: finished");
    return content_complete;
}

void GLCanvas3D::render_thumbnail_framebuffer(ThumbnailData&            thumbnail_data,
                                              unsigned int              w,
                                              unsigned int              h,
                                              const ThumbnailsParams&   thumbnail_params,
                                              PartPlateList&            partplate_list,
                                              ModelObjectPtrs&          model_objects,
                                              const GLVolumeCollection& volumes,
                                              std::vector<ColorRGBA>&   extruder_colors,
                                              GLShaderProgram*          shader,
                                              Camera::EType             camera_type,
                                              bool                      use_top_view,
                                              bool                      for_picking,
                                              bool                      ban_light,
                                              const std::string&        view_type,
                                           GLCanvas3D*               context_canvas)
{
    thumbnail_data.set(w, h);
    if (!thumbnail_data.is_valid())
        return;

    bool multisample = OpenGLManager::can_multisample();
    if (for_picking)
        multisample = false;
    // if (!multisample)
    //     glsafe(::glEnable(GL_MULTISAMPLE));

    GLint max_samples;
    glsafe(::glGetIntegerv(GL_MAX_SAMPLES, &max_samples));
    GLsizei num_samples = max_samples / 2;

    GLuint render_fbo;
    glsafe(::glGenFramebuffers(1, &render_fbo));
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, render_fbo));

    BOOST_LOG_TRIVIAL(info) << boost::format("render_thumbnail prepare: w %1%, h %2%, max_samples  %3%, render_fbo %4%") % w % h %
                                   max_samples % render_fbo;
    GLuint render_tex        = 0;
    GLuint render_tex_buffer = 0;
    if (multisample) {
        // use renderbuffer instead of texture to avoid the need to use glTexImage2DMultisample which is available only since OpenGL 3.2
        glsafe(::glGenRenderbuffers(1, &render_tex_buffer));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_tex_buffer));
        glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, num_samples, GL_RGBA8, w, h));
        glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, render_tex_buffer));
    } else {
        glsafe(::glGenTextures(1, &render_tex));
        glsafe(::glBindTexture(GL_TEXTURE_2D, render_tex));
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
        glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, render_tex, 0));
    }

    GLuint render_depth;
    glsafe(::glGenRenderbuffers(1, &render_depth));
    glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_depth));
    if (multisample)
        glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, num_samples, GL_DEPTH_COMPONENT24, w, h));
    else
        glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT, w, h));

    glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, render_depth));

    GLenum drawBufs[] = {GL_COLOR_ATTACHMENT0};
    glsafe(::glDrawBuffers(1, drawBufs));

    bool content_complete = false;
    if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
        render_thumbnail_internal(thumbnail_data, thumbnail_params, partplate_list, model_objects, volumes, extruder_colors, shader,
                                  camera_type, use_top_view, for_picking, ban_light, view_type, context_canvas)) {

        if (multisample) {
            GLuint resolve_fbo;
            glsafe(::glGenFramebuffers(1, &resolve_fbo));
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, resolve_fbo));

            GLuint resolve_tex;
            glsafe(::glGenTextures(1, &resolve_tex));
            glsafe(::glBindTexture(GL_TEXTURE_2D, resolve_tex));
            glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
            glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, resolve_tex, 0));

            glsafe(::glDrawBuffers(1, drawBufs));

            if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, render_fbo));
                glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resolve_fbo));
                glsafe(::glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_LINEAR));

                glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, resolve_fbo));
                glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*) thumbnail_data.pixels.data()));
                content_complete = true;
            }

            glsafe(::glDeleteTextures(1, &resolve_tex));
            glsafe(::glDeleteFramebuffers(1, &resolve_fbo));
        } else {
            glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*) thumbnail_data.pixels.data()));
            content_complete = true;
        }

#if ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT
        debug_output_thumbnail(thumbnail_data);
#endif // ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT
    } else {
        BOOST_LOG_TRIVIAL(info) << boost::format("render_thumbnail prepare: framebuffer or painted content incomplete");
    }

    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
    glsafe(::glDeleteRenderbuffers(1, &render_depth));
    if (render_tex_buffer != 0)
        glsafe(::glDeleteRenderbuffers(1, &render_tex_buffer));
    if (render_tex != 0)
        glsafe(::glDeleteTextures(1, &render_tex));
    glsafe(::glDeleteFramebuffers(1, &render_fbo));
    if (!content_complete) thumbnail_data.reset();

    // if (!multisample)
    //     glsafe(::glDisable(GL_MULTISAMPLE));
    BOOST_LOG_TRIVIAL(info) << boost::format("render_thumbnail prepare: finished");
}

void GLCanvas3D::render_thumbnail_framebuffer_ext(ThumbnailData&            thumbnail_data,
                                                  unsigned int              w,
                                                  unsigned int              h,
                                                  const ThumbnailsParams&   thumbnail_params,
                                                  PartPlateList&            partplate_list,
                                                  ModelObjectPtrs&          model_objects,
                                                  const GLVolumeCollection& volumes,
                                                  std::vector<ColorRGBA>&   extruder_colors,
                                                  GLShaderProgram*          shader,
                                                  Camera::EType             camera_type,
                                                  bool                      use_top_view,
                                                  bool                      for_picking,
                                                  bool                      ban_light,
                                              const std::string&        view_type,
                                           GLCanvas3D*               context_canvas)
{
    thumbnail_data.set(w, h);
    if (!thumbnail_data.is_valid())
        return;

    bool multisample = OpenGLManager::can_multisample();
    if (for_picking)
        multisample = false;
    // if (!multisample)
    //     glsafe(::glEnable(GL_MULTISAMPLE));

    GLint max_samples;
    glsafe(::glGetIntegerv(GL_MAX_SAMPLES, &max_samples));
    GLsizei num_samples = max_samples / 2;

    GLuint render_fbo;
    glsafe(::glGenFramebuffers(1, &render_fbo));
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, render_fbo));

    GLuint render_tex        = 0;
    GLuint render_tex_buffer = 0;
    if (multisample) {
        // use renderbuffer instead of texture to avoid the need to use glTexImage2DMultisample which is available only since OpenGL 3.2
        glsafe(::glGenRenderbuffers(1, &render_tex_buffer));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_tex_buffer));
        glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, num_samples, GL_RGBA8, w, h));
        glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, render_tex_buffer));
    } else {
        glsafe(::glGenTextures(1, &render_tex));
        glsafe(::glBindTexture(GL_TEXTURE_2D, render_tex));
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
        glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, render_tex, 0));
    }

    GLuint render_depth;
    glsafe(::glGenRenderbuffers(1, &render_depth));
    glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_depth));
    if (multisample)
        glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, num_samples, GL_DEPTH_COMPONENT24, w, h));
    else
        glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT, w, h));

    glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, render_depth));

    GLenum drawBufs[] = {GL_COLOR_ATTACHMENT0};
    glsafe(::glDrawBuffers(1, drawBufs));

    bool content_complete = false;
    if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
        render_thumbnail_internal(thumbnail_data, thumbnail_params, partplate_list, model_objects, volumes, extruder_colors, shader,
                                  camera_type, use_top_view, for_picking, ban_light, view_type, context_canvas)) {

        if (multisample) {
            GLuint resolve_fbo;
            glsafe(::glGenFramebuffers(1, &resolve_fbo));
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, resolve_fbo));

            GLuint resolve_tex;
            glsafe(::glGenTextures(1, &resolve_tex));
            glsafe(::glBindTexture(GL_TEXTURE_2D, resolve_tex));
            glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
            glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, resolve_tex, 0));

            glsafe(::glDrawBuffers(1, drawBufs));

            if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, render_fbo));
                glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resolve_fbo));
                glsafe(::glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_LINEAR));

                glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, resolve_fbo));
                glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*) thumbnail_data.pixels.data()));
                content_complete = true;
            }

            glsafe(::glDeleteTextures(1, &resolve_tex));
            glsafe(::glDeleteFramebuffers(1, &resolve_fbo));
        } else {
            glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*) thumbnail_data.pixels.data()));
            content_complete = true;
        }

#if ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT
        debug_output_thumbnail(thumbnail_data);
#endif // ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT
    }

    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
    glsafe(::glDeleteRenderbuffers(1, &render_depth));
    if (render_tex_buffer != 0)
        glsafe(::glDeleteRenderbuffers(1, &render_tex_buffer));
    if (render_tex != 0)
        glsafe(::glDeleteTextures(1, &render_tex));
    glsafe(::glDeleteFramebuffers(1, &render_fbo));
    if (!content_complete) thumbnail_data.reset();

    // if (!multisample)
    //     glsafe(::glDisable(GL_MULTISAMPLE));
}

void GLCanvas3D::render_thumbnail_legacy(ThumbnailData&            thumbnail_data,
                                         unsigned int              w,
                                         unsigned int              h,
                                         const ThumbnailsParams&   thumbnail_params,
                                         PartPlateList&            partplate_list,
                                         ModelObjectPtrs&          model_objects,
                                         const GLVolumeCollection& volumes,
                                         std::vector<ColorRGBA>&   extruder_colors,
                                         GLShaderProgram*          shader,
                                         Camera::EType             camera_type,
                                         const std::string&        view_type,
                                           GLCanvas3D*               context_canvas)
{
    // check that thumbnail size does not exceed the default framebuffer size
    const Size&  cnv_size = get_canvas_size();
    unsigned int cnv_w    = (unsigned int) cnv_size.get_width();
    unsigned int cnv_h    = (unsigned int) cnv_size.get_height();
    if (w > cnv_w || h > cnv_h) {
        float ratio = std::min((float) cnv_w / (float) w, (float) cnv_h / (float) h);
        w           = (unsigned int) (ratio * (float) w);
        h           = (unsigned int) (ratio * (float) h);
    }

    thumbnail_data.set(w, h);
    if (!thumbnail_data.is_valid())
        return;

    if (!render_thumbnail_internal(thumbnail_data, thumbnail_params, partplate_list, model_objects, volumes, extruder_colors, shader,
                                   camera_type, false, false, false, view_type, context_canvas)) {
        thumbnail_data.reset();
        return;
    }

    glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*) thumbnail_data.pixels.data()));
#if ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT
    debug_output_thumbnail(thumbnail_data);
#endif // ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT

    // restore the default framebuffer size to avoid flickering on the 3D scene
    // wxGetApp().plater()->get_camera().apply_viewport();
}

// BBS: GUI refractor

void GLCanvas3D::_switch_toolbars_icon_filename()
{
    BackgroundTexture::Metadata background_data = toolbar_background_metadata(m_is_dark);
    if (m_canvas_type == ECanvasType::CanvasAssembleView && !m_is_dark)
        background_data.filename.clear();
    if (m_canvas_type != ECanvasType::CanvasAssembleView && m_is_dark)
        background_data.filename = "toolbar_background_main_dark.png";
    if (m_canvas_type == ECanvasType::CanvasView3D)
        background_data.icon_borders.clear();
    m_main_toolbar.init(background_data);
    m_assemble_view_toolbar.init(toolbar_background_metadata(m_is_dark));
    // m_separator_toolbar uses a different background.
    // process toolbar
    {
        auto&                                   processToolBar = wxGetApp().plater()->get_process_toolbar();
        ProcessBar::BackgroundTexture::Metadata bk_data;
        bk_data.filename = m_is_dark ? "process_toolbar_background_dark.svg" : "process_toolbar_background.png";
        bk_data.left     = 16;
        bk_data.top      = 16;
        bk_data.right    = 16;
        bk_data.bottom   = 16;
        processToolBar.init(bk_data);
        processToolBar.set_icon_dirty();
        _update_process_toolbar_item_icons();
    }

    // main toolbar
    {
        GLToolbarItem* item;

        // item = m_main_toolbar.get_item("Printer");
        // if(nullptr != item)
        //   item->set_icon_filename(m_is_dark ? "printer_dark_default.svg" : "printer_light_default.svg");

        item = m_main_toolbar.get_item("add");
        if (nullptr != item)
            item->set_icon_filename(m_is_dark ? "toolbar_open_dark.svg" : "toolbar_open.svg");

        item = m_main_toolbar.get_item("addplate");
        if (nullptr != item)
            item->set_icon_filename(m_is_dark ? "toolbar_add_plate_dark.svg" : "toolbar_add_plate.svg");

        item = m_main_toolbar.get_item("orient");
        if (nullptr != item)
            item->set_icon_filename(m_is_dark ? "toolbar_orient_dark.svg" : "toolbar_orient.svg");

        item = m_main_toolbar.get_item("arrange");
        if (nullptr != item)
            item->set_icon_filename(m_is_dark ? "toolbar_arrange_dark.svg" : "toolbar_arrange.svg");

        item = m_main_toolbar.get_item("splitobjects");
        if (nullptr != item)
            item->set_icon_filename(m_is_dark ? "split_objects_dark.svg" : "split_objects.svg");

        item = m_main_toolbar.get_item("splitvolumes");
        if (nullptr != item)
            item->set_icon_filename(m_is_dark ? "split_parts_dark.svg" : "split_parts.svg");

        item = m_main_toolbar.get_item("layersediting");
        if (nullptr != item)
            item->set_icon_filename(m_is_dark ? "toolbar_variable_layer_height_dark.svg" : "toolbar_variable_layer_height.svg");

        item = m_main_toolbar.get_item("assembly_view");
        if (nullptr != item)
            item->set_icon_filename(m_is_dark ? "toolbar_assemble_dark.svg" : "toolbar_assemble.svg");

        for (size_t i = GLGizmosManager::EType::Move; i < GLGizmosManager::EType::Undefined; i++) {
            GLGizmoBase* gizmo = m_gizmos.get_gizmo(static_cast<GLGizmosManager::EType>(i));
            if (gizmo) {
                std::string    name = gizmo->get_name(false);
                GLToolbarItem* item = m_main_toolbar.get_item(name);
                if (item) {
                    item->set_icon_filename(gizmo->get_icon_filename());
                }
            }
        }
    }

    // assemble view toolbar
    {
        GLToolbarItem* item;
        item = m_assemble_view_toolbar.get_item("assembly_view");
        if (nullptr != item)
            item->set_icon_filename(m_is_dark ? "toolbar_assemble_dark.svg" : "toolbar_assemble.svg");
    }

    // simple object manipulation toolbar
    if (wxGetApp().easy_mode() && m_object_manipulate_toolbar.get_items_count() > 0) {
        const bool object_toolbar_enabled = m_object_manipulate_toolbar.is_enabled();
        m_object_manipulate_toolbar.set_enabled(true);

        GLToolbarItem* item;

        item = m_object_manipulate_toolbar.get_item(_u8L("More"));
        if (nullptr != item)
            item->set_icon_filename(m_is_dark ? "toolbar_more_dark.svg" : "toolbar_more.svg");

        item = m_object_manipulate_toolbar.get_item("arrange");
        if (nullptr != item)
            item->set_icon_filename(m_is_dark ? "toolbar_arrange_dark.svg" : "toolbar_arrange.svg");

        item = m_object_manipulate_toolbar.get_item("orient");
        if (nullptr != item)
            item->set_icon_filename(m_is_dark ? "toolbar_orient_dark.svg" : "toolbar_orient.svg");

        for (size_t i = GLGizmosManager::EType::Move; i < GLGizmosManager::EType::Undefined; i++) {
            GLGizmoBase* gizmo = m_gizmos.get_gizmo(static_cast<GLGizmosManager::EType>(i));
            if (gizmo) {
                GLToolbarItem* item = m_object_manipulate_toolbar.get_item(gizmo->get_name(false));
                if (item)
                    item->set_icon_filename(gizmo->get_icon_filename());
            }
        }
        m_object_manipulate_toolbar.set_icon_dirty();
        m_object_manipulate_toolbar.set_enabled(object_toolbar_enabled);
    }
}
bool GLCanvas3D::_init_toolbars()
{
    if (!_init_ui_simple())
        return false;

    if (!_init_main_toolbar())
        return false;

    // BBS: GUI refractor
    if (!_init_assemble_view_toolbar())
        return false;

    if (!_init_return_toolbar())
        return false;

    if (!_init_separator_toolbar())
        return false;

    if (!_init_select_plate_toolbar())
        return false;

    if (!_init_assembly_view_thumbnail())
        return false;

#if 0
    if (!_init_view_toolbar())
        return false;
#endif

    if (!_init_collapse_toolbar())
        return false;

    if (!_init_process_toolbar())
        return false;

    return true;
}

// BBS: GUI refactor: GLToolbar
bool GLCanvas3D::_init_main_toolbar()
{
    if (!m_main_toolbar.is_enabled())
        return true;

    const bool assembly_view = m_canvas_type == ECanvasType::CanvasAssembleView;
    BackgroundTexture::Metadata background_data = toolbar_background_metadata(m_is_dark);
    if (assembly_view && !m_is_dark)
        background_data.filename.clear();
    if (!assembly_view && m_is_dark)
        background_data.filename = "toolbar_background_main_dark.png";
    if (m_canvas_type == ECanvasType::CanvasView3D)
        background_data.icon_borders.clear();
    if (!m_main_toolbar.init(background_data)) {
        // unable to init the toolbar texture, disable it
        m_main_toolbar.set_enabled(false);
        return true;
    }
    // init arrow
    if (!m_main_toolbar.init_arrow("toolbar_arrow.svg"))
        BOOST_LOG_TRIVIAL(error) << "Main toolbar failed to load arrow texture.";

    // m_gizmos is created at constructor, thus we can init arrow here.
    if (!m_gizmos.init_arrow("toolbar_arrow.svg"))
        BOOST_LOG_TRIVIAL(error) << "Gizmos manager failed to load arrow texture.";

    m_main_toolbar.set_horizontal_expand(!assembly_view && m_canvas_type != ECanvasType::CanvasView3D);
    m_main_toolbar.set_layout_type(GLToolbar::Layout::Horizontal);
    m_main_toolbar.set_horizontal_orientation(GLToolbar::Layout::HO_Right);
    m_main_toolbar.set_vertical_orientation(GLToolbar::Layout::VO_Top);
    m_main_toolbar.set_border(assembly_view ? 5.0f : GLToolbar::Prepare_Padding_Y);
    const bool prepare = m_canvas_type == ECanvasType::CanvasView3D && !wxGetApp().easy_mode();
    m_main_toolbar.set_separator_size(prepare ? prepare_separator_width(1.0f, GLToolbar::Prepare_Gap)
                                              : (assembly_view ? 5.0f : 1.0f));
    m_main_toolbar.set_gap_size(assembly_view ? 4.0f : GLToolbar::Prepare_Gap);
    m_main_toolbar.set_icons_size(assembly_view ? GLToolbar::Default_Icons_Size : GLToolbar::Main_Icons_Size);
    m_main_toolbar.del_all_item();

    if (assembly_view) {
        uint8_t sprite_id = 0;
        const auto add_assembly_gizmo = [this, &sprite_id](GLGizmosManager::EType type, bool overall_only) -> bool {
            GLGizmoBase* gizmo = m_gizmos.get_gizmo(type);
            if (gizmo == nullptr)
                return true;

            GLToolbarItem::Data item;
            item.name          = gizmo->get_name(false);
            item.icon_filename = gizmo->get_icon_filename();
            item.tooltip       = gizmo->get_name(true);
            item.sprite_id     = sprite_id++;
            item.left.action_callback = [this, type]() { m_gizmos.open_gizmo(type); };
            // The final assembly icon pass owns the visible Normal/Disabled
            // glyph. Keep the toolbar state and mouse interaction synchronized
            // with the real gizmo activability, matching BambuStudio.
            item.enabling_callback = [this, gizmo, type]() -> bool {
                if (!gizmo->is_activable())
                    return false;

                const bool is_transform_gizmo = type == GLGizmosManager::EType::Move || type == GLGizmosManager::EType::Rotate;
                return !is_transform_gizmo || !m_assembly_steps ||
                       m_assembly_steps->can_transform_current_selection();
            };
            item.visibility_callback = [this, overall_only]() -> bool {
                if (m_assembly_steps && m_assembly_steps->is_play_or_export_mode())
                    return false;
                return !overall_only || !m_assembly_steps || m_assembly_steps->is_overall_preview_mode();
            };
            return m_main_toolbar.add_item(item);
        };

        // Match BambuStudio: normal steps expose Move/Rotate; Overall Preview
        // exposes the remaining assembly-capable gizmos as well.
        if (!add_assembly_gizmo(GLGizmosManager::EType::Move, false) ||
            !add_assembly_gizmo(GLGizmosManager::EType::Rotate, false) ||
            !add_assembly_gizmo(GLGizmosManager::EType::Assembly, true) ||
            !add_assembly_gizmo(GLGizmosManager::EType::Measure, true) ||
            !add_assembly_gizmo(GLGizmosManager::EType::MmuSegmentation, true))
            return false;

        m_main_toolbar.update_items_state();
        return true;
    }

    GLToolbarItem::Data item;

#if 0
    item.name                 = "Printer";
    item.icon_filename        = m_is_dark ? "printer_dark_default.svg" : "printer_light_default.svg";
    item.tooltip              = _utf8(L("Printer")) + " [" + GUI::shortkey_ctrl_prefix() + "I]";
    item.sprite_id            = 0;
    item.left.action_callback = [this]() {
        if (m_canvas != nullptr)
            wxPostEvent(m_canvas, SimpleEvent(EVT_GLTOOLBAR_PRINTER));
    };
    item.enabling_callback = []() -> bool { return true; };
    if (!m_main_toolbar.add_item(item))
        return false;

    
    if (!m_main_toolbar.add_separator()) {
        return false;
    }
#endif


    item.name          = "add";
    item.icon_filename = m_is_dark ? "toolbar_open_dark.svg" : "toolbar_open.svg";
    item.tooltip       = _utf8(L("Add")) + " [" + GUI::shortkey_ctrl_prefix() + "I]";
    item.sprite_id++;
    item.left.action_callback = [this]() {
        if (m_canvas != nullptr)
            wxPostEvent(m_canvas, SimpleEvent(EVT_GLTOOLBAR_ADD));
    };
    item.enabling_callback = []() -> bool { return wxGetApp().plater()->can_add_model(); };
    if (!m_main_toolbar.add_item(item))
        return false;

    item.name          = "addplate";
    item.icon_filename = m_is_dark ? "toolbar_add_plate_dark.svg" : "toolbar_add_plate.svg";
    item.tooltip       = _utf8(L("Add plate"));
    item.sprite_id++;
    item.left.action_callback = [this]() {
        if (wxGetApp().preset_bundle->machine_is_belt())
            return;
        if (m_canvas != nullptr)
            wxPostEvent(m_canvas, SimpleEvent(EVT_GLTOOLBAR_ADD_PLATE));
    };
    item.enabling_callback = []() -> bool {
        if (wxGetApp().preset_bundle->machine_is_belt())
            return false;
        else
            return wxGetApp().plater()->can_add_plate();
    };
    if (!m_main_toolbar.add_item(item))
        return false;

    if (!m_main_toolbar.add_separator()) {
        return false;
    }

    // move gizmo
    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::Move);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::Move); };
            item.enabling_callback    = [obj]() -> bool { return obj->is_activable(); };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    // rotate gizmo
    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::Rotate);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::Rotate); };
            item.enabling_callback    = [obj]() -> bool { return obj->is_activable(); };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::Scale);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::Scale); };
            item.enabling_callback    = [obj]() -> bool { return obj->is_activable(); };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    item.name          = "orient";
    item.icon_filename = m_is_dark ? "toolbar_orient_dark.svg" : "toolbar_orient.svg";
    item.tooltip       = _utf8(L("Auto orient"));
    item.sprite_id++;
    item.left.action_callback = []() {};
    item.enabling_callback    = []() -> bool { return wxGetApp().plater()->can_arrange(); };
    item.left.toggable        = true; // allow right mouse click
    // BBS: GUI refactor: adjust the main toolbar position
    item.left.render_callback = [this](float left, float right, float bottom, float top) {
        if (m_canvas != nullptr) {
            // wxGetApp().plater()->set_prepare_state(Job::PREPARE_STATE_DEFAULT);
            // wxGetApp().plater()->orient();
            // BBS do not show orient menu
            _render_orient_menu(left, right, bottom, top);
            // NetworkAgent* agent = GUI::wxGetApp().getAgent();
            // if (agent) agent->track_update_property("auto_orient", std::to_string(++auto_orient_count));
        }
    };
    if (!m_main_toolbar.add_item(item))
        return false;

    item.name          = "arrange";
    item.icon_filename = m_is_dark ? "toolbar_arrange_dark.svg" : "toolbar_arrange.svg";
    item.tooltip       = _utf8(L("Arrange all objects")) + " [A]\n" + _utf8(L("Arrange objects on selected plates")) + " [Shift+A]";
    item.sprite_id++;
    item.left.action_callback = []() {};

    item.enabling_callback = [this]() -> bool {
        GLToolbarItem* arrange_item = m_main_toolbar.get_item("arrange");
        if (arrange_item && arrange_item->is_visible()) {
            if (wxGetApp().plater()->model().objects.empty()) {
                return false;
            }

            return true; // need to be always displayed when press the "layout" button
        }
        return wxGetApp().plater()->can_arrange();
    };

    item.left.toggable = true;
    // BBS: GUI refactor: adjust the main toolbar position
    item.left.render_callback = [this](float left, float right, float bottom, float top) {
        if (m_canvas != nullptr) {
            GLToolbarItem* arrange_item = m_main_toolbar.get_item("arrange");
            if (arrange_item && !arrange_item->is_visible()) {
                arrange_item->set_visible(true);
            }
            _render_arrange_menu(left, right, bottom, top);
            //_render_arrange_menu(0.5f * (left + right));
        }
    };
    if (!m_main_toolbar.add_item(item))
        return false;

    item.left.toggable        = false;
    item.left.render_callback = GLToolbarItem::Default_Render_Callback;

    //
    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::Flatten);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::Flatten); };
            item.enabling_callback    = [obj]() -> bool { return obj->is_activable(); };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    if (!m_main_toolbar.add_separator())
        return false;

    item.left.render_callback = GLToolbarItem::Default_Render_Callback;
    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::MmuSegmentation);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;

            item.enabling_callback    = [obj]() -> bool { return obj->is_activable(); };
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::MmuSegmentation); };
            // item.visibility_callback  = [obj]() -> bool { return obj->is_activable(); };
            item.visibility_callback = [obj]() -> bool { return true; };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    item.name          = "layersediting";
    item.icon_filename = m_is_dark ? "toolbar_variable_layer_height_dark.svg" : "toolbar_variable_layer_height.svg";
    item.tooltip       = _utf8(L("Variable layer height"));
    item.sprite_id++;
    item.left.toggable        = true; // ORCA Closes popup if other toolbar icon clicked and it allows closing popup when clicked its button
    item.left.action_callback = [this]() {
        if (m_canvas != nullptr)
            wxPostEvent(m_canvas, SimpleEvent(EVT_GLTOOLBAR_LAYERSEDITING));
    };
    item.visibility_callback = [this]() -> bool {
        bool res = current_printer_technology() == ptFFF;
        // turns off if changing printer technology
        if (!res && m_main_toolbar.is_item_visible("layersediting") && m_main_toolbar.is_item_pressed("layersediting"))
            force_main_toolbar_left_action(get_main_toolbar_item_id("layersediting"));

        return res;
    };
    item.enabling_callback = []() -> bool { return wxGetApp().plater()->can_layers_editing(); };
    if (!m_main_toolbar.add_item(item))
        return false;
    item.left.toggable       = false;
    item.visibility_callback = GLToolbarItem::Default_Visibility_Callback;

    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::FdmSupports);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::FdmSupports); };
            item.enabling_callback    = [obj]() -> bool { return obj->is_activable(); };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::Seam);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::Seam); };
            item.enabling_callback    = [obj]() -> bool { return obj->is_activable(); };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::FuzzySkin);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;

            item.enabling_callback    = [obj]() -> bool { return obj->is_activable(); };
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::FuzzySkin); };
            // item.visibility_callback  = [obj]() -> bool { return obj->is_activable(); };
            item.visibility_callback = [obj]() -> bool { return true; };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::BrimEars);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.toggable        = false;
            item.left.action_callback = [this]() {
                if (m_canvas != nullptr) {
                    wxPostEvent(m_canvas, SimpleEvent(EVT_GLVIEWTOOLBAR_BRIM_EARS));
                }
            };
            item.left.render_callback = GLToolbarItem::Default_Render_Callback;
            item.visible              = true;
            item.visibility_callback  = [this]() -> bool { return true; };
            item.enabling_callback    = [obj, this]() -> bool {
                bool is_activable = obj->is_activable();

                int brim_ears_index = m_main_toolbar.get_item_id(obj->get_name(false));
                if (brim_ears_index >= 0) {
                    if (!is_activable) {
                        m_main_toolbar.set_tooltip(brim_ears_index,
                                                      _u8L("Brim Ears") + ":\n" + _u8L("Please select single object.") + " [E]");
                    } else {
                        m_main_toolbar.set_tooltip(brim_ears_index, _u8L("Brim Ears") + " [E]");
                    }
                }

                return is_activable;
                // const Model& model = wxGetApp().plater()->model();
                // for (const ModelObject* object : model.objects) {
                //    for (const ModelVolume* volume : object->volumes) {
                //        if (volume && volume->emboss_shape.has_value()) {
                //            return true;
                //        }
                //    }
                //}

                // return false;
            };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::Emboss);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.action_callback = [this]() {
                GLGizmoBase* gizmo_emboss = m_gizmos.get_gizmo(GLGizmosManager::EType::Emboss);
                if (gizmo_emboss) {
                    dynamic_cast<GLGizmoEmboss*>(gizmo_emboss)->on_shortcut_key();
                }
            };
            item.enabling_callback   = [obj]() -> bool { return obj->is_activable(); };
            item.visibility_callback = [obj]() -> bool { return true; };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    if (!m_main_toolbar.add_separator())
        return false;

    item.name          = "splitobjects";
    item.icon_filename = m_is_dark ? "split_objects_dark.svg" : "split_objects.svg";
    item.tooltip       = _utf8(L("Split to objects"));
    item.sprite_id++;
    item.left.render_callback = nullptr;
    item.left.action_callback = [this]() {
        if (m_canvas != nullptr)
            wxPostEvent(m_canvas, SimpleEvent(EVT_GLTOOLBAR_SPLIT_OBJECTS));
    };
    item.visibility_callback = GLToolbarItem::Default_Visibility_Callback;
    item.left.toggable       = false;
    item.enabling_callback   = []() -> bool { return wxGetApp().plater()->can_split_to_objects(); };
    if (!m_main_toolbar.add_item(item))
        return false;

    item.name          = "splitvolumes";
    item.icon_filename = m_is_dark ? "split_parts_dark.svg" : "split_parts.svg";
    item.tooltip       = _utf8(L("Split to parts"));
    item.sprite_id++;
    item.left.action_callback = [this]() {
        if (m_canvas != nullptr)
            wxPostEvent(m_canvas, SimpleEvent(EVT_GLTOOLBAR_SPLIT_VOLUMES));
    };
    item.visibility_callback = GLToolbarItem::Default_Visibility_Callback;
    item.enabling_callback   = []() -> bool { return wxGetApp().plater()->can_split_to_volumes(); };
    if (!m_main_toolbar.add_item(item))
        return false;

    if (!m_main_toolbar.add_separator())
        return false;

    item.left.render_callback = GLToolbarItem::Default_Render_Callback;
    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::Cut);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::Cut); };
            item.enabling_callback    = [obj]() -> bool { return obj->is_activable(); };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::MeshBoolean);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::MeshBoolean); };
            item.enabling_callback    = [obj]() -> bool { return obj->is_activable(); };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::Measure);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::Measure); };
            item.enabling_callback    = [obj]() -> bool { return obj->is_activable(); };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::Hollowing);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::Hollowing); };
            item.enabling_callback    = [this, obj, enabled = obj->is_activable()]() mutable -> bool {
                // Rotation previews may cross the bed; keep the last stable toolbar state until release.
                if (m_gizmos.get_current_type() != GLGizmosManager::EType::Rotate || !m_gizmos.is_dragging())
                    enabled = obj->is_activable();
                return enabled;
            };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::Drill);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;
            item.left.action_callback = [this]() { m_gizmos.open_gizmo(GLGizmosManager::EType::Drill); };
            item.enabling_callback    = [this, obj, enabled = obj->is_activable()]() mutable -> bool {
                // Rotation previews may cross the bed; keep the last stable toolbar state until release.
                if (m_gizmos.get_current_type() != GLGizmosManager::EType::Rotate || !m_gizmos.is_dragging())
                    enabled = obj->is_activable();
                return enabled;
            };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    {
        item.name          = "assembly_view";
        item.icon_filename = m_is_dark ? "toolbar_assemble_dark.svg" : "toolbar_assemble.svg";
        item.tooltip       = _utf8(L("Assembly View"));
        item.sprite_id++;
        item.left.toggable        = false;
        item.left.action_callback = [this]() { open_assembly_view(); };
        item.left.render_callback = GLToolbarItem::Default_Render_Callback;
        item.visible              = true;
        item.visibility_callback  = [this]() -> bool { return true; };
        item.enabling_callback    = [this]() -> bool { return wxGetApp().plater()->has_assmeble_view(); };
        if (!m_main_toolbar.add_item(item))
            return false;
    }

    // Legacy AI cloud service support recommendation entry is shielded (#18987, #18988).

    {
        GLGizmoBase* obj = m_gizmos.get_gizmo(GLGizmosManager::EType::TextureMapping);
        if (obj) {
            item.name          = obj->get_name(false);
            item.icon_filename = obj->get_icon_filename();
            item.tooltip       = obj->get_name(true);
            item.sprite_id++;

            item.enabling_callback    = [obj]() -> bool { return obj->is_activable(); };
            item.left.action_callback = [this]() {
                if (m_gizmos.get_current_type() != GLGizmosManager::EType::TextureMapping)
                    wxGetApp().track_usage_event("click_texture_mapping");
                m_gizmos.open_gizmo(GLGizmosManager::EType::TextureMapping);
            };
            item.visibility_callback  = []() -> bool { return true; };
            if (!m_main_toolbar.add_item(item))
                return false;
        }
    }

    GLToolbarItem::Data virtual_item;

    {
        // add virtual item (object-clone), when the clone gui is rendered, the other GLToolbarItem state need to set to  Disabled
        virtual_item.name                 = "virtual-clone-item";
        virtual_item.icon_filename        = "";
        virtual_item.tooltip              = "";
        virtual_item.visible              = false;
        virtual_item.sprite_id            = -1;
        virtual_item.left.action_callback = []() {};
        virtual_item.visibility_callback  = []() { return false; };
        virtual_item.enabling_callback    = [this]() -> bool { return true; };

        virtual_item.left.toggable        = true;
        virtual_item.left.render_callback = GLToolbarItem::Default_Render_Callback;

        if (!m_main_toolbar.add_item(virtual_item))
            return false;
    }

    {
        // add virtual item (object-fill-in-bed), when the object-fill-in-bed gui is rendered, the other GLToolbarItem state need to set to Disabled
        virtual_item.name                 = "virtual-fill-bed-item";
        virtual_item.icon_filename        = "";
        virtual_item.tooltip              = "";
        virtual_item.visible              = false;
        virtual_item.sprite_id            = -1;
        virtual_item.left.action_callback = []() {};
        virtual_item.visibility_callback  = []() { return false; };
        virtual_item.enabling_callback    = [this]() -> bool { return true; };

        virtual_item.left.toggable        = true;
        virtual_item.left.render_callback = GLToolbarItem::Default_Render_Callback;

        if (!m_main_toolbar.add_item(virtual_item))
            return false;
    }

    return true;
}

// BBS: GUI refactor: GLToolbar
bool GLCanvas3D::_init_select_plate_toolbar()
{
    std::string    path   = resources_dir() + "/images/";
    IMToolbarItem* item   = new IMToolbarItem();
    bool           result = item->image_texture.load_from_svg_file(path + "im_all_plates_stats.svg", false, false, false, 128);
    result                = result &&
             item->image_texture_transparent.load_from_svg_file(path + "im_all_plates_stats_transparent.svg", false, false, false, 128);
    m_sel_plate_toolbar.m_all_plates_stats_item = item;

    return result;
}

bool GLCanvas3D::_init_assembly_view_thumbnail()
{
    m_assembly_view_thumbnail.set_enabled(true);
    return true;
}

void GLCanvas3D::_update_select_plate_toolbar_stats_item(bool force_selected)
{
    PartPlateList& plate_list = wxGetApp().plater()->get_partplate_list();
    if (plate_list.get_nonempty_plate_list().size() > 1)
        m_sel_plate_toolbar.show_stats_item = true;
    else
        m_sel_plate_toolbar.show_stats_item = false;

    if (force_selected && m_sel_plate_toolbar.show_stats_item)
        m_sel_plate_toolbar.m_all_plates_stats_item->selected = true;
}

bool GLCanvas3D::_update_imgui_select_plate_toolbar()
{
    bool result = true;
    if (!m_sel_plate_toolbar.is_enabled() || m_sel_plate_toolbar.is_render_finish)
        return false;

    _update_select_plate_toolbar_stats_item();

    m_sel_plate_toolbar.del_all_item();

    PartPlateList& plate_list = wxGetApp().plater()->get_partplate_list();
    for (int i = 0; i < plate_list.get_plate_count(); i++) {
        IMToolbarItem* item  = new IMToolbarItem();
        PartPlate*     plate = plate_list.get_plate(i);
        if (plate && plate->thumbnail_data.is_valid()) {
            item->image_data   = plate->thumbnail_data.pixels;
            item->image_width  = plate->thumbnail_data.width;
            item->image_height = plate->thumbnail_data.height;
            result             = item->generate_texture();
        }
        m_sel_plate_toolbar.m_items.push_back(item);
    }

    m_sel_plate_toolbar.is_display_scrollbar = false;
    return result;
}

bool GLCanvas3D::_update_assembly_view_thumbnail()
{
    if (!m_assembly_view_thumbnail.is_enabled() || wxGetApp().plater() == nullptr)
        return false;

    PartPlateList& partplate_list = wxGetApp().plater()->get_partplate_list();
    ThumbnailData& thumbnail_data = partplate_list.get_thumbnail_assembly_view_data();
    Model& model = wxGetApp().model();
    // Instances may be added after their object was first imported. Heal only
    // missing assembly poses before the thumbnail reads the project-wide layout.
    for (ModelObject* object : model.objects)
        model.set_assembly_pos(object);
    ModelObjectPtrs& model_objects = model.objects;

    size_t signature = m_volumes.volumes.size();
    const auto hash_combine = [](size_t& seed, size_t value) {
        seed ^= value + size_t(0x9e3779b9) + (seed << 6) + (seed >> 2);
    };

    std::vector<BoundingBoxf3> candidate_boxes;
    candidate_boxes.reserve(m_volumes.volumes.size());
    const int plate_count = partplate_list.get_plate_count();
    std::vector<std::vector<BoundingBoxf3>> candidate_boxes_by_plate(static_cast<size_t>(plate_count) + 1);
    hash_combine(signature, static_cast<size_t>(plate_count));
    for (const GLVolume* volume : m_volumes.volumes) {
        if (volume == nullptr || volume->is_modifier || volume->is_wipe_tower || volume->composite_id.volume_id < 0)
            continue;

        const Transform3d matrix = thumbnail_volume_world_matrix(*volume, model_objects, true);
        int plate_idx = -1;
        for (int idx = 0; idx < plate_count; ++idx) {
            PartPlate* plate = partplate_list.get_plate(idx);
            if (plate != nullptr && plate->contain_instance(volume->composite_id.object_id,
                                                            volume->composite_id.instance_id)) {
                plate_idx = idx;
                break;
            }
        }
        hash_combine(signature, static_cast<size_t>(volume->composite_id.object_id + 1));
        hash_combine(signature, static_cast<size_t>(volume->composite_id.volume_id + 1));
        hash_combine(signature, static_cast<size_t>(volume->composite_id.instance_id + 1));
        hash_combine(signature, static_cast<size_t>(plate_idx + 2));
        for (int row = 0; row < 4; ++row)
            for (int col = 0; col < 4; ++col)
                hash_combine(signature, std::hash<double>{}(matrix(row, col)));
        for (int channel = 0; channel < 4; ++channel)
            hash_combine(signature, std::hash<float>{}(volume->color[channel]));

        BoundingBoxf3 box = volume->bounding_box().transformed(matrix);
        if (box.defined) {
            candidate_boxes.emplace_back(box);
            const size_t group_idx = plate_idx >= 0 ? static_cast<size_t>(plate_idx) : static_cast<size_t>(plate_count);
            candidate_boxes_by_plate[group_idx].emplace_back(std::move(box));
        }
    }

    const bool signature_changed = signature != m_assembly_view_thumbnail_signature;
    if (signature_changed) {
        m_assembly_view_thumbnail_signature = signature;
        partplate_list.reset_thumbnail_assembly_view_data();
        m_assembly_view_thumbnail.del_all_item();

        // Auto mode is shown when connected candidates on one plate form a
        // dominant assembly group. Standalone models are ignored, and each
        // AABB is expanded by 3 mm to tolerate a small designed clearance.
        m_assembly_view_auto_visible = false;
        for (const std::vector<BoundingBoxf3>& plate_boxes : candidate_boxes_by_plate) {
            if (plate_boxes.size() < 2)
                continue;

            size_t largest_component = 0;
            size_t connected_candidate_count = 0;
            std::vector<bool> visited(plate_boxes.size(), false);
            for (size_t start = 0; start < plate_boxes.size(); ++start) {
                if (visited[start])
                    continue;

                visited[start] = true;
                std::vector<size_t> pending{start};
                size_t component_size = 0;
                while (!pending.empty()) {
                    const size_t current = pending.back();
                    pending.pop_back();
                    ++component_size;

                    BoundingBoxf3 expanded = plate_boxes[current];
                    expanded.min -= Vec3d(3.0, 3.0, 3.0);
                    expanded.max += Vec3d(3.0, 3.0, 3.0);
                    for (size_t other = 0; other < plate_boxes.size(); ++other) {
                        if (!visited[other] && expanded.intersects(plate_boxes[other])) {
                            visited[other] = true;
                            pending.push_back(other);
                        }
                    }
                }
                // Unrelated standalone models must not lower the assembly ratio.
                // Only components containing at least two connected candidates
                // participate in the 80% calculation.
                if (component_size >= 2) {
                    connected_candidate_count += component_size;
                    largest_component = std::max(largest_component, component_size);
                }
            }

            if (connected_candidate_count >= 2 &&
                largest_component * 100 >= connected_candidate_count * 80) {
                m_assembly_view_auto_visible = true;
                break;
            }
        }
    }

    if (candidate_boxes.size() < 2) {
        if (thumbnail_data.is_valid())
            partplate_list.reset_thumbnail_assembly_view_data();
        m_assembly_view_thumbnail.del_all_item();
        m_assembly_view_auto_visible = false;
        return false;
    }

    if (thumbnail_data.is_valid() && !m_assembly_view_thumbnail.m_items.empty())
        return false;

    if (!thumbnail_data.is_valid()) {
        PartPlate* current_plate = partplate_list.get_curr_plate();
        const unsigned int width  = current_plate != nullptr ? current_plate->plate_thumbnail_width : 512;
        const unsigned int height = current_plate != nullptr ? current_plate->plate_thumbnail_height : 512;
        ThumbnailsParams params{{}, false, true, false, true, -1};

        GLint previous_fbo = 0;
        GLint previous_viewport[4] = {};
        glsafe(::glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous_fbo));
        glsafe(::glGetIntegerv(GL_VIEWPORT, previous_viewport));
        const char* preview_direction = "iso";
        switch (s_assembly_view_preview_direction) {
        case AssemblyViewPreviewDirection::Top:    preview_direction = "top"; break;
        case AssemblyViewPreviewDirection::Bottom: preview_direction = "bottom"; break;
        case AssemblyViewPreviewDirection::Front:  preview_direction = "front"; break;
        case AssemblyViewPreviewDirection::Rear:   preview_direction = "rear"; break;
        case AssemblyViewPreviewDirection::Left:   preview_direction = "left"; break;
        case AssemblyViewPreviewDirection::Right:  preview_direction = "right"; break;
        case AssemblyViewPreviewDirection::Iso:
        default:                                   preview_direction = "iso"; break;
        }
        const std::string assembly_view_type = std::string("assembly_") + preview_direction;
        render_thumbnail(thumbnail_data, width, height, params, m_volumes, Camera::EType::Ortho,
                         false, false, false, assembly_view_type);
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, previous_fbo));
        glsafe(::glViewport(previous_viewport[0], previous_viewport[1], previous_viewport[2], previous_viewport[3]));
    }

    if (!thumbnail_data.is_valid())
        return false;

    m_assembly_view_thumbnail.del_all_item();
    IMToolbarItem* item = new IMToolbarItem();
    item->image_data   = thumbnail_data.pixels;
    item->image_width  = thumbnail_data.width;
    item->image_height = thumbnail_data.height;
    if (!item->generate_texture()) {
        delete item;
        return false;
    }
    m_assembly_view_thumbnail.m_items.push_back(item);
    return true;
}

void GLCanvas3D::open_assembly_view()
{
    if (m_canvas == nullptr)
        return;

    wxGetApp().track_usage_event("click_assembly_view");
    m_gizmos.reset_all_states();
    if (GLCanvas3D* assembly_canvas = wxGetApp().plater()->get_assmeble_canvas3D())
        assembly_canvas->get_gizmos_manager().reset_all_states();
    wxPostEvent(m_canvas, SimpleEvent(EVT_GLVIEWTOOLBAR_ASSEMBLE));
}

void GLCanvas3D::_render_assembly_view_thumbnail_toolbar()
{
    if (m_canvas_type != ECanvasType::CanvasView3D || !m_assembly_view_thumbnail.is_enabled() ||
        m_layers_editing.is_enabled() || m_gizmos.is_running())
        return;

    const std::string mode = wxGetApp().app_config->get("enable_assemble_view_preview");
    if ((mode != "Open" && mode != "Auto") || wxGetApp().plater() == nullptr || !wxGetApp().plater()->has_assmeble_view()) {
        s_show_assembly_view_preview_menu = false;
        return;
    }

    _update_assembly_view_thumbnail();
    if (mode == "Auto" && !m_assembly_view_auto_visible) {
        s_show_assembly_view_preview_menu = false;
        return;
    }
    if (m_assembly_view_thumbnail.m_items.empty() || m_assembly_view_thumbnail.m_items.front() == nullptr ||
        m_assembly_view_thumbnail.m_items.front()->texture_id == 0) {
        s_show_assembly_view_preview_menu = false;
        return;
    }

    const float scale = get_scale();
    const float window_size = 148.0f * scale;
    const float image_size  = 140.0f * scale;
    const Size canvas_size = get_canvas_size();
    const float navigator_reserved_width = wxGetApp().show_3d_navigator()
        ? 100.0f * scale + 50.0f + _right_leaning_widget_margin()
        : 0.0f;
    const float pos_x = std::max(5.0f, static_cast<float>(canvas_size.get_width()) - window_size -
                                       navigator_reserved_width - 10.0f * scale);
    // Group headings and scaled toolbar buttons can extend below the old fixed offset.
    const float toolbar_bottom = m_main_toolbar.is_enabled() ? float(get_main_toolbar_height()) : 0.0f;
    const float pos_y = std::max(64.0f * scale, toolbar_bottom + 10.0f * scale);

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    imgui.set_next_window_pos(pos_x, pos_y, ImGuiCond_Always, 0.0f, 0.0f);
    imgui.set_next_window_size(window_size, window_size, ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, m_is_dark ? ImVec4(57.0f / 255.0f, 60.0f / 255.0f, 60.0f / 255.0f, 1.0f) : ImVec4(1, 1, 1, 1));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 77.0f / 255.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.0f * scale, 4.0f * scale));

    imgui.begin(std::string("AssemblyViewOverview"), ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar |
                                        ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse);
    IMToolbarItem* item = m_assembly_view_thumbnail.m_items.front();
    const ImVec2 image_extent(image_size, image_size);
    const ImVec2 image_pos = ImGui::GetCursorScreenPos();
    const float selector_size = 24.0f * scale;
    const float selector_inset = 3.0f * scale;
    const ImVec2 selector_min(image_pos.x + selector_inset,
                              image_pos.y + image_size - selector_size - selector_inset);
    const ImVec2 selector_max(selector_min.x + selector_size, selector_min.y + selector_size);
    const ImRect selector_rect(selector_min, selector_max);

    ImGui::GetWindowDrawList()->AddRectFilled(image_pos, image_pos + image_extent,
                                              m_is_dark ? IM_COL32(68, 68, 70, 255) : IM_COL32(212, 212, 212, 212));
    ImGui::Image(item->texture_id, image_extent, ImVec2(0, 1), ImVec2(1, 0));
    ImGui::SetCursorScreenPos(image_pos);
    if (ImGui::InvisibleButton("assembly_view_overview_click", image_extent) &&
        !selector_rect.Contains(ImGui::GetIO().MousePos))
        open_assembly_view();
    const bool image_hovered = ImGui::IsItemHovered() && !selector_rect.Contains(ImGui::GetIO().MousePos);
    ImGui::SetItemAllowOverlap();

    GLGizmosManager::MENU_ICON_NAME selected_view_icon =
        m_is_dark ? GLGizmosManager::IC_VIEW_ISO_DARK : GLGizmosManager::IC_VIEW_ISO;
    switch (s_assembly_view_preview_direction) {
    case AssemblyViewPreviewDirection::Top:    selected_view_icon = m_is_dark ? GLGizmosManager::IC_VIEW_TOP_DARK    : GLGizmosManager::IC_VIEW_TOP; break;
    case AssemblyViewPreviewDirection::Bottom: selected_view_icon = m_is_dark ? GLGizmosManager::IC_VIEW_BOTTOM_DARK : GLGizmosManager::IC_VIEW_BOTTOM; break;
    case AssemblyViewPreviewDirection::Front:  selected_view_icon = m_is_dark ? GLGizmosManager::IC_VIEW_FRONT_DARK  : GLGizmosManager::IC_VIEW_FRONT; break;
    case AssemblyViewPreviewDirection::Rear:   selected_view_icon = m_is_dark ? GLGizmosManager::IC_VIEW_REAR_DARK   : GLGizmosManager::IC_VIEW_REAR; break;
    case AssemblyViewPreviewDirection::Left:   selected_view_icon = m_is_dark ? GLGizmosManager::IC_VIEW_LEFT_DARK   : GLGizmosManager::IC_VIEW_LEFT; break;
    case AssemblyViewPreviewDirection::Right:  selected_view_icon = m_is_dark ? GLGizmosManager::IC_VIEW_RIGHT_DARK  : GLGizmosManager::IC_VIEW_RIGHT; break;
    case AssemblyViewPreviewDirection::Iso:
    default:                                   break;
    }

    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    draw_list->AddRectFilled(selector_min, selector_max,
                             m_is_dark ? IM_COL32(68, 68, 70, 240) : IM_COL32(0, 0, 0, 32),
                             4.0f * scale);
    const float selector_icon_margin = 2.0f * scale;
    if (ImTextureID selected_view_icon_id = m_gizmos.get_icon_texture_id(selected_view_icon); selected_view_icon_id != nullptr)
        draw_list->AddImage(selected_view_icon_id, selector_min + ImVec2(selector_icon_margin, selector_icon_margin),
                           selector_max - ImVec2(selector_icon_margin, selector_icon_margin));
    ImGui::SetCursorScreenPos(selector_min);
    if (ImGui::InvisibleButton("assembly_view_preview_menu_button", ImVec2(selector_size, selector_size)))
        s_show_assembly_view_preview_menu = !s_show_assembly_view_preview_menu;
    const bool selector_hovered = ImGui::IsItemHovered();

    if (selector_hovered) {
        const std::string tip = _u8L("Change camera perspective");
        imgui.tooltip(tip, ImGui::CalcTextSize(tip.c_str()).x + imgui.scaled(2.0f));
    } else if (image_hovered) {
        imgui.tooltip(_L("Click to open Assembly View"), ImGui::GetFontSize() * 20.0f);
    }
    if (image_hovered || selector_hovered) {
        set_cursor(ECursorType::Hand);
    } else if (m_cursor_type == ECursorType::Hand) {
        set_cursor(ECursorType::Standard);
    }
    imgui.end();

    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);

    _render_assembly_view_preview_menu(pos_x, pos_y, window_size, window_size);
}

void GLCanvas3D::_render_assembly_view_preview_menu(float anchor_x, float anchor_y, float anchor_width, float anchor_height)
{
    if (!s_show_assembly_view_preview_menu)
        return;

    struct PreviewMenuItem {
        AssemblyViewPreviewDirection direction;
        GLGizmosManager::MENU_ICON_NAME icon;
        std::string label;
    };
    const PreviewMenuItem items[] = {
        {AssemblyViewPreviewDirection::Top,    m_is_dark ? GLGizmosManager::IC_VIEW_TOP_DARK    : GLGizmosManager::IC_VIEW_TOP,    _u8L("Top")},
        {AssemblyViewPreviewDirection::Bottom, m_is_dark ? GLGizmosManager::IC_VIEW_BOTTOM_DARK : GLGizmosManager::IC_VIEW_BOTTOM, _u8L("Bottom")},
        {AssemblyViewPreviewDirection::Front,  m_is_dark ? GLGizmosManager::IC_VIEW_FRONT_DARK  : GLGizmosManager::IC_VIEW_FRONT,  _u8L("Front")},
        {AssemblyViewPreviewDirection::Rear,   m_is_dark ? GLGizmosManager::IC_VIEW_REAR_DARK   : GLGizmosManager::IC_VIEW_REAR,   _u8L("Back")},
        {AssemblyViewPreviewDirection::Left,   m_is_dark ? GLGizmosManager::IC_VIEW_LEFT_DARK   : GLGizmosManager::IC_VIEW_LEFT,   _u8L("Left")},
        {AssemblyViewPreviewDirection::Right,  m_is_dark ? GLGizmosManager::IC_VIEW_RIGHT_DARK  : GLGizmosManager::IC_VIEW_RIGHT,  _u8L("Right")},
        {AssemblyViewPreviewDirection::Iso,    m_is_dark ? GLGizmosManager::IC_VIEW_ISO_DARK    : GLGizmosManager::IC_VIEW_ISO,    _u8L("Isometric")}
    };

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    const Size canvas_size = get_canvas_size();
    const float scale = get_scale();
    const float row_height = 28.0f * scale;
    const float row_spacing = 2.0f * scale;
    const float padding = 10.0f * scale;
    const float menu_width = 168.0f * scale;
    const float menu_height = padding * 2.0f + row_height * 7.0f + row_spacing * 6.0f;
    float menu_x = anchor_x + anchor_width - menu_width;
    float menu_y = anchor_y + anchor_height + 6.0f * scale;
    menu_x = std::max(5.0f, std::min(menu_x, static_cast<float>(canvas_size.get_width()) - menu_width - 5.0f));
    if (menu_y + menu_height > canvas_size.get_height() - 5.0f)
        menu_y = std::max(5.0f, anchor_y - menu_height - 6.0f * scale);

    imgui.set_next_window_pos(menu_x, menu_y, ImGuiCond_Always, 0.0f, 0.0f);
    imgui.set_next_window_size(menu_width, menu_height, ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, m_is_dark ? ImVec4(45.0f / 255.0f, 45.0f / 255.0f, 49.0f / 255.0f, 1.0f)
                                                       : ImVec4(1, 1, 1, 1));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 77.0f / 255.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding, padding));
    imgui.begin(std::string("AssemblyViewPreviewMenu"), ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar |
                                                            ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoMove |
                                                            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse);

    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    const ImU32 text_color = m_is_dark ? IM_COL32_WHITE : IM_COL32(38, 46, 48, 255);
    const float menu_icon_size = 20.0f * scale;
    const ImTextureID selected_icon_id = m_gizmos.get_icon_texture_id(GLGizmosManager::IC_VIEW_OK);
    const float row_width = menu_width - padding * 2.0f;
    for (const PreviewMenuItem& menu_item : items) {
        ImGui::PushID(static_cast<int>(menu_item.direction));
        const ImVec2 row_min = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##assembly_view_preview_item", ImVec2(row_width, row_height))) {
            if (s_assembly_view_preview_direction != menu_item.direction) {
                s_assembly_view_preview_direction = menu_item.direction;
                wxGetApp().plater()->get_partplate_list().reset_thumbnail_assembly_view_data();
                set_as_dirty();
                request_extra_frame();
            }
            s_show_assembly_view_preview_menu = false;
        }
        const bool selected = s_assembly_view_preview_direction == menu_item.direction;
        const bool hovered = ImGui::IsItemHovered();
        if (selected || hovered) {
            draw_list->AddRectFilled(row_min, ImVec2(row_min.x + row_width, row_min.y + row_height),
                                     m_is_dark ? (hovered ? IM_COL32(55, 55, 59, 255) : IM_COL32(10, 10, 10, 255))
                                               : (hovered ? IM_COL32(240, 240, 240, 255) : IM_COL32(248, 248, 248, 255)),
                                     4.0f * scale);
        }

        const float icon_y = row_min.y + (row_height - menu_icon_size) * 0.5f;
        if (selected && selected_icon_id != nullptr)
            draw_list->AddImage(selected_icon_id, ImVec2(row_min.x + 2.0f * scale, icon_y),
                                ImVec2(row_min.x + 22.0f * scale, icon_y + menu_icon_size));
        if (ImTextureID view_icon_id = m_gizmos.get_icon_texture_id(menu_item.icon); view_icon_id != nullptr)
            draw_list->AddImage(view_icon_id, ImVec2(row_min.x + 28.0f * scale, icon_y),
                                ImVec2(row_min.x + 48.0f * scale, icon_y + menu_icon_size));

        const ImVec2 label_size = ImGui::CalcTextSize(menu_item.label.c_str());
        draw_list->AddText(ImVec2(row_min.x + 54.0f * scale,
                                  row_min.y + (row_height - label_size.y) * 0.5f),
                           text_color, menu_item.label.c_str());

        ImGui::SetCursorScreenPos(ImVec2(row_min.x, row_min.y + row_height + row_spacing));
        ImGui::PopID();
    }

    imgui.end();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

// BBS: GUI refactor
// init the assemble view toolbar on the top
bool GLCanvas3D::_init_assemble_view_toolbar()
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": enter,  m_assemble_view_toolbar.is_enabled=" << m_assemble_view_toolbar.is_enabled()
                            << "\n";
    if (!m_assemble_view_toolbar.is_enabled())
        return true;

    /*
        BackgroundTexture::Metadata background_data;
        background_data.filename = m_is_dark ? "toolbar_background_dark.png" : "toolbar_background.png";
        background_data.left = 16;
        background_data.top = 16;
        background_data.right = 16;
        background_data.bottom = 16;
        background_data.icon_borders.push_back(m_is_dark ? "toolbar_border_disable_dark.svg" : "toolbar_border_disable.svg");
        background_data.icon_borders.push_back("toolbar_border_hover.svg");
        background_data.icon_borders.push_back("toolbar_border_press.svg");


        if (!m_assemble_view_toolbar.init(background_data))
        {
            // unable to init the toolbar texture, disable it
            m_assemble_view_toolbar.set_enabled(false);
            return true;
        }
    */
    m_assemble_view_toolbar.set_layout_type(GLToolbar::Layout::Horizontal);
    m_assemble_view_toolbar.set_horizontal_expand(true);
    // BBS: assemble toolbar is at the top and right, we don't need the rounded-corner effect at the left side and the top side
    m_assemble_view_toolbar.set_horizontal_orientation(GLToolbar::Layout::HO_Left);
    m_assemble_view_toolbar.set_vertical_orientation(GLToolbar::Layout::VO_Top);
    m_assemble_view_toolbar.set_border(4.0f);
    m_assemble_view_toolbar.set_separator_size(10);
    m_assemble_view_toolbar.set_gap_size(4);

    m_assemble_view_toolbar.del_all_item();

    {
        GLToolbarItem::Data item;
        item.name                 = "assembly_view";
        item.icon_filename        = m_is_dark ? "toolbar_assemble_dark.svg" : "toolbar_assemble.svg";
        item.tooltip              = _utf8(L("Assembly View"));
        item.sprite_id            = 1;
        item.left.toggable        = false;
        item.left.action_callback = [this]() { open_assembly_view(); };
        item.left.render_callback = GLToolbarItem::Default_Render_Callback;
        item.visible              = true;
        item.visibility_callback  = [this]() -> bool { return true; };
        item.enabling_callback    = [this]() -> bool { return wxGetApp().plater()->has_assmeble_view(); };
        if (!m_assemble_view_toolbar.add_item(item))
            return false;
    }

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": Finished Successfully\n";
    return true;
}

bool GLCanvas3D::_init_return_toolbar()
{
    if (!m_return_toolbar.is_enabled())
        return true;

    return m_return_toolbar.init();
}

bool GLCanvas3D::_init_separator_toolbar()
{
    if (!m_separator_toolbar.is_enabled())
        return true;

#if 0
    BackgroundTexture::Metadata background_data;
    background_data.filename = m_is_dark ? "toolbar_background_dark.png" : "toolbar_background.png";
    background_data.left = 16;
    background_data.top      = 16;
    background_data.right    = 16;
    background_data.bottom   = 16;

    if (!m_separator_toolbar.init(background_data))
    {
        // unable to init the toolbar texture, disable it
        m_separator_toolbar.set_enabled(false);
        return true;
    }
#endif // 0

    m_separator_toolbar.set_layout_type(GLToolbar::Layout::Horizontal);
    // BBS: assemble toolbar is at the top and right, we don't need the rounded-corner effect at the left side and the top side
    m_separator_toolbar.set_horizontal_orientation(GLToolbar::Layout::HO_Left);
    m_separator_toolbar.set_vertical_orientation(GLToolbar::Layout::VO_Top);
    m_separator_toolbar.set_border(1.0f);
    // m_separator_toolbar.set_icons_size(20.0f);
    m_separator_toolbar.set_separator_size(1.0f);
    m_separator_toolbar.set_gap_size(10.0f);

    m_separator_toolbar.del_all_item();

    GLToolbarItem::Data sperate_item;
    sperate_item.name                 = "start_seperator";
    sperate_item.icon_filename        = "seperator.svg";
    sperate_item.sprite_id            = 0;
    sperate_item.left.action_callback = [this]() {};
    sperate_item.visibility_callback  = []() -> bool { return true; };
    sperate_item.enabling_callback    = []() -> bool { return false; };
    if (!m_separator_toolbar.add_item(sperate_item))
        return false;

    return true;
}

// BBS
#if 0
bool GLCanvas3D::_init_view_toolbar()
{
    return wxGetApp().plater()->init_view_toolbar();
}
#endif

bool GLCanvas3D::_init_collapse_toolbar() { return wxGetApp().plater()->init_collapse_toolbar(); }

bool GLCanvas3D::_init_process_toolbar() { return wxGetApp().plater()->init_process_toolbar(); }

bool GLCanvas3D::_set_current() { return m_canvas != nullptr && m_context != nullptr && m_canvas->SetCurrent(*m_context); }

void GLCanvas3D::_resize(unsigned int w, unsigned int h)
{
    if (m_canvas == nullptr && m_context == nullptr)
        return;

    const std::array<unsigned int, 2> new_size = {w, h};
    if (m_old_size == new_size)
        return;

    m_old_size = new_size;

    auto* imgui = wxGetApp().imgui();
    imgui->set_display_size(static_cast<float>(w), static_cast<float>(h));

    request_extra_frame();

    // ensures that this canvas is current
    _set_current();
}

void GLCanvas3D::_update_imgui_scale(ImGuiWrapper& imgui)
{
    const float scale = get_scale();
#ifdef _WIN32
    // WM_SIZE can arrive before DPIAware::rescale updates the app's em unit.
    // Use its same whole-pixel rule at the current DPI for both font sets,
    // avoiding an intermediate atlas with old text and new popup sizes.
    float font_size = float(std::max(10, int(10.f * scale)));
    // On Windows, if manually scaled here, rendering issues can occur when the system's Display
    // scaling is greater than or equal to 300% as the font's size gets too large. So, use imgui font
    // scaling instead (see: ImGuiWrapper::init_font() and issue #3401)
    font_size *= (font_size >= 30.0f) ? 1.0f : 1.5f;
#else
    float font_size = wxGetApp().em_unit();
    // On Linux/GTK, reduce the overall ImGui font scale slightly for a more compact UI
#ifdef __WXGTK__
    font_size *= 1.25f; // previously 1.5f; shrink text sizes across ImGui widgets
#else
    font_size *= 1.5f;
#endif
#endif

#if ENABLE_RETINA_GL
    imgui.set_scaling(font_size, 1.0f, m_retina_helper->get_scale_factor(), scale);
#else
    // Further compact ImGui style spacing on Linux/GTK by slightly reducing style scaling
    float style_scale = m_canvas->GetContentScaleFactor();
#ifdef __WXGTK__
    style_scale *= 0.90f; // reduce paddings, combo item spacing, etc.
#endif
    imgui.set_scaling(font_size, style_scale, 1.0f, scale);
#endif
}

BoundingBoxf3 GLCanvas3D::_max_bounding_box(bool include_gizmos, bool include_bed_model, bool include_plates) const
{
    BoundingBoxf3 bb = volumes_bounding_box();

    // The following is a workaround for gizmos not being taken in account when calculating the tight camera frustrum
    // A better solution would ask the gizmo manager for the bounding box of the current active gizmo, if any
    if (include_gizmos && m_gizmos.is_running()) {
        BoundingBoxf3 sel_bb        = m_selection.get_bounding_box();
        Vec3d         sel_bb_center = sel_bb.center();
        Vec3d         extend_by     = sel_bb.max_size() * Vec3d::Ones();
        bb.merge(BoundingBoxf3(sel_bb_center - extend_by, sel_bb_center + extend_by));
    }

    bb.merge(include_bed_model ? m_bed.extended_bounding_box() : m_bed.build_volume().bounding_volume());
    if (include_plates) {
        bb.merge(wxGetApp().plater()->get_partplate_list().get_bounding_box());
    }

    if (!m_main_toolbar.is_enabled()) {
        const BoundingBoxf3& toolpath_bb = m_gcode_viewer.get_max_bounding_box();
        if (toolpath_bb.max_size() > 0.f)
            bb.merge(toolpath_bb);
        else
            bb.merge(m_gcode_viewer.get_shell_bounding_box());
    }

    if ((m_canvas_type == CanvasView3D) && (fff_print()->config().print_sequence == PrintSequence::ByObject)) {
        float height_to_lid, height_to_rod;
        wxGetApp().plater()->get_partplate_list().get_height_limits(height_to_lid, height_to_rod);
        bb.max.z() = std::max(bb.max.z(), (double) height_to_lid);
    }

    // for visual purpose, to visualize the plate number
    bb.max.y() += 20.0;

    return bb;
}

void GLCanvas3D::_zoom_to_box(const BoundingBoxf3& box, double margin_factor)
{
    m_camera_transition.reset();
    wxGetApp().plater()->get_camera().zoom_to_box(box, margin_factor);
    m_dirty = true;
}

void GLCanvas3D::_start_camera_transition(const Camera::View& from, std::chrono::milliseconds duration)
{
    Camera& camera = wxGetApp().plater()->get_camera();
    const auto to = camera.get_view();
    const bool continuing = m_camera_transition && from.matches(m_camera_transition->displayed);
    m_camera_transition.reset();
    if (!from.matches(to)) {
        m_camera_transition = CameraTransition{from, to, from, CameraClock::now(), duration, !continuing};
        camera.set_view(from);
        m_dirty = true;
        request_extra_frame();
    }
}

void GLCanvas3D::_advance_camera_transition(CameraClock::time_point now)
{
    if (!m_camera_transition)
        return;
    Camera& camera = wxGetApp().plater()->get_camera();
    auto& transition = *m_camera_transition;
    // A different navigation command may have changed the shared camera since the last frame.
    const auto focus = _camera_zoom_center();
    if (!focus || !transition.displayed.matches(camera.get_view()) || (*focus - transition.to.target).squaredNorm() > 1e-12) {
        m_camera_transition.reset();
        return;
    }
    const double progress = std::chrono::duration<double>(now - transition.start) /
                            std::chrono::duration<double>(transition.duration);
    if (progress >= 1.0) {
        camera.set_view(transition.to);
        m_camera_transition.reset();
    } else {
        const double t = std::max(progress, 0.0);
        const double remaining = 1.0 - t;
        // Ease in for a new focus. A wheel retarget is already in motion.
        const double weight = transition.ease_in ? t * t * (3.0 - 2.0 * t) : 1.0 - remaining * remaining * remaining;
        transition.displayed = transition.from.interpolate(transition.to, weight);
        camera.set_view(transition.displayed);
        request_extra_frame();
    }
}

void GLCanvas3D::_update_camera_zoom(double zoom, const Point* mouse_pos)
{
    Camera& camera = wxGetApp().plater()->get_camera();
    const auto from = camera.get_view();
    const auto center = _camera_zoom_center();
    if (center && m_camera_transition && from.matches(m_camera_transition->displayed))
        camera.set_zoom(m_camera_transition->to.zoom);
    const double previous_zoom = camera.get_zoom();
    camera.update_zoom(zoom);
    if (camera.get_zoom() == previous_zoom) {
        camera.set_view(from);
        return;
    }

    if (center) {
        camera.set_target(*center);
        _start_camera_transition(from, std::chrono::milliseconds(160));
    } else if (mouse_pos && wxGetApp().app_config->get_bool("zoom_to_mouse")) {
        // The view and projection still describe the last rendered frame.
        const auto size = get_canvas_size();
        float z = 0.f;
        const Vec3d center = _mouse_to_3d({size.get_width() * 0.5, size.get_height() * 0.5}, &z);
        const Vec3d mouse = _mouse_to_3d(*mouse_pos, &z);
        camera.translate((mouse - center) * (1.0 - previous_zoom / camera.get_zoom()));
    }
    m_dirty = true;
}

void GLCanvas3D::_refresh_if_shown_on_screen()
{
    if (_is_shown_on_screen()) {
        const Size& cnv_size = get_canvas_size();
        _resize((unsigned int) cnv_size.get_width(), (unsigned int) cnv_size.get_height());

        // Because of performance problems on macOS, where PaintEvents are not delivered
        // frequently enough, we call render() here directly when we can.
        render();
    }
}

void GLCanvas3D::_picking_pass()
{
    if (!m_picking_enabled || m_mouse.dragging || m_mouse.position == Vec2d(DBL_MAX, DBL_MAX) || m_gizmos.is_dragging()) {
#if ENABLE_RAYCAST_PICKING_DEBUG
        ImGuiWrapper& imgui = *wxGetApp().imgui();
        imgui.begin(std::string("Hit result"), ImGuiWindowFlags_AlwaysAutoResize);
        imgui.text("Picking disabled");
        imgui.end();
#endif // ENABLE_RAYCAST_PICKING_DEBUG
        return;
    }

    m_hover_volume_idxs.clear();
    m_hover_plate_idxs.clear();

    // Keep plate button hit areas aligned with their rendered positions.
    const int current_plate = wxGetApp().plater()->get_partplate_list().get_curr_plate_index();
    const auto bed_type = SceneRaycaster::EType::Bed;
    if (const auto* bed_raycasters = m_scene_raycaster.get_raycasters(bed_type)) {
        const Transform3d action_transform = m_bed.plate_action_transform();
        const Transform3d edit_transform = m_bed.plate_name_edit_transform();
        for (const auto& item : *bed_raycasters) {
            const int plate_hit_id = int(PartPlate::PLATE_BASE_ID) - SceneRaycaster::decode_id(bed_type, item->get_id());
            if (plate_hit_id < 0 || plate_hit_id >= int(PartPlateList::MAX_PLATES_COUNT * PartPlate::GRABBER_COUNT))
                continue;
            const int action = plate_hit_id % PartPlate::GRABBER_COUNT;
            const int plate_index = plate_hit_id / PartPlate::GRABBER_COUNT;
            if (action == PartPlate::e_at_edit) {
                item->set_transform(plate_index == current_plate ? edit_transform : Transform3d::Identity());
            } else if (PartPlate::is_side_action(action)) {
                item->set_transform(plate_index == current_plate ? action_transform : Transform3d::Identity());
            }
        }
    }

    // BBS: keep the volume raycasters in sync with the live GLVolume transforms.
    // The assembly view changes the instance / volume poses at runtime (keyframes,
    // explosion ratio, gizmo moves) without a full scene reload, so the matrices
    // captured when the raycasters were registered would be stale and the ray
    // would miss the model that is actually drawn.
    {
        std::vector<std::shared_ptr<SceneRaycasterItem>>* volume_raycasters = m_scene_raycaster.get_raycasters(SceneRaycaster::EType::Volume);
        if (volume_raycasters != nullptr) {
            for (const std::shared_ptr<SceneRaycasterItem>& item : *volume_raycasters) {
                if (item == nullptr)
                    continue;
                const int volume_idx = SceneRaycaster::decode_id(SceneRaycaster::EType::Volume, item->get_id());
                if (volume_idx < 0 || volume_idx >= (int) m_volumes.volumes.size())
                    continue;
                const GLVolume* v = m_volumes.volumes[volume_idx];
                if (v == nullptr)
                    continue;
                item->set_transform(v->world_matrix());
                item->set_active(v->is_active);
            }
        }
    }

    // Orca: ignore clipping plane if not applying
    GLGizmoBase*        current_gizmo  = m_gizmos.get_current();
    // BBS: the assembly view uses its own clipping plane (model objects clipper),
    // the other canvases use the gizmo / camera clipping plane.
    ClippingPlane base_clipping_plane = ClippingPlane::ClipsNothing();
    if (m_canvas_type == ECanvasType::CanvasAssembleView)
        base_clipping_plane = m_gizmos.get_assemble_view_clipping_plane();
    else if (!current_gizmo || current_gizmo->apply_clipping_plane())
        base_clipping_plane = m_gizmos.get_clipping_plane();
    const ClippingPlane clipping_plane = base_clipping_plane.inverted_normal();
    const SceneRaycaster::HitResult hit = m_scene_raycaster.hit(m_mouse.position, wxGetApp().plater()->get_camera(), &clipping_plane);
    if (hit.is_valid()) {
        switch (hit.type) {
        case SceneRaycaster::EType::Volume: {
            if (0 <= hit.raycaster_id && hit.raycaster_id < (int) m_volumes.volumes.size()) {
                const GLVolume* volume = m_volumes.volumes[hit.raycaster_id];
                if (volume->is_active && !volume->disabled && (volume->composite_id.volume_id >= 0 || m_render_sla_auxiliaries)) {
                    // Use the surface selected by the ray, including a transparent tower.
                    m_mouse.scene_position = hit.position.cast<double>();
                    // do not add the volume id if any gizmo is active and CTRL is pressed
                    if (m_gizmos.get_current_type() == GLGizmosManager::EType::Undefined || !wxGetKeyState(WXK_CONTROL))
                        m_hover_volume_idxs.emplace_back(hit.raycaster_id);
                    m_gizmos.set_hover_id(-1);
                }
            } else
                assert(false);

            break;
        }
        case SceneRaycaster::EType::Gizmo:
        case SceneRaycaster::EType::FallbackGizmo: {
            const Size& cnv_size = get_canvas_size();
            const bool  inside   = 0 <= m_mouse.position.x() && m_mouse.position.x() < cnv_size.get_width() && 0 <= m_mouse.position.y() &&
                                m_mouse.position.y() < cnv_size.get_height();
            m_gizmos.set_hover_id(inside ? hit.raycaster_id : -1);
            break;
        }
        case SceneRaycaster::EType::Bed: {
            // BBS: add plate picking logic
            int plate_hover_id = PartPlate::PLATE_BASE_ID - hit.raycaster_id;
            if (plate_hover_id >= 0 && plate_hover_id < PartPlateList::MAX_PLATES_COUNT * PartPlate::GRABBER_COUNT) {
                wxGetApp().plater()->get_partplate_list().set_hover_id(plate_hover_id);
                m_hover_plate_idxs.emplace_back(plate_hover_id);
            } else {
                wxGetApp().plater()->get_partplate_list().reset_hover_id();
            }
            m_gizmos.set_hover_id(-1);
            break;
        }
        default: {
            assert(false);
            break;
        }
        }
    } else
        m_gizmos.set_hover_id(-1);

    _update_volumes_hover_state();

#if ENABLE_RAYCAST_PICKING_DEBUG
    if (!ImGui::GetCurrentContext()->WithinFrameScope)
        return;
    ImGuiWrapper& imgui = *wxGetApp().imgui();
    imgui.begin(std::string("Hit result"), ImGuiWindowFlags_AlwaysAutoResize);
    std::string object_type = "None";
    switch (hit.type) {
    case SceneRaycaster::EType::Bed: {
        object_type = "Bed";
        break;
    }
    case SceneRaycaster::EType::Gizmo: {
        object_type = "Gizmo element";
        break;
    }
    case SceneRaycaster::EType::FallbackGizmo: {
        object_type = "Gizmo2 element";
        break;
    }
    case SceneRaycaster::EType::Volume: {
        if (m_volumes.volumes[hit.raycaster_id]->is_wipe_tower)
            object_type = "Volume (Wipe tower)";
        else if (m_volumes.volumes[hit.raycaster_id]->volume_idx() == -int(slaposPad))
            object_type = "Volume (SLA pad)";
        else if (m_volumes.volumes[hit.raycaster_id]->volume_idx() == -int(slaposSupportTree))
            object_type = "Volume (SLA supports)";
        else if (m_volumes.volumes[hit.raycaster_id]->is_modifier)
            object_type = "Volume (Modifier)";
        else
            object_type = "Volume (Part)";
        break;
    }
    default: {
        break;
    }
    }

    auto add_strings_row_to_table = [&imgui](const std::string& col_1, const ImVec4& col_1_color, const std::string& col_2,
                                             const ImVec4& col_2_color, const std::string& col_3 = "",
                                             const ImVec4& col_3_color = ImGui::GetStyleColorVec4(ImGuiCol_Text)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        imgui.text_colored(col_1_color, col_1.c_str());
        ImGui::TableSetColumnIndex(1);
        imgui.text_colored(col_2_color, col_2.c_str());
        if (!col_3.empty()) {
            ImGui::TableSetColumnIndex(2);
            imgui.text_colored(col_3_color, col_3.c_str());
        }
    };

    char buf[1024];
    if (hit.type != SceneRaycaster::EType::None) {
        if (ImGui::BeginTable("Hit", 2)) {
            add_strings_row_to_table("Object ID", ImGuiWrapper::COL_ORANGE_LIGHT, std::to_string(hit.raycaster_id),
                                     ImGui::GetStyleColorVec4(ImGuiCol_Text));
            add_strings_row_to_table("Type", ImGuiWrapper::COL_ORANGE_LIGHT, object_type, ImGui::GetStyleColorVec4(ImGuiCol_Text));
            sprintf(buf, "%.3f, %.3f, %.3f", hit.position.x(), hit.position.y(), hit.position.z());
            add_strings_row_to_table("Position", ImGuiWrapper::COL_ORANGE_LIGHT, std::string(buf), ImGui::GetStyleColorVec4(ImGuiCol_Text));
            sprintf(buf, "%.3f, %.3f, %.3f", hit.normal.x(), hit.normal.y(), hit.normal.z());
            add_strings_row_to_table("Normal", ImGuiWrapper::COL_ORANGE_LIGHT, std::string(buf), ImGui::GetStyleColorVec4(ImGuiCol_Text));
            ImGui::EndTable();
        }
    } else
        imgui.text("NO HIT");

    ImGui::Separator();
    imgui.text("Registered for picking:");
    if (ImGui::BeginTable("Raycasters", 2)) {
        sprintf(buf, "%d (%d)", (int) m_scene_raycaster.beds_count(), (int) m_scene_raycaster.active_beds_count());
        add_strings_row_to_table("Beds", ImGuiWrapper::COL_ORANGE_LIGHT, std::string(buf), ImGui::GetStyleColorVec4(ImGuiCol_Text));
        sprintf(buf, "%d (%d)", (int) m_scene_raycaster.volumes_count(), (int) m_scene_raycaster.active_volumes_count());
        add_strings_row_to_table("Volumes", ImGuiWrapper::COL_ORANGE_LIGHT, std::string(buf), ImGui::GetStyleColorVec4(ImGuiCol_Text));
        sprintf(buf, "%d (%d)", (int) m_scene_raycaster.gizmos_count(), (int) m_scene_raycaster.active_gizmos_count());
        add_strings_row_to_table("Gizmo elements", ImGuiWrapper::COL_ORANGE_LIGHT, std::string(buf),
                                 ImGui::GetStyleColorVec4(ImGuiCol_Text));
        sprintf(buf, "%d (%d)", (int) m_scene_raycaster.fallback_gizmos_count(), (int) m_scene_raycaster.active_fallback_gizmos_count());
        add_strings_row_to_table("Gizmo2 elements", ImGuiWrapper::COL_ORANGE_LIGHT, std::string(buf),
                                 ImGui::GetStyleColorVec4(ImGuiCol_Text));
        ImGui::EndTable();
    }

    std::vector<std::shared_ptr<SceneRaycasterItem>>* gizmo_raycasters = m_scene_raycaster.get_raycasters(SceneRaycaster::EType::Gizmo);
    if (gizmo_raycasters != nullptr && !gizmo_raycasters->empty()) {
        ImGui::Separator();
        imgui.text("Gizmo raycasters IDs:");
        if (ImGui::BeginTable("GizmoRaycasters", 3)) {
            for (size_t i = 0; i < gizmo_raycasters->size(); ++i) {
                add_strings_row_to_table(std::to_string(i), ImGuiWrapper::COL_ORANGE_LIGHT,
                                         std::to_string(
                                             SceneRaycaster::decode_id(SceneRaycaster::EType::Gizmo, (*gizmo_raycasters)[i]->get_id())),
                                         ImGui::GetStyleColorVec4(ImGuiCol_Text),
                                         to_string(Geometry::Transformation((*gizmo_raycasters)[i]->get_transform()).get_offset()),
                                         ImGui::GetStyleColorVec4(ImGuiCol_Text));
            }
            ImGui::EndTable();
        }
    }

    std::vector<std::shared_ptr<SceneRaycasterItem>>* gizmo2_raycasters = m_scene_raycaster.get_raycasters(
        SceneRaycaster::EType::FallbackGizmo);
    if (gizmo2_raycasters != nullptr && !gizmo2_raycasters->empty()) {
        ImGui::Separator();
        imgui.text("Gizmo2 raycasters IDs:");
        if (ImGui::BeginTable("Gizmo2Raycasters", 3)) {
            for (size_t i = 0; i < gizmo2_raycasters->size(); ++i) {
                add_strings_row_to_table(std::to_string(i), ImGuiWrapper::COL_ORANGE_LIGHT,
                                         std::to_string(SceneRaycaster::decode_id(SceneRaycaster::EType::FallbackGizmo,
                                                                                  (*gizmo2_raycasters)[i]->get_id())),
                                         ImGui::GetStyleColorVec4(ImGuiCol_Text),
                                         to_string(Geometry::Transformation((*gizmo2_raycasters)[i]->get_transform()).get_offset()),
                                         ImGui::GetStyleColorVec4(ImGuiCol_Text));
            }
            ImGui::EndTable();
        }
    }

    imgui.end();
#endif // ENABLE_RAYCAST_PICKING_DEBUG
}

void GLCanvas3D::_rectangular_selection_picking_pass()
{
    m_gizmos.set_hover_id(-1);

    std::set<int> idxs;

    if (m_picking_enabled) {
        const size_t width  = std::max<size_t>(m_rectangle_selection.get_width(), 1);
        const size_t height = std::max<size_t>(m_rectangle_selection.get_height(), 1);

        const OpenGLManager::EFramebufferType framebuffers_type = OpenGLManager::get_framebuffers_type();
        bool                                  use_framebuffer   = framebuffers_type != OpenGLManager::EFramebufferType::Unknown;

        GLuint render_fbo   = 0;
        GLuint render_tex   = 0;
        GLuint render_depth = 0;
        if (use_framebuffer) {
            // setup a framebuffer which covers only the selection rectangle
            if (framebuffers_type == OpenGLManager::EFramebufferType::Arb) {
                glsafe(::glGenFramebuffers(1, &render_fbo));
                glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, render_fbo));
            } else {
                glsafe(::glGenFramebuffers(1, &render_fbo));
                glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, render_fbo));
            }
            glsafe(::glGenTextures(1, &render_tex));
            glsafe(::glBindTexture(GL_TEXTURE_2D, render_tex));
            glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
            if (framebuffers_type == OpenGLManager::EFramebufferType::Arb) {
                glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, render_tex, 0));
                glsafe(::glGenRenderbuffers(1, &render_depth));
                glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_depth));
                glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT, width, height));
                glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, render_depth));
            } else {
                glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, render_tex, 0));
                glsafe(::glGenRenderbuffers(1, &render_depth));
                glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_depth));
                glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT, width, height));
                glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, render_depth));
            }
            const GLenum drawBufs[] = {GL_COLOR_ATTACHMENT0};
            glsafe(::glDrawBuffers(1, drawBufs));
            if (framebuffers_type == OpenGLManager::EFramebufferType::Arb) {
                if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                    use_framebuffer = false;
            } else {
                if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                    use_framebuffer = false;
            }
        }

        if (m_multisample_allowed)
            // This flag is often ignored by NVIDIA drivers if rendering into a screen buffer.
            glsafe(::glDisable(GL_MULTISAMPLE));

        glsafe(::glDisable(GL_BLEND));
        glsafe(::glEnable(GL_DEPTH_TEST));

        glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));

        Camera& main_camera = wxGetApp().plater()->get_camera();
        Camera  framebuffer_camera;
        Camera* camera = &main_camera;
        if (use_framebuffer) {
            // setup a camera which covers only the selection rectangle
            // Keep the same projection type as the main camera (ortho vs perspective),
            // otherwise rectangular selection may fail in orthographic view.
            framebuffer_camera.set_type(main_camera.get_type());

            const std::array<int, 4>& viewport    = camera->get_viewport();
            const double              near_left   = camera->get_near_left();
            const double              near_bottom = camera->get_near_bottom();
            const double              near_width  = camera->get_near_width();
            const double              near_height = camera->get_near_height();

            const double ratio_x = near_width / double(viewport[2]);
            const double ratio_y = near_height / double(viewport[3]);

            const double rect_near_left   = near_left + double(m_rectangle_selection.get_left()) * ratio_x;
            const double rect_near_bottom = near_bottom + (double(viewport[3]) - double(m_rectangle_selection.get_bottom())) * ratio_y;
            double       rect_near_right  = near_left + double(m_rectangle_selection.get_right()) * ratio_x;
            double       rect_near_top    = near_bottom + (double(viewport[3]) - double(m_rectangle_selection.get_top())) * ratio_y;

            if (rect_near_left == rect_near_right)
                rect_near_right = rect_near_left + ratio_x;
            if (rect_near_bottom == rect_near_top)
                rect_near_top = rect_near_bottom + ratio_y;

            framebuffer_camera.look_at(camera->get_position(), camera->get_target(), camera->get_dir_up());
            framebuffer_camera.apply_projection(rect_near_left, rect_near_right, rect_near_bottom, rect_near_top, camera->get_near_z(),
                                                camera->get_far_z());
            framebuffer_camera.set_viewport(0, 0, width, height);
            framebuffer_camera.apply_viewport();
            camera = &framebuffer_camera;
        }

        _render_volumes_for_picking(*camera);
        // BBS: remove the bed picking logic
        //_render_bed_for_picking(!wxGetApp().plater()->get_camera().is_looking_downward());

        if (m_multisample_allowed)
            glsafe(::glEnable(GL_MULTISAMPLE));

        const size_t px_count = width * height;

        const size_t left = use_framebuffer ? 0 : (size_t) m_rectangle_selection.get_left();
        const size_t top  = use_framebuffer ? 0 : (size_t) get_canvas_size().get_height() - (size_t) m_rectangle_selection.get_top();
#define USE_PARALLEL 1
#if USE_PARALLEL
        struct Pixel
        {
            std::array<GLubyte, 4> data;
            // Only non-interpolated colors are valid, those have their lowest three bits zeroed.
            bool valid() const { return picking_checksum_alpha_channel(data[0], data[1], data[2]) == data[3]; }
            // we reserve color = (0,0,0) for occluders (as the printbed)
            // volumes' id are shifted by 1
            // see: _render_volumes_for_picking()
            // BBS: remove the bed picking logic
            int id() const { return data[0] + (data[1] << 8) + (data[2] << 16); }
            // int id() const { return data[0] + (data[1] << 8) + (data[2] << 16) - 1; }
        };

        std::vector<Pixel> frame(px_count);
        glsafe(::glReadPixels(left, top, width, height, GL_RGBA, GL_UNSIGNED_BYTE, (void*) frame.data()));

        tbb::spin_mutex mutex;
        tbb::parallel_for(tbb::blocked_range<size_t>(0, frame.size(), (size_t) width),
                          [this, &frame, &idxs, &mutex](const tbb::blocked_range<size_t>& range) {
                              for (size_t i = range.begin(); i < range.end(); ++i)
                                  if (frame[i].valid()) {
                                      int volume_id = frame[i].id();
                                      if (0 <= volume_id && volume_id < (int) m_volumes.volumes.size()) {
                                          mutex.lock();
                                          idxs.insert(volume_id);
                                          mutex.unlock();
                                      }
                                  }
                          });
#else
        std::vector<GLubyte> frame(4 * px_count);
        glsafe(::glReadPixels(left, top, width, height, GL_RGBA, GL_UNSIGNED_BYTE, (void*) frame.data()));

        for (int i = 0; i < px_count; ++i) {
            int px_id     = 4 * i;
            int volume_id = frame[px_id] + (frame[px_id + 1] << 8) + (frame[px_id + 2] << 16);
            if (0 <= volume_id && volume_id < (int) m_volumes.volumes.size())
                idxs.insert(volume_id);
        }
#endif // USE_PARALLEL
        if (camera != &main_camera)
            main_camera.apply_viewport();

        if (framebuffers_type == OpenGLManager::EFramebufferType::Arb) {
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
            if (render_depth != 0)
                glsafe(::glDeleteRenderbuffers(1, &render_depth));
            if (render_fbo != 0)
                glsafe(::glDeleteFramebuffers(1, &render_fbo));
        } else if (framebuffers_type == OpenGLManager::EFramebufferType::Ext) {
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
            if (render_depth != 0)
                glsafe(::glDeleteRenderbuffers(1, &render_depth));
            if (render_fbo != 0)
                glsafe(::glDeleteFramebuffers(1, &render_fbo));
        }

        if (render_tex != 0)
            glsafe(::glDeleteTextures(1, &render_tex));
    }

    m_hover_volume_idxs.assign(idxs.begin(), idxs.end());
    _update_volumes_hover_state();
}

void GLCanvas3D::_render_background()
{
    bool use_error_color = false;
    if (wxGetApp().is_editor()) {
        use_error_color = m_dynamic_background_enabled && (current_printer_technology() != ptSLA || !m_volumes.empty());

        if (!m_volumes.empty())
            use_error_color &= _is_any_volume_outside();
        else {
            // BBS: use current plater's bounding box
            // BoundingBoxf3 test_volume = (m_config != nullptr) ? print_volume(*m_config) : BoundingBoxf3();
            BoundingBoxf3        test_volume       = (const_cast<GLCanvas3D*>(this))->_get_current_partplate_print_volume();
            const BoundingBoxf3& path_bounding_box = m_gcode_viewer.get_paths_bounding_box();
            if (empty(path_bounding_box))
                use_error_color = false;
            else
                // BBS: use previous result
                use_error_color = (test_volume.radius() > 0.0) ? m_toolpath_outside : false;
            // use_error_color &= (test_volume.radius() > 0.0) ? !test_volume.contains(path_bounding_box) : false;
        }
    }

    // Fill the 3D viewport background.
    glsafe(::glDisable(GL_DEPTH_TEST));

    _init_fullscreen_mesh();

    ColorRGBA       background_color       = m_is_dark ? DEFAULT_BG_LIGHT_COLOR_DARK : DEFAULT_BG_LIGHT_COLOR;
    ColorRGBA       error_background_color = m_is_dark ? ERROR_BG_LIGHT_COLOR_DARK : ERROR_BG_LIGHT_COLOR;
    const ColorRGBA canvas_color           = use_error_color ? error_background_color : background_color;
    m_paint_background_signature = (m_is_dark ? 1u : 0u) | (use_error_color ? 2u : 0u);

    if (!m_background.is_initialized()) {
        m_background.reset();

        GLModel::Geometry init_data;
        init_data.format = {GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P2T2};
        init_data.reserve_vertices(4);
        init_data.reserve_indices(6);

        // vertices
        init_data.add_vertex(Vec2f(-1.0f, -1.0f), Vec2f(0.0f, 0.0f));
        init_data.add_vertex(Vec2f(1.0f, -1.0f), Vec2f(1.0f, 0.0f));
        init_data.add_vertex(Vec2f(1.0f, 1.0f), Vec2f(1.0f, 1.0f));
        init_data.add_vertex(Vec2f(-1.0f, 1.0f), Vec2f(0.0f, 1.0f));

        // indices
        init_data.add_triangle(0, 1, 2);
        init_data.add_triangle(2, 3, 0);

        m_background.init_from(std::move(init_data));
    }

    GLShaderProgram* shader = wxGetApp().get_shader("background");
    if (shader != nullptr) {
        shader->start_using();
        shader->set_uniform("top_color", canvas_color);
        shader->set_uniform("bottom_color", canvas_color);
        m_background.render();
        shader->stop_using();
    }

    glsafe(::glEnable(GL_DEPTH_TEST));
}

void GLCanvas3D::_render_bed(const Transform3d& view_matrix, const Transform3d& projection_matrix, bool bottom, bool show_axes)
{
    float scale_factor = 1.0;
#if ENABLE_RETINA_GL
    scale_factor = m_retina_helper->get_scale_factor();
#endif // ENABLE_RETINA_GL

    /*
    bool show_texture = ! bottom ||
            (m_gizmos.get_current_type() != GLGizmosManager::FdmSupports
          && m_gizmos.get_current_type() != GLGizmosManager::SlaSupports
          && m_gizmos.get_current_type() != GLGizmosManager::Hollow
          && m_gizmos.get_current_type() != GLGizmosManager::Seam
          && m_gizmos.get_current_type() != GLGizmosManager::MmuSegmentation);
    */
    // bool show_texture = true;
    // BBS set axes mode
    m_bed.set_axes_mode(m_main_toolbar.is_enabled());
    m_bed.render(*this, view_matrix, projection_matrix, bottom, scale_factor, show_axes);
}

void GLCanvas3D::_render_platelist(const Transform3d& view_matrix,
                                   const Transform3d& projection_matrix,
                                   bool               bottom,
                                   bool               only_current,
                                   bool               only_body,
                                   int                hover_id,
                                   bool               show_logo,
                                   bool               show_grid)
{
    wxGetApp().plater()->get_partplate_list().render(view_matrix, projection_matrix, bottom, only_current, only_body, hover_id, show_logo,
                                                     show_grid);
}

void GLCanvas3D::_render_plane() const
{
    ; // TODO render assemble plane
}

void GLCanvas3D::_render_sla_slices()
{
    if (!m_use_clipping_planes || current_printer_technology() != ptSLA)
        return;

    const SLAPrint*     print         = this->sla_print();
    const PrintObjects& print_objects = print->objects();
    if (print_objects.empty())
        // nothing to render, return
        return;

    double clip_min_z = -m_clipping_planes[0].get_data()[3];
    double clip_max_z = m_clipping_planes[1].get_data()[3];
    for (unsigned int i = 0; i < (unsigned int) print_objects.size(); ++i) {
        const SLAPrintObject* obj = print_objects[i];

        if (!obj->is_step_done(slaposSliceSupports))
            continue;

        SlaCap::ObjectIdToModelsMap::iterator it_caps_bottom = m_sla_caps[0].triangles.find(i);
        SlaCap::ObjectIdToModelsMap::iterator it_caps_top    = m_sla_caps[1].triangles.find(i);
        {
            if (it_caps_bottom == m_sla_caps[0].triangles.end())
                it_caps_bottom = m_sla_caps[0].triangles.emplace(i, SlaCap::Triangles()).first;
            if (!m_sla_caps[0].matches(clip_min_z)) {
                m_sla_caps[0].z = clip_min_z;
                it_caps_bottom->second.object.reset();
                it_caps_bottom->second.supports.reset();
            }
            if (it_caps_top == m_sla_caps[1].triangles.end())
                it_caps_top = m_sla_caps[1].triangles.emplace(i, SlaCap::Triangles()).first;
            if (!m_sla_caps[1].matches(clip_max_z)) {
                m_sla_caps[1].z = clip_max_z;
                it_caps_top->second.object.reset();
                it_caps_top->second.supports.reset();
            }
        }
        GLModel& bottom_obj_triangles = it_caps_bottom->second.object;
        GLModel& bottom_sup_triangles = it_caps_bottom->second.supports;
        GLModel& top_obj_triangles    = it_caps_top->second.object;
        GLModel& top_sup_triangles    = it_caps_top->second.supports;

        auto init_model = [](GLModel& model, const Pointf3s& triangles, const ColorRGBA& color) {
            GLModel::Geometry init_data;
            init_data.format = {GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3};
            init_data.reserve_vertices(triangles.size());
            init_data.reserve_indices(triangles.size() / 3);
            // init_data.color = color;

            unsigned int vertices_count = 0;
            for (const Vec3d& v : triangles) {
                init_data.add_vertex((Vec3f) v.cast<float>());
                ++vertices_count;
                if (vertices_count % 3 == 0) {
                    init_data.add_triangle(vertices_count - 3, vertices_count - 2, vertices_count - 1);
                }
            }

            if (!init_data.is_empty()) {
                model.init_from(std::move(init_data));
                model.set_color(color);
            }
        };

        if ((!bottom_obj_triangles.is_initialized() || !bottom_sup_triangles.is_initialized() || !top_obj_triangles.is_initialized() ||
             !top_sup_triangles.is_initialized()) &&
            !obj->get_slice_index().empty()) {
            double layer_height         = print->default_object_config().layer_height.value;
            double initial_layer_height = print->material_config().initial_layer_height.value;
            bool   left_handed          = obj->is_left_handed();

            coord_t key_zero = obj->get_slice_index().front().print_level();
            // Slice at the center of the slab starting at clip_min_z will be rendered for the lower plane.
            coord_t key_low = coord_t((clip_min_z - initial_layer_height + layer_height) / SCALING_FACTOR) + key_zero;
            // Slice at the center of the slab ending at clip_max_z will be rendered for the upper plane.
            coord_t key_high = coord_t((clip_max_z - initial_layer_height) / SCALING_FACTOR) + key_zero;

            const SliceRecord& slice_low  = obj->closest_slice_to_print_level(key_low, coord_t(SCALED_EPSILON));
            const SliceRecord& slice_high = obj->closest_slice_to_print_level(key_high, coord_t(SCALED_EPSILON));

            // Offset to avoid OpenGL Z fighting between the object's horizontal surfaces and the triangluated surfaces of the cuts.
            double plane_shift_z = 0.002;

            if (slice_low.is_valid()) {
                const ExPolygons& obj_bottom = slice_low.get_slice(soModel);
                const ExPolygons& sup_bottom = slice_low.get_slice(soSupport);
                // calculate model bottom cap
                // calculate model bottom cap
                if (!bottom_obj_triangles.is_initialized() && !obj_bottom.empty())
                    init_model(bottom_obj_triangles, triangulate_expolygons_3d(obj_bottom, clip_min_z - plane_shift_z, !left_handed),
                               {1.0f, 0.37f, 0.0f, 1.0f});
                // calculate support bottom cap
                if (!bottom_sup_triangles.is_initialized() && !sup_bottom.empty())
                    init_model(bottom_sup_triangles, triangulate_expolygons_3d(sup_bottom, clip_min_z - plane_shift_z, !left_handed),
                               {1.0f, 0.0f, 0.37f, 1.0f});
            }

            if (slice_high.is_valid()) {
                const ExPolygons& obj_top = slice_high.get_slice(soModel);
                const ExPolygons& sup_top = slice_high.get_slice(soSupport);
                // calculate model top cap
                // calculate model top cap
                if (!top_obj_triangles.is_initialized() && !obj_top.empty())
                    init_model(top_obj_triangles, triangulate_expolygons_3d(obj_top, clip_max_z + plane_shift_z, left_handed),
                               {1.0f, 0.37f, 0.0f, 1.0f});
                // calculate support top cap
                if (!top_sup_triangles.is_initialized() && !sup_top.empty())
                    init_model(top_sup_triangles, triangulate_expolygons_3d(sup_top, clip_max_z + plane_shift_z, left_handed),
                               {1.0f, 0.0f, 0.37f, 1.0f});
            }
        }

        GLShaderProgram* shader = wxGetApp().get_shader("flat");
        if (shader != nullptr) {
            shader->start_using();

            for (const SLAPrintObject::Instance& inst : obj->instances()) {
                const Camera&     camera            = wxGetApp().plater()->get_camera();
                const Transform3d view_model_matrix = camera.get_view_matrix() *
                                                      Geometry::assemble_transform(Vec3d(unscale<double>(inst.shift.x()),
                                                                                         unscale<double>(inst.shift.y()), 0.0),
                                                                                   inst.rotation * Vec3d::UnitZ(), Vec3d::Ones(),
                                                                                   obj->is_left_handed() ? Vec3d(-1.0f, 1.0f, 1.0f) :
                                                                                                           Vec3d::Ones());

                shader->set_uniform("view_model_matrix", view_model_matrix);
                shader->set_uniform("projection_matrix", camera.get_projection_matrix());
                bottom_obj_triangles.render();
                top_obj_triangles.render();
                bottom_sup_triangles.render();
                top_sup_triangles.render();
            }
            shader->stop_using();
        }
    }
}

// BBS: add outline drawing logic
void GLCanvas3D::_render_objects(GLVolumeCollection::ERenderType type, bool with_outline)
{
    // Title cards use the plain canvas background, matching BambuStudio.
    if (m_assembly_steps && m_assembly_steps->is_show_video_title_mode())
        return;

    if (m_volumes.empty())
        return;

    glsafe(::glEnable(GL_DEPTH_TEST));

    m_camera_clipping_plane = m_gizmos.get_clipping_plane();

    if (m_picking_enabled)
        // Update the layer editing selection to the first object selected, update the current object maximum Z.
        m_layers_editing.select_object(*m_model, this->is_layers_editing_enabled() ? m_selection.get_object_idx() : -1);

    if (const BuildVolume& build_volume = m_bed.build_volume(); build_volume.valid()) {
        switch (build_volume.type()) {
        case BuildVolume_Type::Belt:
        case BuildVolume_Type::Rectangle: {
            const BoundingBox3Base<Vec3d> bed_bb = build_volume.bounding_volume().inflated(BuildVolume::SceneEpsilon);
            m_volumes.set_print_volume({0, // Rectangle
                                        {float(bed_bb.min.x()), float(bed_bb.min.y()), float(bed_bb.max.x()), float(bed_bb.max.y())},
                                        {0.0f, float(build_volume.printable_height())}});
            break;
        }
        case BuildVolume_Type::Circle: {
            m_volumes.set_print_volume(
                {1, // Circle
                 {unscaled<float>(build_volume.circle().center.x()), unscaled<float>(build_volume.circle().center.y()),
                  unscaled<float>(build_volume.circle().radius + BuildVolume::SceneEpsilon), 0.0f},
                 {0.0f, float(build_volume.printable_height() + BuildVolume::SceneEpsilon)}});
            break;
        }
        default:
        case BuildVolume_Type::Convex:
        case BuildVolume_Type::Custom: {
            m_volumes.set_print_volume({static_cast<int>(type), {-FLT_MAX, -FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, FLT_MAX}});
        }
        }
        if (m_requires_check_outside_state) {
            m_volumes.check_outside_state(build_volume, nullptr);
            m_requires_check_outside_state = false;
        }
    }

    if (m_use_clipping_planes)
        m_volumes.set_z_range(-m_clipping_planes[0].get_data()[3], m_clipping_planes[1].get_data()[3]);
    else
        m_volumes.set_z_range(-FLT_MAX, FLT_MAX);

    GLGizmosManager& gm            = get_gizmos_manager();
    GLGizmoBase*     current_gizmo = gm.get_current();
    if (m_canvas_type == CanvasAssembleView) {
        m_volumes.set_clipping_plane(m_gizmos.get_assemble_view_clipping_plane().get_data());
    } else if (current_gizmo && !current_gizmo->apply_clipping_plane()) {
        m_volumes.set_clipping_plane(ClippingPlane::ClipsNothing().get_data());
    } else {
        m_volumes.set_clipping_plane(m_camera_clipping_plane.get_data());
    }
    if (m_canvas_type == CanvasAssembleView)
        m_volumes.set_show_sinking_contours(false);
    else
        m_volumes.set_show_sinking_contours(!m_gizmos.is_hiding_instances());

    GLShaderProgram*                shader                = wxGetApp().get_shader("gouraud");
    ECanvasType                     canvas_type           = this->m_canvas_type;
    const bool                      enable_surface_color_previews =
        surface_color_previews_enabled_for_canvas(canvas_type);
    const GUI::ERenderPipelineStage render_pipeline_stage = _get_current_render_stage();
    if ((GUI::ERenderPipelineStage::Silhouette == render_pipeline_stage) || shader != nullptr) {
        if (GUI::ERenderPipelineStage::Silhouette != render_pipeline_stage) {
            shader->start_using();
        }

        switch (type) {
        default:
        case GLVolumeCollection::ERenderType::Opaque: {
            GLGizmosManager& gm = get_gizmos_manager();
            const auto* painter = dynamic_cast<GLGizmoPainterBase*>(gm.get_current());
            // A pending LeavingGizmo snapshot can retain an Off painter in the
            // manager. Its GL resources are gone; the Scene owns drawing now.
            if (painter == nullptr || painter->get_state() != GLGizmoBase::On) {
                if (m_picking_enabled && m_layers_editing.is_enabled() && (m_layers_editing.last_object_id != -1) &&
                    (m_layers_editing.object_max_z() > 0.0f) && GUI::ERenderPipelineStage::Silhouette != render_pipeline_stage) {
                    int           object_id = m_layers_editing.last_object_id;
                    const Camera& camera    = wxGetApp().plater()->get_camera();
                    m_volumes.render(render_pipeline_stage, type, false, camera.get_view_matrix(), camera.get_projection_matrix(),
                                     [object_id](const GLVolume& volume) {
                                         // Which volume to paint without the layer height profile shader?
                                         return volume.is_active && (volume.is_modifier || volume.composite_id.object_id != object_id);
                                     }, true, enable_surface_color_previews);
                    m_layers_editing.render_volumes(*this, m_volumes);
                } else {
                    /*if (wxGetApp().plater()->is_wireframe_enabled()) {
                        if (wxGetApp().plater()->is_show_wireframe())
                            shader->set_uniform("show_wireframe", true);
                        else
                            shader->set_uniform("show_wireframe", false);
                    }*/
                    // BBS:add assemble view related logic
                    //  do not cull backfaces to show broken geometry, if any
                    const Camera& camera = wxGetApp().plater()->get_camera();
                    m_volumes.render(
                        render_pipeline_stage, type, m_picking_enabled, camera.get_view_matrix(), camera.get_projection_matrix(),
                        [this, canvas_type](const GLVolume& volume) {
                            if (canvas_type == ECanvasType::CanvasAssembleView) {
                                return !volume.is_modifier && !volume.is_wipe_tower;
                            } else {
                                return (m_render_sla_auxiliaries || volume.composite_id.volume_id >= 0);
                            }
                        },
                        with_outline, enable_surface_color_previews);
                }
            } else if (GUI::ERenderPipelineStage::Silhouette != render_pipeline_stage) {
                // In case a painting gizmo is open, it should render the painted triangles
                // before transparent objects are rendered. Otherwise they would not be
                // visible when inside modifier meshes etc.
                //                GLGizmosManager::EType type = gm.get_current_type();
                if (dynamic_cast<GLGizmoPainterBase*>(gm.get_current())) {
                    shader->stop_using();
                    gm.render_painter_gizmo();
                    shader->start_using();
                }
            }

            break;
        }
        case GLVolumeCollection::ERenderType::Transparent: {
            /*if (wxGetApp().plater()->is_wireframe_enabled()) {
                if (wxGetApp().plater()->is_show_wireframe())
                    shader->set_uniform("show_wireframe", true);
                else
                    shader->set_uniform("show_wireframe", false);
            }*/
            const Camera& camera = wxGetApp().plater()->get_camera();
            // BBS:add assemble view related logic
            m_volumes.render(
                render_pipeline_stage, type, false, camera.get_view_matrix(), camera.get_projection_matrix(),
                [this, canvas_type](const GLVolume& volume) {
                    if (canvas_type == ECanvasType::CanvasAssembleView) {
                        return !volume.is_modifier;
                    } else {
                        return true;
                    }
                },
                with_outline, enable_surface_color_previews);
            const auto* clipper = m_canvas_type == CanvasAssembleView && m_gizmos.m_assemble_view_data
                ? m_gizmos.m_assemble_view_data->model_objects_clipper() : nullptr;
            if (clipper && clipper->get_position() > 0 && GUI::ERenderPipelineStage::Silhouette != render_pipeline_stage) {
                const GLGizmosManager& gm = get_gizmos_manager();
                shader->stop_using();
                gm.render_painter_assemble_view();
                shader->start_using();
            }
            break;
        }
        }

        /*if (wxGetApp().plater()->is_wireframe_enabled()) {
            shader->set_uniform("show_wireframe", false);
        }*/

        if (GUI::ERenderPipelineStage::Silhouette != render_pipeline_stage) {
            shader->stop_using();
        }
    }

    m_camera_clipping_plane = ClippingPlane::ClipsNothing();
}

void GLCanvas3D::render_hollow_anime(float value)
{
    // yy
    IMSlider* cliper_slide = m_gcode_viewer.get_cliper_slider();

    float max_value = cliper_slide->GetMaxValue();
    float min_value = cliper_slide->GetMinValue();

    cliper_slide->SetHigherValue(value / 100.0f * max_value);

    // set_use_clipping_planes(true);
    // auto pl = get_clipping_planes();
    //
    //    // pl[0].set_offset(-cliper_slide->GetLowerValueD()/(i*1.0f));
    //     pl[1].set_offset(cliper_slide->GetHigherValueD()*(value/100.f));
    //    // set_clipping_plane(0, pl[0]);
    //     set_clipping_plane(1, pl[1]);
}

void GLCanvas3D::_render_cliper(int canvas_width, int canvas_height)
{
    if (should_hide_easy_mode_scene_side_controls()) {
        IMSlider* cliper_slide = m_gcode_viewer.get_cliper_slider();
        if (cliper_slide != nullptr) {
            cliper_slide->SetLowerValue(cliper_slide->GetMinValue());
            cliper_slide->SetHigherValue(cliper_slide->GetMaxValue());
            cliper_slide->set_as_dirty(false);
        }
        if (m_use_clipping_planes) {
            set_use_clipping_planes(false);
            auto pl = get_clipping_planes();
            pl[0] = ClippingPlane::ClipsNothing();
            pl[1] = ClippingPlane::ClipsNothing();
            set_clipping_plane(0, pl[0]);
            set_clipping_plane(1, pl[1]);
        }
        return;
    }

    if (is_layers_editing_enabled())
        return;

    const auto* displayed_gizmo = m_gizmos.get_current();
    const GLGizmosManager::EType gizmo_type = displayed_gizmo && displayed_gizmo->get_state() == GLGizmoBase::On ?
        m_gizmos.get_current_type() : GLGizmosManager::Undefined;
    if ((gizmo_type == GLGizmosManager::FdmSupports) || (gizmo_type == GLGizmosManager::Seam) ||
        (gizmo_type == GLGizmosManager::MmuSegmentation) || (gizmo_type == GLGizmosManager::FuzzySkin))
        return;

    IMSlider* cliper_slide = m_gcode_viewer.get_cliper_slider();
    double    zmin = 1, zmax = 0;
    m_volumes.getVolumeZrange(zmin, zmax);
    if (zmax > zmin) {
        cliper_slide->SetSliderAlternateValues({zmin, zmax});
        cliper_slide->on_change_color_mode(m_is_dark);
        cliper_slide->render(canvas_width, canvas_height);
        if (cliper_slide->is_need_post_tick_event()) {
            //         auto evt = new wxCommandEvent(EVT_CUSTOMEVT_TICKSCHANGED, m_canvas->GetId());
            //         evt->SetInt((int) layers_slider->get_post_tick_event_type());
            //         wxPostEvent(m_canvas, *evt);
            //         layers_slider->reset_post_tick_event();
        }

        if (cliper_slide->is_dirty()) {
            // canvas->toggle_model_objects_visibility(false);
            // canvas->toggle_model_objects_visibility(true, mo, active_inst);
            // canvas->toggle_sla_auxiliaries_visibility(false, mo, active_inst);

            set_use_clipping_planes(true);
            auto pl = get_clipping_planes();
            pl[0].set_offset(-cliper_slide->GetLowerValueD());
            pl[1].set_offset(cliper_slide->GetHigherValueD());
            set_clipping_plane(0, pl[0]);
            set_clipping_plane(1, pl[1]);
        }
    } else {
        // set_use_clipping_planes(false);
        // reset_clipping_planes_cache();
    }
}

void GLCanvas3D::_render_slice_control() const
{
    const Size canvas = get_canvas_size();
    const float scale = get_scale();
    // At fractional DPI the GL viewport can end a few pixels before the sidebar card.
    const float right_edge = m_sidebar_underlay_width > 0
        ? std::round(wxGetApp().plater()->get_prepare_toolbar_edges(*m_canvas).second * canvas.get_scale_factor())
        : float(canvas.get_width());
    const ImVec2 action_anchor(right_edge - _right_leaning_widget_margin(), float(canvas.get_height()));

    DispConfig::ButtonConfig bigcfg;
    bigcfg.border = 0;
    bigcfg.bg     = DispConfig::e_ct_btnBg;
    bigcfg.fg     = DispConfig::e_ct_btnBgSel;
    bigcfg.size   = ImVec2(120.0f * scale, 32.0f * scale);

    auto smallcfg = bigcfg;
    smallcfg.fg   = DispConfig::e_ct_btnBgSelWhite;
    smallcfg.size = ImVec2(bigcfg.size.y, bigcfg.size.y);
    const ImVec2 combined_size(bigcfg.size.x + smallcfg.size.x, bigcfg.size.y);
    auto config   = DispConfig();

    const float action_gap = 8.0f * scale;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, action_gap));
    ImGuiWrapper& imgui = *wxGetApp().imgui();
    imgui.push_bold_font();

    DispConfig::WindowConfig wcfg;
    const float padding = std::round(10.0f * scale);
    wcfg.padding = ImVec2(padding, padding);
    const float action_window_height = 2.0f * (wcfg.padding.y + bigcfg.size.y) + action_gap;
    // Measure the right and bottom margins from the visible buttons, excluding window padding.
    const ImVec2 action_inset = ImVec2(std::round(18.0f * scale), std::round(16.0f * scale)) - wcfg.padding;
    ImGui::SetNextWindowSize(ImVec2(combined_size.x + 2.0f * wcfg.padding.x, action_window_height));
    ImGui::SetNextWindowPos(action_anchor - action_inset, ImGuiCond_Always, ImVec2(1, 1));
    auto ink = [&](bool enabled) {
        if (!enabled)
            return m_is_dark ? IM_COL32(124, 135, 148, 255) : IM_COL32(145, 153, 166, 255);
        return IM_COL32_WHITE;
    };
    auto draw_action_label = [&](ImVec2 pos, const char* label, bool enabled) {
        const float inset = 6.0f * scale;
        const ImVec2 text_size = ImGui::CalcTextSize(label);
        const ImVec2 text_pos = pos + ImVec2(std::max(inset, (bigcfg.size.x - text_size.x) * 0.5f),
                                             (bigcfg.size.y - text_size.y) * 0.5f);
        const ImVec2 text_limit = pos + bigcfg.size - ImVec2(inset, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, ink(enabled));
        ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), text_pos, text_limit, text_limit.x, text_limit.x,
                                  label, nullptr, &text_size);
        ImGui::PopStyleColor();
    };
    const auto capsule_path = [](ImDrawList* draw, ImVec2 lo, ImVec2 hi, float radius, ImDrawFlags corners) {
        // Use a finer arc than PathRect for these high-contrast edges.
        constexpr int segments_per_corner = 16;
        constexpr float quarter_turn = 0.5f * IM_PI;
        radius = std::clamp(radius, 0.0f, std::max(0.0f, 0.5f * std::min(hi.x - lo.x, hi.y - lo.y) - 1.0f));
        const float tl = corners & ImDrawFlags_RoundCornersTopLeft     ? radius : 0.0f;
        const float tr = corners & ImDrawFlags_RoundCornersTopRight    ? radius : 0.0f;
        const float br = corners & ImDrawFlags_RoundCornersBottomRight ? radius : 0.0f;
        const float bl = corners & ImDrawFlags_RoundCornersBottomLeft  ? radius : 0.0f;
        draw->PathArcTo(ImVec2(lo.x + tl, lo.y + tl), tl, -2.0f * quarter_turn, -quarter_turn, segments_per_corner);
        draw->PathArcTo(ImVec2(hi.x - tr, lo.y + tr), tr, -quarter_turn, 0.0f, segments_per_corner);
        draw->PathArcTo(ImVec2(hi.x - br, hi.y - br), br, 0.0f, quarter_turn, segments_per_corner);
        draw->PathArcTo(ImVec2(lo.x + bl, hi.y - bl), bl, quarter_turn, 2.0f * quarter_turn, segments_per_corner);
    };
    const auto fill_capsule = [&](ImDrawList* draw, ImVec2 lo, ImVec2 hi, ImU32 color, float radius,
                                  ImDrawFlags corners = ImDrawFlags_RoundCornersAll) {
        capsule_path(draw, lo, hi, radius, corners);
        const ImDrawListFlags flags = draw->Flags;
        const float fringe = draw->_FringeScale;
        draw->Flags |= ImDrawListFlags_AntiAliasedFill;
        draw->_FringeScale = 1.0f;
        draw->PathFillConvex(color);
        draw->_FringeScale = fringe;
        draw->Flags = flags;
    };
    auto action_feedback = [&](ImDrawList* draw, ImVec2 lo, ImVec2 size, bool enabled,
                                    bool hovered, bool pressed, ImDrawFlags corners) {
        if (!enabled || (!hovered && !pressed))
            return;
        ImVec2 hi = lo + size;
        lo.y += scale;
        hi.y -= scale;
        if (corners != ImDrawFlags_RoundCornersRight)
            lo.x += scale;
        if (corners != ImDrawFlags_RoundCornersLeft)
            hi.x -= scale;
        constexpr int alpha_6_percent = 15;
        constexpr int alpha_14_percent = 36;
        constexpr int alpha_20_percent = 51;
        const int pressed_alpha = m_is_dark ? alpha_14_percent : alpha_6_percent;
        const int hover_alpha = m_is_dark ? alpha_14_percent : alpha_20_percent;
        const ImU32 color = pressed ? IM_COL32(0, 0, 0, pressed_alpha) : IM_COL32(255, 255, 255, hover_alpha);
        fill_capsule(draw, lo, hi, color, (hi.y - lo.y) * 0.5f, corners);
    };
    auto capsule = [&](ImVec2 pos, ImVec2 size, bool enabled) {
        ImDrawList* draw = ImGui::GetWindowDrawList();
        // Anchor the face and its outline to the same physical pixels at fractional DPI.
        const ImVec2 lo(std::round(pos.x), std::round(pos.y));
        const ImVec2 hi = lo + ImVec2(std::round(size.x), std::round(size.y));
        const float radius = (hi.y - lo.y) * 0.5f;
        if (!enabled) {
            if (m_is_dark) {
                // Approximate the 4 DIP blur of the 25% #768EAB shadow outside the opaque face.
                constexpr int shadow_alpha[] = {12, 10, 6, 4};
                for (int i = 3; i >= 0; --i) {
                    const float spread = (i + 1) * scale;
                    const ImVec2 offset(spread, spread);
                    fill_capsule(draw, lo - offset, hi + offset, IM_COL32(118, 142, 171, shadow_alpha[i]), radius + spread);
                }
                fill_capsule(draw, lo, hi, IM_COL32(66, 76, 89, 255), radius);
                return;
            }
            // Paint the rim first so the white face cannot show outside it.
            const float edge = std::max(1.0f, std::round(scale));
            const ImVec2 inset(edge, edge);
            fill_capsule(draw, lo, hi, IM_COL32(214, 219, 229, 255), radius);
            fill_capsule(draw, lo + inset, hi - inset, IM_COL32_WHITE, radius - edge);
            return;
        }
        if (m_is_dark) {
            // Keep the action shadow below the capsule and fade it outwards.
            constexpr int shadow_alpha[] = {7, 5, 3, 2, 1};
            for (int i = 4; i >= 0; --i) {
                const ImVec2 shadow_min = lo + ImVec2((4.0f - 0.5f * i) * scale, 4.0f * scale);
                const ImVec2 shadow_max = hi + ImVec2((-4.0f + 0.5f * i) * scale, (2.0f + i) * scale);
                fill_capsule(draw, shadow_min, shadow_max,
                             IM_COL32(0, 0, 0, shadow_alpha[i] * 2), radius);
            }
        } else {
            // A low-opacity contact shadow stays below the button.
            constexpr int shadow_alpha[] = {8, 5, 2};
            for (int i = 2; i >= 0; --i) {
                const float lateral_spread = 0.5f * i * scale;
                const ImVec2 shadow_min = lo + ImVec2(-lateral_spread, scale);
                const ImVec2 shadow_max = hi + ImVec2(lateral_spread, (2.0f + i) * scale);
                fill_capsule(draw, shadow_min, shadow_max, IM_COL32(31, 202, 99, shadow_alpha[i]), radius + lateral_spread);
            }
        }
        constexpr ImU32 brand_green = IM_COL32(31, 202, 99, 255);
        fill_capsule(draw, lo, hi, brand_green, radius);
    };
    auto action_item = [&](const char* id, ImVec2 size, bool enabled) {
        ImGui::PushItemFlag(ImGuiItemFlags_Disabled, !enabled);
        const bool clicked = ImGui::InvisibleButton(id, size, enabled ? ImGuiButtonFlags_None : ImGuiButtonFlags_Disabled);
        ImGui::PopItemFlag();
        return enabled && clicked;
    };
    auto draw_action_body = [&](ImVec2 pos, bool enabled, bool hovered, bool pressed) {
        capsule(pos, combined_size, enabled);
        action_feedback(ImGui::GetWindowDrawList(), pos, bigcfg.size, enabled, hovered, pressed, ImDrawFlags_RoundCornersLeft);
    };
    auto draw_action_chevron = [&](ImDrawList* draw, ImVec2 pos, ImVec2 size, ImU32 color) {
        const ImVec2 center = pos + size * 0.5f;
        const ImVec2 path[] = {center + ImVec2(-5, 2.5f) * scale, center + ImVec2(0, -3.5f) * scale,
                               center + ImVec2(5, 2.5f) * scale};
        draw->AddPolyline(path, 3, color, 0, (m_is_dark ? 2.0f : 1.25f) * scale);
    };
    const auto draw_action_arrow = [&](ImVec2 pos, ImVec2 size, bool main_enabled, bool menu_enabled) {
        auto* draw = ImGui::GetWindowDrawList();
        const bool hovered = menu_enabled && ImGui::IsItemHovered();
        const bool pressed = menu_enabled && ImGui::IsItemActive();
        const bool highlighted = hovered || pressed;
        if (!main_enabled && highlighted) {
            const ImVec2 clip_min = draw->GetClipRectMin();
            draw->PushClipRect(ImVec2(pos.x, clip_min.y), draw->GetClipRectMax(), true);
            capsule(pos - ImVec2(bigcfg.size.x, 0), combined_size, true);
            draw->PopClipRect();
        }
        action_feedback(draw, pos, size, menu_enabled, main_enabled && hovered, pressed,
                        ImDrawFlags_RoundCornersRight);
        if (!main_enabled && !highlighted) {
            const ImU32 top = m_is_dark ? IM_COL32(255, 255, 255, 56) : IM_COL32(225, 227, 234, 255);
            const ImU32 bottom = m_is_dark ? top : IM_COL32(212, 215, 225, 255);
            draw->AddRectFilledMultiColor(pos, pos + ImVec2(scale, size.y), top, top, bottom, bottom);
            draw_action_chevron(draw, pos, size, m_is_dark ? IM_COL32(84, 94, 106, 255) : IM_COL32(212, 215, 225, 255));
        } else {
            draw->AddRectFilled(pos, pos + ImVec2(scale, size.y), IM_COL32(225, 228, 233, 255));
            draw_action_chevron(draw, pos, size, IM_COL32_WHITE);
        }
    };
    struct SliceOption {
        std::string label;
        bool enabled;
    };
    struct PrintOption {
        MainFrame::PrintSelectType action;
        std::string label;
        bool enabled = false;
    };
    constexpr const char* slice_menu_id = "^##id0";
    constexpr const char* print_menu_id = "^##id1";
    constexpr const char* fluidd_menu_id = "##fluidd_actions";
    const auto action_popup = [&](const char* id, ImVec2 drop, const auto& options, int current, bool allow_unavailable) {
        if (!ImGui::IsPopupOpen(id))
            return -1;

        const ImGuiWrapper::ComboListStyle style(scale, m_is_dark);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        // Place the lower edge in the gap so the print popup fully covers the slice button's corners.
        const ImVec2 anchor = drop + ImVec2(smallcfg.size.x, -0.5f * action_gap);
        ImGui::SetNextWindowPos(anchor, ImGuiCond_Always, ImVec2(1, 1));
        ImGui::SetNextWindowSizeConstraints(ImVec2(combined_size.x, 0),
            ImVec2(std::max(combined_size.x, anchor.x - action_gap), std::max(0.0f, anchor.y - action_gap)));

        int choice = -1;
        if (ImGuiWrapper::begin_combo_list_popup(id)) {
            if (ImGui::IsWindowAppearing())
                imgui.set_requires_extra_frame();
            for (int i = 0; i < int(options.size()); ++i) {
                const auto& option = options[i];
                // Unavailable print actions can still be chosen as the default without executing them.
                const bool muted = !option.enabled && allow_unavailable;
                const bool disabled = !option.enabled && !allow_unavailable;
                if (muted)
                    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.5f);
                const auto flags = disabled ? ImGuiSelectableFlags_Disabled : ImGuiSelectableFlags_None;
                if (ImGui::Selectable(option.label.c_str(), i == current, flags))
                    choice = i;
                if (muted)
                    ImGui::PopStyleVar();
                if (i == current && !disabled)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar();
        return choice;
    };
    const auto select_print_option = [](const PrintOption& option) {
        auto* mainframe = wxGetApp().mainframe;
        mainframe->m_print_select = option.action;
        if (option.enabled)
            mainframe->print_plate(option.action);
    };
    auto update_print_options = [](std::vector<PrintOption>& options) {
        for (auto& option : options)
            option.enabled = wxGetApp().mainframe->get_enable_print_status(option.action, false);
    };
    config.processWindows(
        "Slice",
        [&]() {
            static int s_sst = MainFrame::eSlicePlate;
            auto* frame = wxGetApp().mainframe;
            const bool plate_nozzle_error = frame->has_filament_nozzle_error(MainFrame::eSlicePlate);
            const bool all_nozzle_error = frame->has_filament_nozzle_error(MainFrame::eSliceAll);
            const bool enslice = frame->m_slice_enable && !plate_nozzle_error;
            const bool permits_slice_all = !wxGetApp().mainframe->plater()->only_gcode_mode();
            const bool slice_all_enabled = permits_slice_all && frame->can_reslice() && !all_nozzle_error;
            const std::array<SliceOption, 2> slice_options{{
                {_u8L("Slice plate"), enslice},
                {_u8L("Slice all"), slice_all_enabled}
            }};
            const bool main_enabled = slice_options[s_sst].enabled;
            const bool slice_dropdown_enabled = enslice || slice_all_enabled;
            if (main_enabled) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
            }
            auto   slicePlateItem = ImGui::GetCursorScreenPos(); // ImGui::GetCursorPos();
            ImVec2 main_pos       = ImGui::GetCursorScreenPos();
            ImVec2 main_size      = bigcfg.size;
            static bool main_click_pending = false;
            static bool suppress_mapping_popup_until_leave = false;
            static bool suppress_mapping_popup_after_dialog = false;
            static bool mapping_dialog_in_progress = false;
            static ImVec2 mapping_popup_suppression_mouse_pos(0.0f, 0.0f);
            const ImVec2 main_mouse_pos = ImGui::GetIO().MousePos;
            const bool print_menu_open = ImGui::IsPopupOpen(print_menu_id) || ImGui::IsPopupOpen(fluidd_menu_id);
            if (print_menu_open)
                main_click_pending = false;
            const bool main_pointer_inside = main_enabled && !print_menu_open &&
                main_mouse_pos.x >= main_pos.x && main_mouse_pos.x < main_pos.x + main_size.x &&
                main_mouse_pos.y >= main_pos.y && main_mouse_pos.y < main_pos.y + main_size.y;
            action_item("slice_main_custom", main_size, main_enabled);
            bool   main_hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup) && main_enabled && !print_menu_open;
            const bool main_mouse_pressed = main_pointer_inside && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
            if (main_mouse_pressed) {
                main_click_pending = true;
                suppress_mapping_popup_until_leave = true;
                imgui.set_requires_extra_frame();
            }

            const bool main_mouse_released = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
            const bool main_clicked = main_click_pending && main_mouse_released && main_pointer_inside;
            if (main_mouse_released ||
                (main_click_pending && !ImGui::IsMouseDown(ImGuiMouseButton_Left) && !main_mouse_pressed))
                main_click_pending = false;
            const float suppression_mouse_move_x =
                std::abs(main_mouse_pos.x - mapping_popup_suppression_mouse_pos.x);
            const float suppression_mouse_move_y =
                std::abs(main_mouse_pos.y - mapping_popup_suppression_mouse_pos.y);
            if (!mapping_dialog_in_progress && suppress_mapping_popup_after_dialog && !main_pointer_inside &&
                (suppression_mouse_move_x > 1.0f || suppression_mouse_move_y > 1.0f)) {
                suppress_mapping_popup_after_dialog = false;
                suppress_mapping_popup_until_leave = false;
            } else if (!mapping_dialog_in_progress && !suppress_mapping_popup_after_dialog &&
                       !main_pointer_inside && !main_click_pending) {
                suppress_mapping_popup_until_leave = false;
            }

            bool   main_active  = (ImGui::IsItemActive() ||
                                   (main_click_pending && ImGui::IsMouseDown(ImGuiMouseButton_Left))) &&
                                  main_enabled;
            draw_action_body(main_pos, main_enabled, main_hovered, main_active);
            draw_action_label(main_pos, slice_options[s_sst].label.c_str(), main_enabled);
            ImVec2 slicePlateSize = ImGui::GetItemRectSize();
#ifdef __APPLE__
            slicePlateItem       = ImVec2(slicePlateItem.x / scale, slicePlateItem.y / scale);
            slicePlateSize       = ImVec2(slicePlateSize.x / scale, slicePlateSize.y / scale);
            wxRect slicePlateRec = wxRect(slicePlateItem.x, slicePlateItem.y + 37, slicePlateSize.x, slicePlateSize.y);
#else
            wxRect slicePlateRec = wxRect(slicePlateItem.x, slicePlateItem.y + 37 * scale, slicePlateSize.x, slicePlateSize.y);
#endif
            /*   UITour::Instance().AddStep(4, slicePlateRec, _L("Click 【Slice plate】 to generate the G-code file for printing"), "",
                                          "userGuide_step5", "", wxUP);*/
            m_SlicerBtnRec = slicePlateRec;

            if (main_enabled) {
                ImGui::PopStyleColor();
            }

            ImGui::SameLine();

            ImVec2 drop_pos  = ImGui::GetCursorScreenPos();
            ImVec2 drop_size = smallcfg.size;
            const bool slice_menu_clicked = action_item("slice_drop_custom", drop_size, slice_dropdown_enabled);
            draw_action_arrow(drop_pos, drop_size, main_enabled, slice_dropdown_enabled);
            if (slice_menu_clicked)
                ImGui::OpenPopup(slice_menu_id);
            // The mapping mode is derived from the selected nozzle variants; no hover selector is needed.
            const bool mapping_mode_trigger_hovered = false;
            const bool slice_options_popup_open = ImGui::IsPopupOpen(slice_menu_id);
            if (should_show_filament_nozzle_mapping_ui()) {
                constexpr const char* mapping_mode_popup_id = "filament_mapping_mode_popup";
                static ImVec2 mapping_mode_popup_pos(0.0f, 0.0f);
                static ImVec2 mapping_mode_popup_size(0.0f, 0.0f);
                static bool mapping_mode_popup_rect_valid = false;
                const auto is_point_in_rect = [](const ImVec2& point, const ImVec2& position, const ImVec2& size) {
                    return point.x >= position.x && point.x < position.x + size.x &&
                           point.y >= position.y && point.y < position.y + size.y;
                };
                const ImVec2 mouse_pos = ImGui::GetIO().MousePos;
                const bool mapping_mode_popup_open = ImGui::IsPopupOpen(mapping_mode_popup_id);
                if (suppress_mapping_popup_until_leave || slice_options_popup_open)
                    mapping_mode_popup_rect_valid = false;

                const bool mapping_mode_popup_rect_hovered =
                    mapping_mode_popup_rect_valid && is_point_in_rect(mouse_pos, mapping_mode_popup_pos, mapping_mode_popup_size);
                if (!mapping_mode_trigger_hovered && !mapping_mode_popup_open && !mapping_mode_popup_rect_hovered)
                    mapping_mode_popup_rect_valid = false;

                if ((mapping_mode_trigger_hovered || mapping_mode_popup_rect_hovered) && !slice_options_popup_open && !mapping_mode_popup_open) {
                    ImGui::OpenPopup(mapping_mode_popup_id);
                    imgui.set_requires_extra_frame();
                }

                struct FilamentMappingModeOption {
                    FilamentMapMode mode;
                    std::string     title;
                    std::string     description;
                    bool            visible;
                };
                const FilamentMappingModeOption mapping_mode_options[] = {
                    {fmmAutoForSaving,
                     _u8L("Filament-Saving Mode"),
                     _u8L("Automatically assign project filaments to the available nozzles to reduce material waste."),
                     true},
                    // Keep the mode definition ready for its device-data implementation, but do not show it yet.
                    {fmmAutoForMatch,
                     _u8L("Convenience Mode"),
                     _u8L("Automatically assign project filaments according to the connected printer's filament status."),
                     false},
                    {fmmManual,
                     _u8L("Custom Mode"),
                     _u8L("Manually assign each project filament to an available nozzle."),
                     true},
                };

                const auto* mode_option = wxGetApp().preset_bundle->project_config
                                              .option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", false);
                FilamentMapMode selected_mode = mode_option != nullptr ? mode_option->value : fmmAutoForSaving;
                const bool bold_font_was_pushed = imgui.pop_bold_font();
                const float popup_right = main_pos.x + main_size.x + smallcfg.size.x;
                const float popup_edge_margin = 10.0f * scale;
                const float popup_preferred_width = 440.0f * scale;
                const float popup_width = std::min(popup_preferred_width, std::max(1.0f, popup_right - popup_edge_margin));
                const float popup_padding = 12.0f * scale;
                const float option_padding_y = 8.0f * scale;
                const float option_gap = 8.0f * scale;
                const float title_to_description_gap = 3.0f * scale;
                const float radio_control_size = 24.0f * scale;
                const float radio_diameter = 14.0f * scale;
                const float radio_to_text_gap = 3.0f * scale;
                const float option_min_height = 58.0f * scale;
                const float popup_to_button_gap = 4.0f * scale;
                const float option_width = popup_width - 2.0f * popup_padding;
                const float text_x_offset = radio_control_size + radio_to_text_gap;
                const float text_width = option_width - text_x_offset;
                const float title_height = ImGui::GetTextLineHeight();
                const auto option_height = [&](const FilamentMappingModeOption& option) {
                    const float description_height = ImGui::CalcTextSize(option.description.c_str(), nullptr, false, text_width).y;
                    return std::max(option_min_height, option_padding_y * 2.0f + title_height + title_to_description_gap + description_height);
                };

                const FilamentMappingModeOption* first_visible_mode = nullptr;
                bool selected_mode_visible = false;
                size_t visible_mode_count = 0;
                for (const FilamentMappingModeOption& option : mapping_mode_options) {
                    if (!option.visible)
                        continue;
                    if (first_visible_mode == nullptr)
                        first_visible_mode = &option;
                    if (option.mode == selected_mode)
                        selected_mode_visible = true;
                    ++visible_mode_count;
                }
                if (!selected_mode_visible && first_visible_mode != nullptr) {
                    selected_mode = first_visible_mode->mode;
                    set_filament_nozzle_mapping_mode(selected_mode);
                }

                float popup_height = popup_padding * 2.0f;
                size_t visible_mode_index = 0;
                for (const FilamentMappingModeOption& option : mapping_mode_options) {
                    if (!option.visible)
                        continue;

                    popup_height += option_height(option);
                    if (++visible_mode_index < visible_mode_count)
                        popup_height += option_gap;
                }

                const ImVec2 popup_size(popup_width, popup_height);
                const ImVec2 popup_pos(popup_right - popup_size.x, main_pos.y - popup_size.y - popup_to_button_gap);
                if (mapping_mode_trigger_hovered || mapping_mode_popup_open || mapping_mode_popup_rect_hovered) {
                    mapping_mode_popup_pos = popup_pos;
                    mapping_mode_popup_size = ImVec2(popup_size.x, popup_size.y + popup_to_button_gap);
                    mapping_mode_popup_rect_valid = true;
                }
                const bool mapping_mode_popup_rect_hovered_now =
                    mapping_mode_popup_rect_valid && is_point_in_rect(mouse_pos, mapping_mode_popup_pos, mapping_mode_popup_size);
                const ImVec4 popup_bg = wxGetApp().dark_mode() ? ImVec4(0x53 / 255.f, 0x58 / 255.f, 0x5F / 255.f, 1.0f) :
                                                                 ImVec4(0x4E / 255.f, 0x59 / 255.f, 0x69 / 255.f, 1.0f);
                const ImVec4 item_active = config.getColor(bigcfg.fg);
                const ImVec4 title_text = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
                ImVec4 detail_text = title_text;
                detail_text.w = 0.88f;
                const ImVec4 option_hover = ImVec4(1.0f, 1.0f, 1.0f, 0.10f);
                const ImVec4 radio_border = ImVec4(1.0f, 1.0f, 1.0f, 0.65f);

                ImGui::PushStyleColor(ImGuiCol_PopupBg, popup_bg);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 4.0f * scale);
                ImGui::SetNextWindowSize(popup_size);
                ImGui::SetNextWindowPos(popup_pos, ImGuiCond_Always);

                if (ImGui::BeginPopup(mapping_mode_popup_id)) {
                    const bool popup_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup);
                    const bool keep_mapping_mode_popup_open =
                        mapping_mode_trigger_hovered || popup_hovered || mapping_mode_popup_rect_hovered_now;
                    if (keep_mapping_mode_popup_open)
                        imgui.set_requires_extra_frame();

                    if (main_mouse_pressed || slice_options_popup_open) {
                        ImGui::CloseCurrentPopup();
                    } else {
                        ImDrawList* popup_draw_list = ImGui::GetWindowDrawList();
                        const ImVec2 popup_origin = ImGui::GetWindowPos();
                        float option_y = popup_origin.y + popup_padding;
                        size_t option_index = 0;

                        for (const FilamentMappingModeOption& option : mapping_mode_options) {
                            if (!option.visible)
                                continue;

                            const float current_option_height = option_height(option);
                            const ImVec2 option_pos(popup_origin.x + popup_padding, option_y);
                            const ImVec2 option_size(option_width, current_option_height);
                            ImGui::SetCursorScreenPos(option_pos);
                            ImGui::PushID(static_cast<int>(option.mode));
                            ImGui::InvisibleButton("filament_mapping_mode", option_size);
                            const bool option_hovered = ImGui::IsItemHovered();
                            if (ImGui::IsItemClicked()) {
                                set_filament_nozzle_mapping_mode(option.mode);
                                selected_mode = option.mode;
                            }
                            ImGui::PopID();

                            const bool option_selected = option.mode == selected_mode;
                            if (option_hovered) {
                                popup_draw_list->AddRectFilled(option_pos, ImVec2(option_pos.x + option_size.x, option_pos.y + option_size.y),
                                                               ImGui::GetColorU32(option_hover), 4.0f * scale);
                            }

                            const ImVec2 radio_center(option_pos.x + radio_control_size * 0.5f,
                                                      option_pos.y + option_padding_y + title_height * 0.5f);
                            const ImVec4 current_radio_border = option_selected ? item_active : radio_border;
                            popup_draw_list->AddCircle(radio_center, radio_diameter * 0.5f,
                                                       ImGui::GetColorU32(current_radio_border), 16, 2.0f * scale);
                            if (option_selected)
                                popup_draw_list->AddCircleFilled(radio_center, radio_diameter * 0.5f - 4.0f * scale, ImGui::GetColorU32(item_active), 16);

                            const ImVec2 text_pos(option_pos.x + text_x_offset, option_pos.y + option_padding_y);
                            ImGui::SetCursorScreenPos(text_pos);
                            ImGui::PushStyleColor(ImGuiCol_Text, option_selected ? item_active : title_text);
                            const bool title_bold_font_pushed = imgui.push_bold_font();
                            ImGui::TextUnformatted(option.title.c_str());
                            if (title_bold_font_pushed)
                                imgui.pop_bold_font();
                            ImGui::PopStyleColor();

                            ImGui::SetCursorScreenPos(ImVec2(text_pos.x, text_pos.y + title_height + title_to_description_gap));
                            ImGui::PushStyleColor(ImGuiCol_Text, detail_text);
                            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + text_width);
                            ImGui::TextUnformatted(option.description.c_str());
                            ImGui::PopTextWrapPos();
                            ImGui::PopStyleColor();

                            option_y += current_option_height;
                            if (++option_index < visible_mode_count)
                                option_y += option_gap;
                        }

                        if (!keep_mapping_mode_popup_open) {
                            mapping_mode_popup_rect_valid = false;
                            ImGui::CloseCurrentPopup();
                        }
                    }
                    ImGui::EndPopup();
                }

                ImGui::PopStyleVar(3);
                ImGui::PopStyleColor();
                if (bold_font_was_pushed)
                    imgui.push_bold_font();
            }
            if (main_clicked) {
                const MainFrame::SliceSelectType slice_type = static_cast<MainFrame::SliceSelectType>(s_sst);
                mapping_dialog_in_progress = true;
                imgui.set_requires_extra_frame();
                wxGetApp().CallAfter([slice_type]() {
                    if (wxGetApp().mainframe)
                        wxGetApp().mainframe->slice_plate(slice_type);
                    mapping_dialog_in_progress = false;
                    suppress_mapping_popup_until_leave = true;
                    suppress_mapping_popup_after_dialog = true;
                    mapping_popup_suppression_mouse_pos = ImGui::GetIO().MousePos;
                });
            }

            const int slice_choice = action_popup(slice_menu_id, drop_pos, slice_options, s_sst, false);
            if (slice_choice >= 0) {
                s_sst = slice_choice;
                if (wxGetApp().mainframe)
                    wxGetApp().mainframe->slice_plate(static_cast<MainFrame::SliceSelectType>(s_sst));
            }

            ImGui::SetCursorScreenPos(ImVec2(main_pos.x, main_pos.y + main_size.y + action_gap));
            // Keep the print label and its menu at the same size across enabled and disabled states.
            const float previous_font_scale = ImGui::GetCurrentWindow()->FontWindowScale;
            ImGui::SetWindowFontScale(previous_font_scale * (14.0f * scale / ImGui::GetFontSize()));
            const DM::Device& current_device = DM::DataCenter::Ins().get_current_device_data();
            if (current_device.deviceType == 1001) // fluidd 设备
            {
                static int s_fst = 0;
                std::vector<PrintOption> fluidd_options{
                    {MainFrame::eSendToFluiddPrinter, _u8L("Send print")},
                    {MainFrame::eExportSlicedFile, _u8L("Export G-code")},
                    {MainFrame::eUploadGcode, _u8L("Upload to CrealityCloud")}
                };
                update_print_options(fluidd_options);
                const auto& selected_option = fluidd_options[s_fst];
                const bool enprint = selected_option.enabled;
                if (enprint) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
                }
                auto sendGCodeItem          = ImGui::GetCursorScreenPos();
                const bool send_clicked = action_item("fluidd_send", bigcfg.size, enprint);
                draw_action_body(sendGCodeItem, enprint, ImGui::IsItemHovered(), ImGui::IsItemActive());
                draw_action_label(sendGCodeItem, selected_option.label.c_str(), enprint);
                if (send_clicked)
                    wxGetApp().mainframe->print_plate(selected_option.action);

                ImVec2 sendGCodeSize = ImGui::GetItemRectSize();
#ifdef __APPLE__
                sendGCodeItem       = ImVec2(sendGCodeItem.x / scale, sendGCodeItem.y / scale);
                sendGCodeSize       = ImVec2(sendGCodeSize.x / scale, sendGCodeSize.y / scale);
                wxRect sendGCodeRec = wxRect(sendGCodeItem.x, sendGCodeItem.y + 37, sendGCodeSize.x, sendGCodeSize.y);
#else
                wxRect sendGCodeRec = wxRect(sendGCodeItem.x, sendGCodeItem.y + 37 * scale, sendGCodeSize.x, sendGCodeSize.y);
#endif
                m_SenderBtnRec = sendGCodeRec;

                if (enprint) {
                    ImGui::PopStyleColor();
                }
                ImGui::SameLine(0, 0.0f);
                const ImVec2 drop = ImGui::GetCursorScreenPos();
                const bool options_clicked = action_item("fluidd_options", smallcfg.size, true);
                draw_action_arrow(drop, smallcfg.size, enprint, true);
                if (options_clicked)
                    ImGui::OpenPopup(fluidd_menu_id);
                const int choice = action_popup(fluidd_menu_id, drop, fluidd_options, s_fst, true);
                if (choice >= 0) {
                    s_fst = choice;
                    select_print_option(fluidd_options[s_fst]);
                }
            } else {
                static int s_pst = 0;
                std::vector<PrintOption> print_options{{MainFrame::eSendToLocalNetPrinter, _u8L("Send print")}};
                const bool cloud_enabled = Slic3r::CxBuildInfo::isEnabledCxCloud();
                if (cloud_enabled)
                    print_options.push_back({MainFrame::eSendToMultLocalNetPrinter, _u8L("Send to Multi-device")});
                print_options.push_back({MainFrame::eExportSlicedFile, _u8L("Export G-code")});
                print_options.push_back({MainFrame::eExportAllSlicedFile, _u8L("Export all sliced file")});
                if (cloud_enabled)
                    print_options.push_back({MainFrame::eUploadGcode, _u8L("Upload to CrealityCloud")});
                if (s_pst >= int(print_options.size()))
                    s_pst = 0;
                update_print_options(print_options);
                const auto& selected_option = print_options[s_pst];
                const bool enprint = selected_option.enabled;
                if (enprint) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
                }
                auto sendGCodeItem   = ImGui::GetCursorScreenPos(); // ImGui::GetCursorPos();
                {
                    ImVec2 main_pos  = ImGui::GetCursorScreenPos();
                    ImVec2 main_size = bigcfg.size;
                    const bool send_clicked = action_item("print_main_custom", main_size, enprint);
                    draw_action_body(main_pos, enprint, ImGui::IsItemHovered(), ImGui::IsItemActive());
                    draw_action_label(main_pos, selected_option.label.c_str(), enprint);
                    if (send_clicked)
                        wxGetApp().mainframe->print_plate(selected_option.action);
                }

                ImVec2 sendGCodeSize = ImGui::GetItemRectSize();
#ifdef __APPLE__
                sendGCodeItem       = ImVec2(sendGCodeItem.x / scale, sendGCodeItem.y / scale);
                sendGCodeSize       = ImVec2(sendGCodeSize.x / scale, sendGCodeSize.y / scale);
                wxRect sendGCodeRec = wxRect(sendGCodeItem.x, sendGCodeItem.y + 37, sendGCodeSize.x, sendGCodeSize.y);
#else
                wxRect sendGCodeRec = wxRect(sendGCodeItem.x, sendGCodeItem.y + 37 * scale, sendGCodeSize.x, sendGCodeSize.y);
#endif
                /*    UITour::Instance().AddStep(5, sendGCodeRec, _L("Click 【Slice plate】 to generate the G-code file for printing"), "",
                                               "userGuide_step5", "", wxUP);*/
                m_SenderBtnRec = sendGCodeRec;

                if (enprint) {
                    ImGui::PopStyleColor();
                }
                ImGui::SameLine(0, 0.0f);
                ImVec2 drop_pos_p  = ImGui::GetCursorScreenPos();
                ImVec2 drop_size_p = smallcfg.size;
                const bool options_clicked = action_item("print_drop_custom", drop_size_p, true);
                draw_action_arrow(drop_pos_p, drop_size_p, enprint, true);
                if (options_clicked)
                    ImGui::OpenPopup(print_menu_id);
                const int choice = action_popup(print_menu_id, drop_pos_p, print_options, s_pst, true);
                if (choice >= 0) {
                    s_pst = choice;
                    select_print_option(print_options[s_pst]);
                }
            }
            ImGui::SetWindowFontScale(previous_font_scale);
        },
        wcfg);

    imgui.pop_bold_font();
    ImGui::PopStyleVar();
}

void GLCanvas3D::_render_gcode(int canvas_width, int canvas_height)
{
    // Shells remain visible after the plate is invalidated. Only toolpaths and
    // slider updates require a successfully loaded G-code result.
    m_gcode_viewer.render(canvas_width, canvas_height);
    if (!m_gcode_viewer.get_loaded())
        return;
    IMSlider* layers_slider = m_gcode_viewer.get_layers_slider();
    IMSlider* moves_slider  = m_gcode_viewer.get_moves_slider();

    if (layers_slider->is_need_post_tick_event()) {
        auto evt = new wxCommandEvent(EVT_CUSTOMEVT_TICKSCHANGED, m_canvas->GetId());
        evt->SetInt((int) layers_slider->get_post_tick_event_type());
        wxPostEvent(m_canvas, *evt);
        layers_slider->reset_post_tick_event();
    }

    bool range_changed = false;
    if (layers_slider->is_dirty()) {
        set_volumes_z_range({layers_slider->GetLowerValueD(), layers_slider->GetHigherValueD()});
        if (m_gcode_viewer.has_data()) {
            m_gcode_viewer.set_layers_z_range(
                {static_cast<unsigned int>(layers_slider->GetLowerValue()), static_cast<unsigned int>(layers_slider->GetHigherValue())});
        }
        layers_slider->set_as_dirty(false);
        range_changed = true;
    }

    if (moves_slider->is_dirty()) {
        moves_slider->set_as_dirty(false);
        m_gcode_viewer.update_sequential_view_current((moves_slider->GetLowerValueD() - 1.0),
                                                      static_cast<unsigned int>(moves_slider->GetHigherValueD() - 1.0));
        range_changed = true;
    }
    if (range_changed) {
        post_event(SimpleEvent(EVT_GLCANVAS_UPDATE));
        m_gcode_viewer.update_marker_curr_move();
    }
}

void GLCanvas3D::_render_selection()
{
    float scale_factor = 1.0;
#if ENABLE_RETINA_GL
    scale_factor = m_retina_helper->get_scale_factor();
#endif // ENABLE_RETINA_GL

    const auto* displayed_gizmo = m_gizmos.get_current();
    if (!m_gizmos.is_enabled() || !displayed_gizmo || displayed_gizmo->get_state() != GLGizmoBase::On)
        m_selection.render(scale_factor);
}

void GLCanvas3D::_render_sequential_clearance()
{
    if (m_gizmos.is_dragging())
        return;

    switch (m_gizmos.get_current_type()) {
    case GLGizmosManager::EType::Flatten:
    case GLGizmosManager::EType::Cut:
    // case GLGizmosManager::EType::Hollow:
    // case GLGizmosManager::EType::SlaSupports:
    case GLGizmosManager::EType::FdmSupports:
    case GLGizmosManager::EType::Seam: {
        return;
    }
    default: {
        break;
    }
    }

    m_sequential_print_clearance.render();
}

#if ENABLE_RENDER_SELECTION_CENTER
void GLCanvas3D::_render_selection_center() { m_selection.render_center(m_gizmos.is_dragging()); }
#endif // ENABLE_RENDER_SELECTION_CENTER

void GLCanvas3D::_check_and_update_toolbar_icon_scale()
{
    // Update collapse toolbar
    CollapseBar::GLToolbar& collapse_toolbar = wxGetApp().plater()->get_collapse_toolbar();
    collapse_toolbar.set_enabled(wxGetApp().plater()->get_sidebar_docking_state() != Sidebar::None);
    bool toolbar_enabled = wxGetApp().plater()->get_sidebar_docking_state() != Sidebar::None &&
                           !wxGetApp().plater()->is_sidebar_collapsed() &&
                           false == wxGetApp().params_panel()->current_tab_is_plate_settings() &&
                           false == wxGetApp().obj_list()->is_connectors_item_selected();
    wxGetApp().plater()->get_process_toolbar().set_enabled(toolbar_enabled);

    float sc = get_scale();
#ifdef __WXMSW__
    // The sidebar handle is specified in canvas pixels, independent of toolbar zoom.
    collapse_toolbar.set_scale(1.0f);
#else
    collapse_toolbar.set_scale(sc);
#endif
    // Don't update a toolbar scale, when we are on a Preview
    if (wxGetApp().plater()->is_preview_shown()) {
        auto* m_notification = wxGetApp().plater()->get_notification_manager();
        m_notification->set_scale(sc);
        ProcessBar::GLToolbar& toolbar = wxGetApp().plater()->get_process_toolbar();
        toolbar.set_scale(sc);
        return;
    }

    float scale = wxGetApp().toolbar_icon_scale() * sc;
#ifdef WIN32
    // toolbar_icon_scale() already includes the Windows DPI scale. Keep the GL
    // layout scale at 1 so the nearest-filtered SVG atlas stays pixel-aligned.
    scale = sc;
#endif
    Size cnv_size = get_canvas_size();

    // BBS: GUI refactor: GLToolbar
    int size_i = int(GLToolbar::Default_Icons_Size * scale);
    // force even size
    if (size_i % 2 != 0)
        size_i -= 1;
    float size = size_i;

    // Set current size for all top toolbars. It will be used for next calculations
#if ENABLE_RETINA_GL
    const float sc_const = m_retina_helper->get_scale_factor();
    // BBS: GUI refactor: GLToolbar
    m_main_toolbar.set_scale(sc_const);
    m_assemble_view_toolbar.set_scale(sc_const);
    m_separator_toolbar.set_scale(sc_const);
    collapse_toolbar.set_scale(sc_const);
    size *= m_retina_helper->get_scale_factor();

    //    auto* m_notification = wxGetApp().plater()->get_notification_manager();
    //    m_notification->set_scale(sc_const);
    m_gizmos.set_overlay_scale(sc_const);

    ProcessBar::GLToolbar& toolbar = wxGetApp().plater()->get_process_toolbar();
    toolbar.set_scale(sc_const);
#else

    m_main_toolbar.set_scale(1.0f);
    m_assemble_view_toolbar.set_scale(1.0f);
    m_separator_toolbar.set_scale(1.0f);
    m_gizmos.set_overlay_scale(1.0f);

#ifdef WIN32
    // Scale the non-icon parts explicitly to integer pixels. Fractional border
    // and gap sizes shift the atlas off the pixel grid at 125%/175% DPI and
    // make its antialiased SVG edges appear jagged with nearest filtering.
    const auto sync_scaled_layout = [sc](GLToolbar& toolbar, float border, float separator, float gap, bool prepare = false) {
        const auto scaled_size = [sc](float value) { return std::max(1.0f, std::round(value * sc)); };
        const GLToolbar::Layout layout = toolbar.get_layout();
        border                         = scaled_size(border);
        gap                            = scaled_size(gap);
        separator                      = prepare ? prepare_separator_width(sc, gap) : scaled_size(separator);
        if (layout.border != border)
            toolbar.set_border(border);
        if (layout.separator_size != separator)
            toolbar.set_separator_size(separator);
        if (layout.gap_size != gap)
            toolbar.set_gap_size(gap);
    };
    const bool assembly_view = m_canvas_type == ECanvasType::CanvasAssembleView;
    sync_scaled_layout(m_main_toolbar, assembly_view ? 5.0f : GLToolbar::Prepare_Padding_Y,
                       assembly_view ? 5.0f : 1.0f, assembly_view ? 4.0f : GLToolbar::Prepare_Gap,
                       m_canvas_type == ECanvasType::CanvasView3D && !wxGetApp().easy_mode());
    sync_scaled_layout(m_assemble_view_toolbar, 4.0f, 10.0f, 4.0f);
    sync_scaled_layout(m_separator_toolbar, 1.0f, 1.0f, 10.0f);
#endif

    if (!wxGetApp().easy_mode() || m_canvas_type == ECanvasType::CanvasAssembleView) {
        // BBS: GUI refactor: GLToolbar
        m_main_toolbar.set_icons_size(m_canvas_type == ECanvasType::CanvasAssembleView
            ? size : std::max(1.0f, std::round(GLToolbar::Main_Icons_Size * sc)));
    }

    m_assemble_view_toolbar.set_icons_size(size);
    m_separator_toolbar.set_icons_size(size);
    m_gizmos.set_overlay_icon_size(size);

    auto&                  plater  = *wxGetApp().plater();
    ProcessBar::GLToolbar& toolbar = plater.get_process_toolbar();
    toolbar.set_scale(sc);
#endif // ENABLE_RETINA_GL

    // BBS: GUI refactor: GLToolbar
#if BBS_TOOLBAR_ON_TOP
    float top_tb_width = m_main_toolbar.get_width();
    int items_cnt = m_main_toolbar.get_visible_items_cnt();
    if (m_canvas_type != ECanvasType::CanvasAssembleView) {
        items_cnt += m_gizmos.get_selectable_icons_cnt() +
                     m_assemble_view_toolbar.get_visible_items_cnt() + m_separator_toolbar.get_visible_items_cnt();
    }
    items_cnt = std::max(items_cnt, 1);
    float noitems_width = top_tb_width - size * items_cnt; // width of separators and borders in top toolbars

    // calculate scale needed for items in all top toolbars
    float new_h_scale = (cnv_size.get_width() - noitems_width) / (items_cnt * GLToolbar::Default_Icons_Size);

    // for protect
    if (new_h_scale <= 0) {
        new_h_scale = 1;
    }

    // use the same value as horizon
    float new_v_scale = new_h_scale;
#else
    float top_tb_width = = collapse_toolbar.get_width();
    int   items_cnt      = collapse_toolbar.get_visible_items_cnt();
    float noitems_width  = top_tb_width - size * items_cnt; // width of separators and borders in top toolbars

    // calculate scale needed for items in all top toolbars
    float new_h_scale = (cnv_size.get_width() - noitems_width) / (items_cnt * GLToolbar::Default_Icons_Size);

    // items_cnt = m_main_toolbar.get_visible_items_cnt() + m_gizmos.get_selectable_icons_cnt() + 3; // +3 means a place for top and view
    // toolbars and separators in gizmos toolbar

    // calculate scale needed for items in the gizmos toolbar
    items_cnt = m_main_toolbar.get_visible_items_cnt() + m_gizmos.get_selectable_icons_cnt() +
                m_assemble_view_toolbar.get_visible_items_cnt();
    float new_v_scale = cnv_size.get_height() / (items_cnt * GLGizmosManager::Default_Icons_Size);
#endif

    // set minimum scale as a auto scale for the toolbars
    float new_scale = std::min(new_h_scale, new_v_scale);
#if ENABLE_RETINA_GL
    new_scale /= m_retina_helper->get_scale_factor();
#endif
    if (fabs(new_scale - scale) > 0.01) // scale is changed by 1% and more
        wxGetApp().set_auto_toolbar_icon_scale(new_scale);
}

void GLCanvas3D::_render_overlays(float prepare_printer_bottom)
{
    glsafe(::glDisable(GL_DEPTH_TEST));

    _check_and_update_toolbar_icon_scale();

    if (m_canvas_type != ECanvasType::CanvasPreview)
        _render_printer_preset_and_obj_list(prepare_printer_bottom);

    if (m_canvas_type != ECanvasType::CanvasAssembleView)
        _render_slice_control();
    
    _render_assemble_control();
    _render_assemble_info();

    /*_render_separator_toolbar_right();
    _render_separator_toolbar_left();*/
    // Main-toolbar separators are drawn after positioning the current page.

    if (m_canvas_type != ECanvasType::CanvasAssembleView)
        _render_main_toolbar();
    
    _render_collapse_toolbar();
    _render_process_toolbar();

    // if (m_canvas_type == ECanvasType::CanvasView3D)
    //_render_assemble_view_toolbar();
    // BBS: GUI refactor: GLToolbar
    _render_imgui_select_plate_toolbar();
    _render_assembly_view_thumbnail_toolbar();
    _render_assembly_steps_view();
    if (m_canvas_type == ECanvasType::CanvasAssembleView)
        _render_main_toolbar();
    // if (m_canvas_type == ECanvasType::CanvasAssembleView)
    _render_assemble_view_toolbar();

    // BBS: GUI refactor: GLToolbar
    // move gizmos behind of main
    _render_gizmos_overlay();

    _render_extra_popup();

    if (m_layers_editing.last_object_id >= 0 && m_layers_editing.object_max_z() > 0.0f)
        m_layers_editing.render_overlay(*this);

    auto         curr_plate       = wxGetApp().plater()->get_partplate_list().get_curr_plate();
    auto         curr_print_seq   = curr_plate->get_real_print_seq();
    const Print* print            = fff_print();
    bool         sequential_print = (curr_print_seq == PrintSequence::ByObject) || print->config().print_order == PrintOrder::AsObjectList;
    std::vector<const ModelInstance*> sorted_instances;
    if (sequential_print) {
        if (print) {
            for (const PrintObject* print_object : print->objects()) {
                for (const PrintInstance& instance : print_object->instances()) {
                    sorted_instances.emplace_back(instance.model_instance);
                }
            }
        }
        /*for (ModelObject* model_object : m_model->objects)
            for (ModelInstance* model_instance : model_object->instances) {
                sorted_instances.emplace_back(model_instance);
            }*/
    }
    m_labels.render(sorted_instances);

    if (m_canvas_type != ECanvasType::CanvasAssembleView || !m_assembly_steps || !m_assembly_steps->is_export_mode())
        _render_3d_navigator();
}

void GLCanvas3D::_render_style_editor()
{
    bool show_style_editor = true;
    ImGui::Begin("ImGui Style Editor", &show_style_editor);
    // You can pass in a reference ImGuiStyle structure to compare to, revert to and save to
    // (without a reference style pointer, we will use one compared locally as a reference)

    ImGui::PushItemWidth(ImGui::GetWindowWidth() * 0.50f);
    ImGui::ShowFontSelector("Fonts##Selector");
    ImGui::Separator();

    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_None)) {
        if (ImGui::BeginTabItem("Colors")) {
            static int  output_dest          = 0;
            static bool output_only_modified = false;
            if (ImGui::Button("Export")) {
                if (output_dest == 0)
                    ImGui::LogToClipboard();
                else
                    ImGui::LogToTTY();

                ImGui::LogText("RenderColors:" IM_NEWLINE);
                for (int i = 0; i < RenderCol_Count; i++) {
                    const ImVec4& col  = RenderColor::colors[i];
                    const char*   name = GetRenderColName(i);
                    if (!output_only_modified || memcmp(&col, &RenderColor::colors[i], sizeof(ImVec4)) != 0)
                        ImGui::LogText("RenderColor::colors[%s]%*s= ImVec4(%.2ff, %.2ff, %.2ff, %.2ff);" IM_NEWLINE, name,
                                       23 - (int) strlen(name), "", col.x, col.y, col.z, col.w);
                }
                ImGui::LogFinish();
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(120);
            ImGui::Combo("##output_type", &output_dest, "To Clipboard\0To TTY\0");
            ImGui::SameLine();
            ImGui::Checkbox("Only Modified Colors", &output_only_modified);

            static ImGuiTextFilter filter;
            filter.Draw("Filter colors", ImGui::GetFontSize() * 16);

            static ImGuiColorEditFlags alpha_flags = 0;
            if (ImGui::RadioButton("Opaque", alpha_flags == ImGuiColorEditFlags_None)) {
                alpha_flags = ImGuiColorEditFlags_None;
            }
            ImGui::SameLine();
            if (ImGui::RadioButton("Alpha", alpha_flags == ImGuiColorEditFlags_AlphaPreview)) {
                alpha_flags = ImGuiColorEditFlags_AlphaPreview;
            }
            ImGui::SameLine();
            if (ImGui::RadioButton("Both", alpha_flags == ImGuiColorEditFlags_AlphaPreviewHalf)) {
                alpha_flags = ImGuiColorEditFlags_AlphaPreviewHalf;
            }
            ImGui::SameLine();
            ImGui::TextDisabled("(?)");
            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
                ImGui::TextUnformatted("In the color list:\n"
                                       "Left-click on color square to open color picker,\n"
                                       "Right-click to open edit options menu.");
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            ImGui::BeginChild("##colors", ImVec2(0, 0), true,
                              ImGuiWindowFlags_AlwaysVerticalScrollbar | ImGuiWindowFlags_AlwaysHorizontalScrollbar |
                                  ImGuiWindowFlags_NavFlattened);
            ImGui::PushItemWidth(-160);
            for (int i = 0; i < RenderCol_Count; i++) {
                const char* name = GetRenderColName(i);
                if (!filter.PassFilter(name))
                    continue;
                ImGui::PushID(i);
                ImGui::ColorEdit4("##color", (float*) &RenderColor::colors[i], ImGuiColorEditFlags_AlphaBar | alpha_flags);
                // Tips: in a real user application, you may want to merge and use an icon font into the main font,
                // so instead of "Save"/"Revert" you'd use icons!
                // Read the FAQ and docs/FONTS.md about using icon fonts. It's really easy and super convenient!
                ImGui::SameLine(0.0f, 3.0f);
                if (ImGui::Button("Set")) {
                    GLVolume::update_render_colors();
                    PartPlate::update_render_colors();
                    GLGizmoBase::update_render_colors();
                    GLCanvas3D::update_render_colors();
                    Bed3D::update_render_colors();
                }
                ImGui::SameLine(0.0f, 3.0f);
                ImGui::TextUnformatted(name);
                ImGui::PopID();
            }
            ImGui::PopItemWidth();
            ImGui::EndChild();

            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }

    ImGui::PopItemWidth();
    ImGui::End();
}

void GLCanvas3D::_render_volumes_for_picking(const Camera& camera) const
{
    GLShaderProgram* shader = wxGetApp().get_shader("flat_clip");
    if (shader == nullptr)
        return;

    // do not cull backfaces to show broken geometry, if any
    glsafe(::glDisable(GL_CULL_FACE));

    const Transform3d& view_matrix = camera.get_view_matrix();
    for (size_t type = 0; type < 2; ++type) {
        GLVolumeWithIdAndZList to_render = volumes_to_render(m_volumes.volumes,
                                                             (type == 0) ? GLVolumeCollection::ERenderType::Opaque :
                                                                           GLVolumeCollection::ERenderType::Transparent,
                                                             view_matrix);
        for (const GLVolumeWithIdAndZ& volume : to_render)
            if (!volume.first->disabled && (volume.first->composite_id.volume_id >= 0 || m_render_sla_auxiliaries)) {
                // Object picking mode. Render the object with a color encoding the object index.
                // we reserve color = (0,0,0) for occluders (as the printbed)
                // so we shift volumes' id by 1 to get the proper color
                // BBS: remove the bed picking logic
                const unsigned int id = volume.second.first;
                // const unsigned int id = 1 + volume.second.first;
                volume.first->model.set_color(picking_decode(id));
                shader->start_using();
                shader->set_uniform("view_model_matrix", view_matrix * volume.first->world_matrix());
                shader->set_uniform("projection_matrix", camera.get_projection_matrix());
                shader->set_uniform("volume_world_matrix", volume.first->world_matrix());
                shader->set_uniform("z_range", m_volumes.get_z_range());
                shader->set_uniform("clipping_plane", m_volumes.get_clipping_plane());
                volume.first->picking = true;
                volume.first->render();
                volume.first->picking = false;
                shader->stop_using();
            }
    }

    glsafe(::glEnable(GL_CULL_FACE));
}

void GLCanvas3D::_render_current_gizmo() const
{
    // BBS update inv_zoom
    GLGizmoBase::INV_ZOOM = (float) wxGetApp().plater()->get_camera().get_inv_zoom();
    m_gizmos.render_current_gizmo();
}

// BBS: GUI refactor: GLToolbar adjust
// move the size calc to GLCanvas
void GLCanvas3D::_render_gizmos_overlay()
{
    /*#if ENABLE_RETINA_GL
    //     m_gizmos.set_overlay_scale(m_retina_helper->get_scale_factor());
        const float scale = m_retina_helper->get_scale_factor()*wxGetApp().toolbar_icon_scale();
        m_gizmos.set_overlay_scale(scale); //! #ys_FIXME_experiment
    #else
    //     m_gizmos.set_overlay_scale(m_canvas->GetContentScaleFactor());
    //     m_gizmos.set_overlay_scale(wxGetApp().em_unit()*0.1f);
        const float size = int(GLGizmosManager::Default_Icons_Size * wxGetApp().toolbar_icon_scale());
        m_gizmos.set_overlay_icon_size(size); //! #ys_FIXME_experiment
    #endif /* __WXMSW__ */
    m_gizmos.render_overlay();

    if (m_gizmo_highlighter.m_render_arrow) {
        m_gizmos.render_arrow(*this, m_gizmo_highlighter.m_gizmo_type);
    }
}

static constexpr float printer_panel_left_inset = 5.0f;
static constexpr float prepare_printer_summary_width = PreparePrinterLayout::width(GLToolbar::Prepare_Padding_X, GLToolbar::Prepare_Gap);

float GLCanvas3D::get_prepare_toolbar_inset() const
{
    if (!m_canvas || m_canvas_type != ECanvasType::CanvasView3D || wxGetApp().easy_mode())
        return 0.0f;

    int top = m_canvas->FromDIP(settings_card_margin);
    if (auto* plater = wxGetApp().plater(); plater && plater->get_sidebar_docking_state() == Sidebar::Right) {
        const Sidebar& sidebar = plater->sidebar();
        if (sidebar.IsShown()) {
            const wxPoint card_top = sidebar.ClientToScreen(wxPoint(0, sidebar.FromDIP(settings_card_margin)));
            top = std::max(1, m_canvas->ScreenToClient(card_top).y);
        }
    }
    return std::round(top * get_canvas_size().get_scale_factor());
}

std::pair<float, float> GLCanvas3D::get_prepare_toolbar_bounds() const
{
    const auto* plater = wxGetApp().plater();
    if (!m_canvas || !plater)
        return {0.0f, 0.0f};

    const Size canvas = get_canvas_size();
    const auto [left_edge, right_edge] = plater->get_prepare_toolbar_edges(*m_canvas);
    const float pixel_scale = canvas.get_scale_factor();
    const float canvas_width = canvas.get_width();
    const int left_inset = m_canvas->FromDIP(plater->is_ai_sidebar_visible() ? settings_card_margin : 8);
    const float left = std::clamp(std::round((left_edge + left_inset) * pixel_scale), 0.0f, canvas_width);
    const float right = std::clamp(std::round((right_edge - m_canvas->FromDIP(settings_card_margin)) * pixel_scale), left, canvas_width);
    return {left, right - left};
}

float GLCanvas3D::get_prepare_toolbar_width() const
{
    return get_prepare_toolbar_bounds().second;
}

float GLCanvas3D::get_prepare_toolbar_left() const
{
    return get_prepare_toolbar_bounds().first;
}

int GLCanvas3D::get_main_toolbar_offset() const
{
    if (wxGetApp().easy_mode())
        return 0;

    if (m_canvas_type == ECanvasType::CanvasView3D && m_printer_objects_panel_size.x == 0.0f)
        return int(get_prepare_toolbar_left());

    return m_printer_objects_panel_pos.x + m_printer_objects_panel_size.x;
    // return 0;
    /*
    const float cnv_width              = get_canvas_size().get_width();
    const float collapse_toolbar_width = get_collapse_toolbar_width() * 2;
    const float gizmo_width            = m_gizmos.get_scaled_total_width();
    const float assemble_width         = m_assemble_view_toolbar.get_width();
    const float separator_width        = m_separator_toolbar.get_width();
    const float toolbar_total_width    = m_main_toolbar.get_width() + separator_width + gizmo_width + assemble_width + collapse_toolbar_width;

    if (cnv_width < toolbar_total_width) {
        return is_collapse_toolbar_on_left() ? collapse_toolbar_width : 0;
    } else {
        const float offset = (cnv_width - toolbar_total_width) / 2;
        return is_collapse_toolbar_on_left() ? offset + collapse_toolbar_width : offset;
    }
    */
}

float GLCanvas3D::get_assembly_gizmo_window_min_left() const
{
    if (m_canvas_type != ECanvasType::CanvasAssembleView || !m_assembly_steps)
        return 0.0f;

    const float structure_right = m_assembly_steps->get_assembly_structure_right_x();
    return structure_right > 0.0f ? structure_right + 12.0f * get_scale() : 0.0f;
}

static float prepare_printer_width(float scale, float toolbar_width)
{
    return std::min(std::round(prepare_printer_summary_width * scale), std::max(176.0f * scale, toolbar_width * 0.5f));
}

ImVec2 GLCanvas3D::get_toolbar_popup_position() const
{
    if (m_canvas_type != ECanvasType::CanvasView3D || wxGetApp().easy_mode() || !m_main_toolbar.is_enabled())
        return ImVec2(get_input_window_render_left_pos(), get_main_toolbar_height());

    // Reserve the printer column even when its options are collapsed.
    const float gap = 5.0f * get_scale();
    float right = m_printer_objects_panel_pos.x + m_printer_objects_panel_size.x;
    if (m_printer_objects_panel_size.x <= 0.0f) {
        const auto [left, width] = get_prepare_toolbar_bounds();
        right = left + prepare_printer_width(get_scale(), width);
    }
    return ImVec2(right + gap, get_main_toolbar_height() + gap);
}

float GLCanvas3D::get_input_window_render_left_pos() const
{
    if (m_canvas_type == ECanvasType::CanvasAssembleView) {
        float x = get_assembly_toolbar_left();

        // Keep assembly gizmo windows clear of the left Assembly Structure panel.
        const float min_left = get_assembly_gizmo_window_min_left();
        if (x < min_left)
            x = min_left;
        return x;
    }

    if (wxGetApp().easy_mode())
        return get_easy_mode_overlay_safe_left_px();

    bool fold = wxGetApp().obj_list()->get_left_panel_fold();
    if (fold) {
        return 10.f;
    }
    return float(get_main_toolbar_offset()) + 10.0f;
}

float GLCanvas3D::get_easy_mode_overlay_safe_left_px() const
{
    if (!wxGetApp().easy_mode())
        return 0.0f;

    const float scale = get_scale();
    return (GetEmbeddedAIChatPanel() != nullptr ? 24.0f : 10.0f) * scale;
}

float GLCanvas3D::get_easy_mode_overlay_safe_right_px() const
{
    if (!wxGetApp().easy_mode())
        return 0.0f;

    return 24.0f * get_scale();
}

// BBS: GUI refactor: GLToolbar adjust
// when rendering, {0, 0} is at the center, left-up is -0.5, 0.5, right-up is 0.5, -0.5
void GLCanvas3D::_render_main_toolbar()
{
    if (!m_main_toolbar.is_enabled())
        return;

    if (m_canvas_type == ECanvasType::CanvasAssembleView) {
        if (m_assembly_steps && m_assembly_steps->is_play_or_export_mode())
            return;

        const Size cnv_size = get_canvas_size();
        const float top     = 0.5f * static_cast<float>(cnv_size.get_height()) - 5.0f;
        const float left    = m_assembly_toolbar_left - 0.5f * cnv_size.get_width();
        m_main_toolbar.set_scroll(0.0f);
        m_main_toolbar.set_limit_width(-1.0f);
        m_main_toolbar.set_position(top, left);
        m_main_toolbar.render(*this);
        return;
    }
    const Size canvas = get_canvas_size();
    const float scale = get_scale();
    const float inset = get_prepare_toolbar_inset();
    const bool prepare = inset > 0.0f;
    const float top = 0.5f * float(canvas.get_height()) - (prepare ? inset : GLToolbar::Group_Heading_Height * scale);
    const float start_x = float(get_main_toolbar_offset());
    const auto [glass_left, glass_width] = get_prepare_toolbar_bounds();
    const float toolbar_right = glass_left + glass_width;
    const float padding = prepare ? std::round(GLToolbar::Prepare_Padding_X * scale) : 0.0f;
    const float available = std::max(0.0f, toolbar_right - start_x - 2.0f * padding);
    const float icon_size = m_main_toolbar.get_scaled_icon_size();
    const float arrow_lane = std::min(std::round(24.0f * scale), std::max(0.0f, std::floor((available - icon_size) * 0.5f)));
    if (prepare) {
        m_main_toolbar.layout_prepare_page(available, arrow_lane);
        m_prepare_toolbar_tools_rect = wxRect(int(start_x), int(inset),
            int(std::max(0.0f, toolbar_right - start_x)), int(GLToolbar::Prepare_Height * scale));
    } else {
        m_main_toolbar.set_scroll(0.0f);
        m_main_toolbar.set_limit_width(-1.0f);
    }

    const bool show_previous = prepare && m_main_toolbar.has_previous_page() && arrow_lane > 0.0f;
    const bool show_next = prepare && m_main_toolbar.has_next_page() && arrow_lane > 0.0f;
    const float tools_left = start_x + padding + (show_previous ? arrow_lane : 0.0f);
    m_main_toolbar.set_position(top, tools_left - 0.5f * float(canvas.get_width()));
    if (prepare)
        m_main_toolbar.refresh_horizontal_hover(*this);
    m_main_toolbar.render(*this, m_main_toolbar.get_scroll());
    m_main_toolbar.render_group_separators(*this);

    if (m_toolbar_highlighter.m_render_arrow)
        m_main_toolbar.render_arrow(*this, m_toolbar_highlighter.m_toolbar_item);

    if (show_previous || show_next) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2());
        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
        const auto draw_page_button = [&](bool previous) {
            const float arrow_width = std::min(std::round(20.0f * scale), arrow_lane);
            const float x = previous ? start_x + padding : toolbar_right - padding - arrow_width;
            const ImVec2 button_size(arrow_width, icon_size);
            ImGui::SetNextWindowPos(ImVec2(x, inset + std::round(GLToolbar::Prepare_Padding_Y * scale)), ImGuiCond_Always);
            ImGui::SetNextWindowSize(button_size);
            const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings;
            if (ImGui::Begin(previous ? "##toolbar_previous_page" : "##toolbar_next_page", nullptr, flags)) {
                if (ImGui::InvisibleButton("##page", button_size)) {
                    m_main_toolbar.change_page(previous ? -1 : 1);
                    m_prepare_toolbar_wheel_delta = 0.0;
                    set_as_dirty();
                    request_extra_frames(2);
                }
                ImGuiWrapper::draw_panel_button_feedback(scale, m_is_dark);
                const ImVec2 center = (ImGui::GetItemRectMin() + ImGui::GetItemRectMax()) * 0.5f;
                ImDrawList* draw = ImGui::GetWindowDrawList();
                const ImU32 ink = m_is_dark ? IM_COL32(251, 251, 251, 255) : IM_COL32(65, 65, 65, 255);
                const float direction = previous ? -1.0f : 1.0f;
                const float half_width = std::min(2.5f * scale, arrow_width * 0.2f);
                const ImVec2 tip = center + ImVec2(direction * half_width, 0.0f);
                draw->AddLine(center + ImVec2(-direction * half_width, -5.0f * scale), tip, ink, 1.5f * scale);
                draw->AddLine(tip, center + ImVec2(-direction * half_width, 5.0f * scale), ink, 1.5f * scale);
            }
            ImGui::End();
        };
        if (show_previous)
            draw_page_button(true);
        if (show_next)
            draw_page_button(false);
        ImGui::PopStyleVar(2);
    }
}

namespace {

constexpr float select_plate_thumbnail_size = 96.0f;
constexpr float select_plate_thumbnail_margin = 4.0f;

float select_plate_toolbar_width(float scale, bool show_scroll)
{
    return (select_plate_thumbnail_size + 2.0f * select_plate_thumbnail_margin + (show_scroll ? 25.0f : 20.0f)) * scale;
}

} // namespace

float GLCanvas3D::get_preview_plate_toolbar_right() const
{
    if (!m_sel_plate_toolbar.is_enabled() || should_hide_easy_mode_scene_side_controls())
        return 0.0f;

    // Reserve the scrollbar's space even when the pointer leaves the toolbar.
    return select_plate_toolbar_width(get_scale(), true);
}

// BBS: GUI refactor: GLToolbar adjust
// when rendering, {0, 0} is at the center, {-0.5, 0.5} at the left-up
void GLCanvas3D::_render_imgui_select_plate_toolbar()
{
    if (should_hide_easy_mode_scene_side_controls()) {
        if (!m_render_preview)
            m_render_preview = true;
        return;
    }

    if (!m_sel_plate_toolbar.is_enabled()) {
        if (!m_render_preview)
            m_render_preview = true;
        return;
    }

    IMToolbarItem* all_plates_stats_item = m_sel_plate_toolbar.m_all_plates_stats_item;

    PartPlateList& plate_list = wxGetApp().plater()->get_partplate_list();
    for (int i = 0; i < plate_list.get_plate_count(); i++) {
        if (i < m_sel_plate_toolbar.m_items.size()) {
            if (i == plate_list.get_curr_plate_index() && !all_plates_stats_item->selected)
                m_sel_plate_toolbar.m_items[i]->selected = true;
            else
                m_sel_plate_toolbar.m_items[i]->selected = false;

            m_sel_plate_toolbar.m_items[i]->percent = plate_list.get_plate(i)->get_slicing_percent();

            if (plate_list.get_plate(i)->is_slice_result_valid_and_loaded()) {
                if (plate_list.get_plate(i)->is_slice_result_ready_for_print())
                    m_sel_plate_toolbar.m_items[i]->slice_state = IMToolbarItem::SliceState::SLICED;
                else
                    m_sel_plate_toolbar.m_items[i]->slice_state = IMToolbarItem::SliceState::SLICE_FAILED;
            } else {
                if (!plate_list.get_plate(i)->can_slice() && !wxGetApp().plater()->only_gcode_mode())
                    m_sel_plate_toolbar.m_items[i]->slice_state = IMToolbarItem::SliceState::SLICE_FAILED;
                else {
                    if (plate_list.get_plate(i)->get_slicing_percent() < 0.0f)
                        m_sel_plate_toolbar.m_items[i]->slice_state = IMToolbarItem::SliceState::UNSLICED;
                    else
                        m_sel_plate_toolbar.m_items[i]->slice_state = IMToolbarItem::SliceState::SLICING;
                }
            }
        }
    }
    if (m_sel_plate_toolbar.show_stats_item) {
        all_plates_stats_item->percent = 0.0f;

        size_t sliced_plates_cnt = 0;
        for (auto plate : plate_list.get_nonempty_plate_list()) {
            if (plate->is_slice_result_valid_and_loaded() && plate->is_slice_result_ready_for_print())
                sliced_plates_cnt++;
        }
        all_plates_stats_item->percent = (float) (sliced_plates_cnt) / (float) (plate_list.get_nonempty_plate_list().size()) * 100.0f;

        if (all_plates_stats_item->percent == 0.0f)
            all_plates_stats_item->slice_state = IMToolbarItem::SliceState::UNSLICED;
        else if (sliced_plates_cnt == plate_list.get_nonempty_plate_list().size())
            all_plates_stats_item->slice_state = IMToolbarItem::SliceState::SLICED;
        else if (all_plates_stats_item->percent < 100.0f)
            all_plates_stats_item->slice_state = IMToolbarItem::SliceState::SLICING;

        for (auto toolbar_item : m_sel_plate_toolbar.m_items) {
            if (toolbar_item->slice_state == IMToolbarItem::SliceState::SLICE_FAILED) {
                all_plates_stats_item->slice_state = IMToolbarItem::SliceState::SLICE_FAILED;
                all_plates_stats_item->selected    = false;
                break;
            }
        }

        // Changing parameters does not invalid all plates, need extra logic to validate
        bool gcode_result_valid = true;
        for (auto gcode_result : plate_list.get_nonempty_plates_slice_results()) {
            if (gcode_result->moves.size() == 0) {
                gcode_result_valid = false;
            }
        }
        // Results become valid before on_process_completed finishes its UI
        // cleanup. Keep the overview hidden until the whole run has settled.
        const bool slicing_finished = !wxGetApp().plater()->is_background_process_slicing() &&
                                      (!m_process || !m_process->running());
        if (all_plates_stats_item->selected && all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICED &&
            gcode_result_valid && slicing_finished &&
            !wxGetApp().plater()->get_notification_manager()->is_slicing_progress_completing()) {
            m_gcode_viewer.render_all_plates_stats(plate_list.get_nonempty_plates_slice_results());
        } else {
            m_gcode_viewer.render_all_plates_stats(plate_list.get_nonempty_plates_slice_results(), false);
        }
        // The overview must not render a previously loaded plate while waiting.
        m_render_preview = !all_plates_stats_item->selected;
    } else
        m_render_preview = true;

    // places the toolbar on the top_left corner of the 3d scene
    const float f_scale = get_scale();
    Size cnv_size = get_canvas_size();
    auto canvas_w = float(cnv_size.get_width());
    auto canvas_h = float(cnv_size.get_height());

    bool is_hovered = true;
    m_sel_plate_toolbar.set_icon_size(select_plate_thumbnail_size * f_scale, select_plate_thumbnail_size * f_scale);

    float button_width  = m_sel_plate_toolbar.icon_width;
    float button_height = m_sel_plate_toolbar.icon_height;

    float       frame_padding     = 1.0f * f_scale;
    float       margin_size       = select_plate_thumbnail_margin * f_scale;
    float       button_margin     = frame_padding;
    const float y_offset          = 0;
    auto        window_height_max = canvas_h - y_offset;

    ImGuiWrapper& imgui       = *wxGetApp().imgui();
    int           item_count  = m_sel_plate_toolbar.m_items.size() + (m_sel_plate_toolbar.show_stats_item ? 1 : 0);
    bool          show_scroll = item_count * (button_height + frame_padding * 2.0f + button_margin) - button_margin + 22.0f * f_scale >
                               window_height_max ?
                                    true :
                                    false;
    show_scroll               = m_sel_plate_toolbar.is_display_scrollbar && show_scroll;
    float window_height = std::min(item_count * (button_height + (frame_padding + margin_size) * 2.0f + button_margin) - button_margin +
                                       28.0f * f_scale,
                                   window_height_max);
    const float window_width = select_plate_toolbar_width(f_scale, show_scroll);

    ImVec4 window_bg     = ImVec4(0, 0, 0, 0);
    ImVec4 button_active = ImGuiWrapper::COL_CREALITY; // ORCA: Use orca color for selected sliced plate border
    ImVec4 button_hover  = ImVec4(0.5f, 0.5f, 0.5, 1.0f);
    ImVec4 scroll_col    = ImVec4(0.77f, 0.77f, 0.77f, 1.0f);
    // ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.f, 0.f, 0.f, 1.0f));
    // use white text as the background switch to black
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, window_bg);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg,
                          ImVec4(0.f, 0.f, 0.f,
                                 0.f)); // ORCA using background color with opacity creates a second color. This prevents secondary color
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, scroll_col);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, scroll_col);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, scroll_col);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, button_active);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, button_hover);

    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f);

    imgui.set_next_window_pos(canvas_w * 0, canvas_h * 0 + y_offset, ImGuiCond_Always, 0, 0);
    imgui.set_next_window_size(window_width, window_height, ImGuiCond_Always);

    ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar |
                                    ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar;
    imgui.begin(_L("Select Plate"), window_flags);

    ImGui::SetWindowFontScale(1.2f);

    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f * f_scale);

    ImVec2 size     = ImVec2(button_width, button_height); // Size of the image we want to make visible
    ImVec4 bg_col   = ImVec4(128.0f, 128.0f, 128.0f, 0.0f);
    ImVec4 tint_col = ImVec4(1.0f, 1.0f, 1.0f, 1.0f); // No tint
    ImVec2 margin   = ImVec2(margin_size, margin_size);

    // Custom left-side scrollbar
    if (show_scroll) {
        ImVec2 win_pos      = ImGui::GetWindowPos();
        ImVec2 win_size     = ImGui::GetWindowSize();
        float  track_margin = 4.0f * f_scale;
        float  bar_width    = 6.0f * f_scale;
        float  track_top    = win_pos.y + track_margin;
        float  track_h      = win_size.y - 2.0f * track_margin;
        float  scroll_max   = ImGui::GetScrollMaxY();
        float  scroll_y     = ImGui::GetScrollY();
        if (scroll_max > 0.0f && track_h > 0.0f) {
            float  bar_h   = std::max(bar_width * 1.5f, track_h * (win_size.y / (win_size.y + scroll_max)));
            float  bar_top = track_top + (track_h - bar_h) * (scroll_y / scroll_max);
            float  x0      = win_pos.x + track_margin;
            ImVec2 bar_min(x0, bar_top);
            ImVec2 bar_max(x0 + bar_width, bar_top + bar_h);

            static bool dragging = false;
            if (ImGui::IsMouseHoveringRect(bar_min, bar_max) && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                dragging = true;
            if (dragging) {
                if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    dragging = false;
                } else {
                    float mouse_y = ImGui::GetIO().MousePos.y;
                    float t       = (mouse_y - track_top - bar_h * 0.5f) / (track_h - bar_h);
                    t             = ImClamp(t, 0.0f, 1.0f);
                    ImGui::SetScrollY(t * scroll_max);
                    bar_top   = track_top + (track_h - bar_h) * t;
                    bar_min.y = bar_top;
                    bar_max.y = bar_top + bar_h;
                }
            }

            ImDrawList* dl      = ImGui::GetWindowDrawList();
            float       r       = bar_width * 0.5f;
            ImVec4      col_vec = wxGetApp().dark_mode() ? ImVec4(80.0f / 255.0f, 80.0f / 255.0f, 82.0f / 255.0f, 1.0f) :
                                                           ImVec4(166.0f / 255.0f, 172.0f / 255.0f, 180.0f / 255.0f, 1.0f);
            ImU32       col     = ImGui::ColorConvertFloat4ToU32(col_vec);
            dl->AddRectFilled(bar_min, bar_max, col, r);
        }
    }

    if (m_sel_plate_toolbar.show_stats_item) {
        ImVec2 stats_size = ImVec2(96.0f * f_scale, 71.0f * f_scale);
        float  stats_w    = stats_size.x;
        float  stats_h    = stats_size.y;
        ImVec2 orig_size  = size;
        size              = stats_size;

        ImVec2 cursor_pos = ImGui::GetCursorPos();
        cursor_pos.x += 5.0f * f_scale;
        ImGui::SetCursorPos(cursor_pos);

        ImVec2 button_start_pos = ImGui::GetCursorScreenPos();

        if (all_plates_stats_item->selected) {
            ImGui::PushStyleColor(ImGuiCol_Button, button_active);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, button_active);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, button_active);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(128.0f, 128.0f, 128.0f, 0.0f));
            if (all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICE_FAILED) {
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_Button));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::GetStyleColorVec4(ImGuiCol_Button));
            } else {
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, button_hover);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, button_hover);
            }
        }

        ImVec4      text_clr = m_is_dark ? ImVec4(0.0f, 150.f / 255.0f, 136.0f / 255, 1.0f) :
                                           ImVec4(48.0f / 255.0f, 55.0f / 255.0f, 61.0f / 255.0f, 1.0f);
        ImTextureID btn_texture_id;
        if (all_plates_stats_item->slice_state == IMToolbarItem::SliceState::UNSLICED ||
            all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICING ||
            all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICE_FAILED) {
            // text_clr       = ImVec4(0.0f, 150.f / 255.0f, 136.0f / 255, 0.2f); // ORCA: All plates slicing NOT complete - Text color
            btn_texture_id = (ImTextureID) (intptr_t) (all_plates_stats_item->image_texture_transparent.get_id());
        } else {
            // text_clr       = ImGuiWrapper::COL_ORCA; // ORCA: All plates slicing complete - Text color
            btn_texture_id = (ImTextureID) (intptr_t) (all_plates_stats_item->image_texture.get_id());
        }

        if (ImGui::ImageButton2(btn_texture_id, size, {0, 0}, {1, 1}, frame_padding, bg_col, tint_col, margin)) {
            if (all_plates_stats_item->slice_state != IMToolbarItem::SliceState::SLICE_FAILED) {
                if (m_process && !m_process->running()) {
                    // Valid results may still need loading; only slicing requires mapping.
                    const bool needs_processing = all_plates_stats_item->slice_state != IMToolbarItem::SliceState::SLICED;
                    const auto plates = plate_list.get_nonempty_plate_list();
                    const bool needs_slice = std::any_of(plates.begin(), plates.end(), [](const PartPlate* plate) {
                        return !plate->is_slice_result_valid();
                    });
                    const bool grouping_confirmed = !needs_slice ||
                        wxGetApp().plater()->sidebar().prepare_filament_nozzle_mapping_for_slice(true, true);
                    if (grouping_confirmed) {
                        for (int i = 0; i < m_sel_plate_toolbar.m_items.size(); i++) {
                            m_sel_plate_toolbar.m_items[i]->selected = false;
                        }
                        all_plates_stats_item->selected = true;

                        enable_select_plate_toolbar(false); //==>To: force update all plate thumbnails
                        enable_select_plate_toolbar(true);
                        if (needs_processing) {
                            wxGetApp().plater()->set_need_update(true);
                            if (wxGetApp().mainframe)
                                wxGetApp().mainframe->slice_plate(MainFrame::eSliceAll);
                        }
                    }
                }
            }
        }

        ImGui::PopStyleColor(3);

        ImVec2 start_pos = ImVec2(button_start_pos.x + frame_padding + margin.x, button_start_pos.y + frame_padding + margin.y);
        if (all_plates_stats_item->slice_state == IMToolbarItem::SliceState::UNSLICED) {
            ImVec2 size    = ImVec2(stats_w, stats_h);
            ImVec2 end_pos = ImVec2(start_pos.x + size.x, start_pos.y + size.y);
            ImGui::GetWindowDrawList()->AddRectFilled(start_pos, end_pos, IM_COL32(0, 0, 0, 80));
        } else if (all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICING) {
            ImVec2 size           = ImVec2(stats_w, stats_h * all_plates_stats_item->percent / 100.0f);
            ImVec2 rect_start_pos = ImVec2(start_pos.x, start_pos.y + size.y);
            ImVec2 rect_end_pos   = ImVec2(start_pos.x + stats_w, start_pos.y + stats_h);
            ImGui::GetWindowDrawList()->AddRectFilled(start_pos, rect_end_pos, IM_COL32(0, 0, 0, 10));
            ImGui::GetWindowDrawList()->AddRectFilled(rect_start_pos, rect_end_pos, IM_COL32(0, 0, 0, 80));
        } else if (all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICE_FAILED) {
            ImVec2 size    = ImVec2(stats_w, stats_h);
            ImVec2 end_pos = ImVec2(start_pos.x + size.x, start_pos.y + size.y);
            ImGui::GetWindowDrawList()->AddRectFilled(start_pos, end_pos, IM_COL32(40, 1, 1, 64));
            ImGui::GetWindowDrawList()->AddRect(start_pos, end_pos, IM_COL32(208, 27, 27, 255), 0.0f, 0, 1.0f);
        } else if (all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICED) {
            ImVec2 size    = ImVec2(stats_w, stats_h);
            ImVec2 end_pos = ImVec2(start_pos.x + size.x, start_pos.y + size.y);
            ImGui::GetWindowDrawList()->AddRectFilled(start_pos, end_pos, IM_COL32(0, 0, 0, 10));
        }

        // draw text
        GImGui->FontSize = 15.0f;
        ImGui::PushStyleColor(ImGuiCol_Text, text_clr);
        ImVec2 text_size_all   = ImGui::CalcTextSize(("All Plates"));
        ImVec2 text_size_stats = ImGui::CalcTextSize(("Stats"));
        float  total_width     = text_size_all.x + text_size_stats.x + 6.0f * f_scale; // spacer
        float  start_x         = start_pos.x + (stats_w - total_width) / 2.0f;
        float  text_offset_y   = 15.0f * f_scale;
        ImVec2 text_pos_all    = ImVec2(start_x, start_pos.y + (stats_h - text_size_all.y) * 0.5f + text_offset_y);
        ImVec2 text_pos_stats  = ImVec2(start_x + text_size_all.x + 6.0f * f_scale, text_pos_all.y);
        ImGui::RenderText(text_pos_all, ("All Plates"));
        ImGui::RenderText(text_pos_stats, ("Stats"));
        ImGui::PopStyleColor();
        ImGui::SetWindowFontScale(1.2f);
        size = orig_size;
    }

    for (int i = 0; i < m_sel_plate_toolbar.m_items.size(); i++) {
        IMToolbarItem* item = m_sel_plate_toolbar.m_items[i];

        // draw image
        ImVec2 cur = ImGui::GetCursorPos();
        cur.x += 6.0f * f_scale;
        ImGui::SetCursorPos(cur);

        ImVec2 button_start_pos = ImGui::GetCursorScreenPos();
        ImGui::PushID(i);
        ImVec2 uv0 = ImVec2(0.0f, 1.0f); // UV coordinates for lower-left
        ImVec2 uv1 = ImVec2(1.0f, 0.0f); // UV coordinates in our texture

        auto button_pos = ImGui::GetCursorPos();
        ImGui::SetCursorPos(button_pos + margin);

        ImGui::Image(item->texture_id, size, uv0, uv1, tint_col);

        ImGui::SetCursorPos(button_pos);

        // invisible button
        auto button_size = size + margin + margin + ImVec2(2 * frame_padding, 2 * frame_padding);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2.0f * f_scale);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(.0f, .0f, .0f, .0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(.0f, .0f, .0f, .0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(.0f, .0f, .0f, .0f));
        if (item->selected) {
            ImGui::PushStyleColor(ImGuiCol_Border, button_active);
        } else {
            // Translate window pos to abs pos, also account for the window scrolling
            auto hover_rect = button_pos + ImGui::GetWindowPos() - ImGui::GetCurrentWindow()->Scroll;
            if (ImGui::IsMouseHoveringRect(hover_rect, hover_rect + button_size)) {
                ImGui::PushStyleColor(ImGuiCol_Border, button_hover);
            } else {
                ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(.0f, .0f, .0f, .0f));
            }
        }
        if (ImGui::Button("##invisible_button", button_size)) {
            if (m_process && !m_process->running()) {
                // Selecting an unloaded but valid plate loads its existing G-code.
                const PartPlate* target_plate = plate_list.get_plate(i);
                const bool needs_slice = target_plate != nullptr && !target_plate->is_slice_result_valid();
                const bool grouping_confirmed = !needs_slice ||
                    wxGetApp().plater()->sidebar().prepare_filament_nozzle_mapping_for_slice(true, false, i);
                if (grouping_confirmed) {
                    all_plates_stats_item->selected = false;
                    item->selected                  = true;
                    // begin to slicing plate
                    if (needs_slice) {
                        enable_select_plate_toolbar(false); //==>To: force update all plate thumbnails
                        enable_select_plate_toolbar(true);
                        wxGetApp().plater()->set_need_update(true);
                        wxGetApp().plater()->update(true, true);
                    }
                    wxCommandEvent* evt = new wxCommandEvent(EVT_GLTOOLBAR_SELECT_SLICED_PLATE);
                    evt->SetInt(i);
                    wxQueueEvent(wxGetApp().plater(), evt);
                }
            }
        }
        ImGui::PopStyleColor(4);
        ImGui::PopStyleVar();

        ImVec2 start_pos = ImVec2(button_start_pos.x + frame_padding + margin.x, button_start_pos.y + frame_padding + margin.y);
        if (item->slice_state == IMToolbarItem::SliceState::UNSLICED) {
            ImVec2 size    = ImVec2(button_width, button_height);
            ImVec2 end_pos = ImVec2(start_pos.x + size.x, start_pos.y + size.y);
            ImGui::GetWindowDrawList()->AddRectFilled(start_pos, end_pos, IM_COL32(0, 0, 0, 80));
        } else if (item->slice_state == IMToolbarItem::SliceState::SLICING) {
            ImVec2 size           = ImVec2(button_width, button_height * item->percent / 100.0f);
            ImVec2 rect_start_pos = ImVec2(start_pos.x, start_pos.y + size.y);
            ImVec2 rect_end_pos   = ImVec2(start_pos.x + button_width, start_pos.y + button_height);
            ImGui::GetWindowDrawList()->AddRectFilled(start_pos, rect_end_pos, IM_COL32(0, 0, 0, 10));
            ImGui::GetWindowDrawList()->AddRectFilled(rect_start_pos, rect_end_pos, IM_COL32(0, 0, 0, 80));
        } else if (item->slice_state == IMToolbarItem::SliceState::SLICE_FAILED) {
            ImVec2 size    = ImVec2(button_width, button_height);
            ImVec2 end_pos = ImVec2(start_pos.x + size.x, start_pos.y + size.y);
            ImGui::GetWindowDrawList()->AddRectFilled(start_pos, end_pos, IM_COL32(40, 1, 1, 64));
            ImGui::GetWindowDrawList()->AddRect(start_pos, end_pos, IM_COL32(208, 27, 27, 255), 0.0f, 0, 1.0f);
        } else if (item->slice_state == IMToolbarItem::SliceState::SLICED) {
            ImVec2 size    = ImVec2(button_width, button_height);
            ImVec2 end_pos = ImVec2(start_pos.x + size.x, start_pos.y + size.y);
            ImGui::GetWindowDrawList()->AddRectFilled(start_pos, end_pos, IM_COL32(0, 0, 0, 10));
        }

        // draw text
        ImVec2     text_start_pos = ImVec2(start_pos.x + 10.0f, start_pos.y + 8.0f);
        auto*      draw           = ImGui::GetWindowDrawList();
        const bool is_dark        = wxGetApp().dark_mode();
        ImU32      num_col        = is_dark ? IM_COL32(255, 255, 255, 255) : IM_COL32(0, 0, 0, 255);
        draw->AddText(text_start_pos, num_col, std::to_string(i + 1).c_str());

        ImGui::PopID();
    }
    ImGui::SetWindowFontScale(1.0f);
    ImGui::PopStyleColor(8);
    ImGui::PopStyleVar(5);

    if (ImGui::IsWindowHovered() || is_hovered) {
        m_sel_plate_toolbar.is_display_scrollbar = true;
    } else {
        m_sel_plate_toolbar.is_display_scrollbar = false;
    }

    imgui.end();
    if (!m_inresize)
        m_sel_plate_toolbar.is_render_finish = true;
}

// BBS: GUI refactor: GLToolbar adjust
// when rendering, {0, 0} is at the center, {-0.5, 0.5} at the left-up
void GLCanvas3D::_try_update_selected_keyframe()
{
    if (m_canvas_type == ECanvasType::CanvasAssembleView && m_assembly_steps)
        m_assembly_steps->try_update_selected_keyframe();
}

void GLCanvas3D::_render_assembly_steps_view()
{
    if (m_canvas_type != ECanvasType::CanvasAssembleView || m_model == nullptr || m_model->objects.empty()) {
        _render_return_toolbar();
        _render_paint_toolbar();
        return;
    }
    _ensure_assembly_steps();
    m_assembly_steps->set_in_assembly_view(true);
    m_assembly_steps->set_input(wxGetApp().imgui(), m_model, &wxGetApp().plater()->get_camera(), &m_selection, &m_volumes,
                                m_gizmos.get_current_type() != GLGizmosManager::Undefined);
    m_assembly_steps->set_render_input(m_is_dark, Slic3r::resources_dir() + "/images/", get_scale());
    _render_return_toolbar();
    _render_paint_toolbar();
    const Size canvas_size = get_canvas_size();
    // The navigator publishes its actual beside-panel rect while rendering.
    // Keep that rect between frames so labels can avoid it; clear it only when hidden.
    if (!wxGetApp().show_3d_navigator() || m_assembly_steps->is_export_mode()) {
        m_assembly_steps->set_assembly_overlay_rect(
            AssemblyStepsUtils::AssemblyOverlayRect::Navigator, ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f));
    }
    m_assembly_steps->render_main(static_cast<float>(canvas_size.get_width()),
                                  static_cast<float>(canvas_size.get_height()));
}

void GLCanvas3D::_render_assemble_view_toolbar() const
{
    if (!m_assemble_view_toolbar.is_enabled() || m_canvas_type != CanvasView3D)
        return;

    const Size  cnv_size          = get_canvas_size();
    const float top               = 0.5f * static_cast<float>(cnv_size.get_height()) - 5.0f;
    const float main_toolbar_left = -0.5f * cnv_size.get_width() + get_main_toolbar_offset();
    const float left              = main_toolbar_left + m_main_toolbar.get_width();

    m_assemble_view_toolbar.set_position(top, left);
    m_assemble_view_toolbar.render(*this);
}
void GLCanvas3D::_render_return_toolbar() const
{
    if (m_assembly_steps)
        m_assembly_steps->set_assembly_overlay_rect(AssemblyStepsUtils::AssemblyOverlayRect::ReturnToolbar,
                                                   ImVec2(0, 0), ImVec2(0, 0));
    if (!m_return_toolbar.is_enabled() ||
        (m_canvas_type == ECanvasType::CanvasAssembleView && m_assembly_steps && m_assembly_steps->is_export_mode()))
        return;

    float  font_size        = ImGui::GetFontSize();
    ImVec2 real_size        = ImVec2(font_size * 4, font_size * 1.7);
    ImVec2 button_icon_size = ImVec2(font_size * 1.3, font_size * 1.3);

    ImGuiWrapper& imgui         = *wxGetApp().imgui();
    Size          cnv_size      = get_canvas_size();
    auto          canvas_w      = float(cnv_size.get_width());
    auto          canvas_h      = float(cnv_size.get_height());
    float         window_width  = real_size.x + button_icon_size.x + imgui.scaled(2.0f);
    float         window_height = button_icon_size.y + imgui.scaled(2.0f);
    float         window_pos_x  = 30.0f + (is_collapse_toolbar_on_left() ? (get_collapse_toolbar_width() + 5.f) : 0);
    float         window_pos_y  = 14.0f;

    // The Assembly Structure panel owns the top-left corner in assembly view.
    // Dock the return button immediately to its right instead of drawing both
    // independent overlays at the same fixed origin.
    if (m_canvas_type == ECanvasType::CanvasAssembleView && m_assembly_steps) {
        if (m_assembly_steps->should_show_panels()) {
            window_pos_x = (AssemblyStepsUtils::structure_panel_x + AssemblyStepsUtils::structure_panel_width + 8.0f) * get_scale();
            window_pos_y = 20.0f;
        }
    }

    imgui.set_next_window_pos(window_pos_x, window_pos_y, ImGuiCond_Always, 0, 0);
#ifdef __WINDOWS__
    imgui.set_next_window_size(window_width, window_height, ImGuiCond_Always);
#endif

    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 18.0f);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.149f, 0.180f, 0.188f, 0.3f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.149f, 0.180f, 0.188f, 0.15f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.149f, 0.180f, 0.188f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));

    imgui.begin(_L("Assembly Return"), ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground |
                                           ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse);

    if (m_assembly_steps && m_canvas_type == ECanvasType::CanvasAssembleView) {
        const ImVec2 window_pos  = ImGui::GetWindowPos();
        const ImVec2 window_size = ImGui::GetWindowSize();
        m_assembly_steps->set_assembly_overlay_rect(
            AssemblyStepsUtils::AssemblyOverlayRect::ReturnToolbar, window_pos,
            ImVec2(window_pos.x + window_size.x, window_pos.y + window_size.y));
    }

    float  button_width  = 20;
    float  button_height = 20;
    ImVec2 size          = ImVec2(button_width, button_height); // Size of the image we want to make visible
    ImVec2 uv0           = ImVec2(0.0f, 0.0f);
    ImVec2 uv1           = ImVec2(1.0f, 1.0f);

    ImVec4 bg_col   = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    ImVec4 tint_col = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
    ImVec2 margin   = ImVec2(10.0f, 5.0f);

    if (ImGui::ImageTextButton(real_size, _utf8(L("return")).c_str(), m_return_toolbar.get_return_texture_id(), button_icon_size, uv0, uv1,
                               -1, bg_col, tint_col, margin)) {
        if (m_canvas != nullptr)
            wxPostEvent(m_canvas, SimpleEvent(EVT_GLVIEWTOOLBAR_3D));
        const_cast<GLGizmosManager*>(&m_gizmos)->reset_all_states();
        wxGetApp().plater()->get_view3D_canvas3D()->get_gizmos_manager().reset_all_states();
    }
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(1);

    imgui.end();
}

void GLCanvas3D::_render_separator_toolbar_right() const
{
    if (!m_separator_toolbar.is_enabled())
        return;

    const Size  cnv_size        = get_canvas_size();
    const float gizmo_width     = m_gizmos.get_scaled_total_width();
    const float separator_width = m_separator_toolbar.get_width();
    const float top             = 0.5f * (float) cnv_size.get_height();
    // const float main_toolbar_left = -0.5f * cnv_size.get_width() + get_main_toolbar_offset();
    // const float left = main_toolbar_left + (m_main_toolbar.get_width() + gizmo_width + separator_width / 2);
    const float left = -0.5f * cnv_size.get_width() + m_main_toolbar.get_width() + gizmo_width + separator_width / 2;

    m_separator_toolbar.set_position(top, left);
    m_separator_toolbar.render(*this, GLToolbarItem::SeparatorLine);
}

void GLCanvas3D::_render_separator_toolbar_left() const
{
    if (!m_separator_toolbar.is_enabled())
        return;

    const Size  cnv_size = get_canvas_size();
    const float top      = 0.5f * (float) cnv_size.get_height();
    // const float main_toolbar_left = -0.5f * cnv_size.get_width() + get_main_toolbar_offset();
    const float left = -0.5f * cnv_size.get_width() + m_main_toolbar.get_width();

    m_separator_toolbar.set_position(top, left);
    m_separator_toolbar.render(*this, GLToolbarItem::SeparatorLine);
}

void GLCanvas3D::_render_separators() const
{
    if (!m_separator_toolbar.is_enabled() || !m_main_toolbar.is_enabled())
        return;

    int idx = 0;
    while (1) {
        Vec2f pos = m_main_toolbar.get_separator_position(idx);
        if (pos == Vec2f(FLT_MAX, FLT_MAX)) {
            break;
        } else {
            m_separator_toolbar.set_position(pos.y(), pos.x());
            m_separator_toolbar.render(*this, GLToolbarItem::SeparatorLine);
        }
        idx++;
    }
}

void GLCanvas3D::_render_collapse_toolbar() const
{
    auto&      plater              = *wxGetApp().plater();
    const auto sidebar_docking_dir = plater.get_sidebar_docking_state();
    if (sidebar_docking_dir == Sidebar::None) {
        return;
    }

    CollapseBar::GLToolbar& collapse_toolbar = plater.get_collapse_toolbar();

    const Size cnv_size = get_canvas_size();
    // Anchor the right handle beside the filament cards, even while collapsed.
    const float center = sidebar_docking_dir == Sidebar::Right ?
        0.5f * cnv_size.get_height() - std::round(113.0f * get_scale()) : 0.0f;
    const float top = center + 0.5f * collapse_toolbar.get_height();
    const float left = sidebar_docking_dir == Sidebar::Right ? 0.5f * (float) cnv_size.get_width() - (float) collapse_toolbar.get_width() :
                                                               -0.5f * (float) cnv_size.get_width();

    collapse_toolbar.set_position(top, left);
    collapse_toolbar.render(*this);
}

void GLCanvas3D::_render_process_toolbar() const
{
    auto&      plater              = *wxGetApp().plater();
    const auto sidebar_docking_dir = plater.get_sidebar_docking_state();
    ProcessBar::GLToolbar& toolbar = plater.get_process_toolbar();
    if (sidebar_docking_dir == Sidebar::None || plater.is_sidebar_collapsed() || !toolbar.is_enabled())
        return;

    if (sidebar_docking_dir == Sidebar::Right) {
        if (plater.get_current_canvas3D() != this || !m_canvas)
            return;
        auto* content = wxGetApp().params_panel()->get_parameter_content_window();
        if (!content || !content->IsShownOnScreen()) {
            toolbar.set_enabled(false);
            return;
        }

        // The visible canvas ends at the card's left edge. Follow the parameter
        // list as the filament section changes height and leave the slice buttons clear.
        const Size canvas = get_canvas_size();
        const wxPoint origin = m_canvas->ScreenToClient(content->ClientToScreen(wxPoint(0, 0)));
        const float y = std::round(origin.y * canvas.get_scale_factor());
        const float bottom = 2.0f * DispConfig().getWindowSize(DispConfig::e_wt_print, get_scale()).y + 10.0f;
        const float max_top = std::max(0.0f, canvas.get_height() - toolbar.get_height() - bottom);
        const float top = std::clamp(y, 0.0f, max_top);
        toolbar.set_position(0.5f * canvas.get_height() - top, 0.5f * canvas.get_width() - toolbar.get_width());
        _update_process_toolbar_item_icons();
        toolbar.render(*this);
        return;
    }

    wxPoint pos         = wxGetApp().params_panel()->ClientToScreen(wxPoint(0, 0));
    wxPoint sidebar_pos = plater.ClientToScreen(wxPoint(0, 0));

    int param_margin_top = 50 * get_scale();
    if ((pos.y - sidebar_pos.y) < (150 * get_scale())) {
        param_margin_top = 80 * get_scale();
    }
    int margin_top = pos.y - sidebar_pos.y + param_margin_top;

    const Size cnv_size     = get_canvas_size();
    float      view_scale   = wxGetApp().plater()->get_current_canvas3D()->get_scale();
    ImVec2     win_size     = DispConfig().getWindowSize(DispConfig::e_wt_print, view_scale);
    float      bottom_space = win_size.y * 2 + 10;

    int margin_bottom = cnv_size.get_height() - margin_top - toolbar.get_height();
    if (margin_bottom < bottom_space) {
        margin_top = cnv_size.get_height() - bottom_space - toolbar.get_height();
    }

    const float top  = 0.5f * (float) cnv_size.get_height() - margin_top;
    const float left = -0.5f * (float) cnv_size.get_width();

    toolbar.set_position(top, left);

    _update_process_toolbar_item_icons();

    toolbar.render(*this);
}

// BBS reander assemble toolbar
void GLCanvas3D::_render_paint_toolbar() const
{
    if (m_canvas_type != ECanvasType::CanvasAssembleView)
        return;
    const float canvas_w = float(get_canvas_size().get_width());
    m_assembly_toolbar_left = 0.5f * canvas_w;
    // Publish this frame's bounds before the list and navigator choose their top inset.
    const auto publish_bounds = [&](float left, float height) {
        if (!m_assembly_steps)
            return;
        if (m_assembly_steps->is_play_or_export_mode() || (!m_main_toolbar.is_enabled() && height == 0.0f)) {
            m_assembly_steps->set_gizmo_toolbar_rect(0, 0, 0, 0);
            return;
        }
        m_assembly_steps->set_gizmo_toolbar_rect(left, 5.0f,
            m_assembly_toolbar_left + m_main_toolbar.get_width(), 5.0f + std::max(height, m_main_toolbar.get_height()));
    };
    if (m_assembly_steps && (m_assembly_steps->is_play_or_export_mode() || !m_assembly_steps->is_overall_preview_mode())) {
        publish_bounds(m_assembly_toolbar_left, 0.0f);
        return;
    }
#if ENABLE_RETINA_GL
    float f_scale = m_retina_helper->get_scale_factor();
#else
    float f_scale = 1.0f;
#endif
    float em_unit = wxGetApp().em_unit() / 10.0f;

    std::vector<std::string> colors       = wxGetApp().plater()->get_extruder_colors_from_plater_config();
    const int extruder_num = static_cast<int>(colors.size());
    if (extruder_num == 0) {
        publish_bounds(m_assembly_toolbar_left, 0.0f);
        return;
    }
    PresetBundle            *preset_bundle = wxGetApp().preset_bundle;
    const size_t             num_physical = preset_bundle != nullptr ? preset_bundle->filament_presets.size() : 0;
    std::vector<std::string> filament_text_first_line;
    std::vector<std::string> filament_text_second_line;
    filament_text_first_line.reserve(extruder_num);
    filament_text_second_line.reserve(extruder_num);
    {
        for (int i = 0; i < extruder_num; ++i) {
            if (preset_bundle != nullptr && size_t(i) < num_physical) {
                const std::string &filament_name = preset_bundle->filament_presets[i];
                bool found = false;
                for (auto iter = preset_bundle->filaments.lbegin(); iter != preset_bundle->filaments.end(); ++iter) {
                    if (filament_name.compare(iter->name) == 0) {
                        std::string display_filament_type;
                        iter->config.get_filament_type(display_filament_type);
                        auto pos = display_filament_type.find(' ');
                        if (pos != std::string::npos) {
                            filament_text_first_line.push_back(display_filament_type.substr(0, pos));
                            filament_text_second_line.push_back(display_filament_type.substr(pos + 1));
                        } else {
                            filament_text_first_line.push_back(display_filament_type);
                            filament_text_second_line.push_back("");
                        }
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    filament_text_first_line.push_back("Filament");
                    filament_text_second_line.push_back(std::to_string(i + 1));
                }
            } else if (preset_bundle != nullptr) {
                const unsigned int runtime_id = unsigned(i + 1);
                const auto *mixed = preset_bundle->mixed_filaments.mixed_filament_from_id(runtime_id, num_physical);
                if (mixed != nullptr) {
                    filament_text_first_line.push_back("Mixed");
                    if (!mixed->manual_pattern.empty()) {
                        filament_text_second_line.push_back("Pattern");
                    } else {
                        filament_text_second_line.push_back(
                            "F" + std::to_string(mixed->component_a) + "+F" + std::to_string(mixed->component_b));
                    }
                } else if (const TextureMappingZone *zone =
                               preset_bundle->texture_mapping.zone_from_runtime_id(runtime_id);
                           zone != nullptr) {
                    filament_text_first_line.push_back("Texture");
                    filament_text_second_line.push_back(zone->ready_for_assignment() ?
                        texture_mapping_component_label(*zone) : "Unavailable");
                } else {
                    filament_text_first_line.push_back("Filament");
                    filament_text_second_line.push_back(std::to_string(runtime_id));
                }
            } else {
                filament_text_first_line.push_back("Filament");
                filament_text_second_line.push_back(std::to_string(i + 1));
            }
        }
    }

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    // Same compact square used by current BambuStudio and its sidebar filament swatches.
    const float paint_btn_side = std::round(20.0f * f_scale * em_unit);
    const ImVec2 button_size(paint_btn_side, paint_btn_side);
    const float window_padding = std::round(5.0f * f_scale * em_unit);
    const float spacing = std::round(6.0f * f_scale * em_unit);
    const float return_button_margin = 130.0f * em_unit * f_scale;

    const float scrollbar_size = 0.375f * button_size.x;
    // Match the Assembly parent content instead of drawing a separate white/grey strip.
    const ImVec4 window_bg = m_is_dark
        ? ImVec4(0x22 / 255.0f, 0x22 / 255.0f, 0x22 / 255.0f, 1.0f)
        : ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    const ImVec4 swatch_reference_bg = m_is_dark
        ? window_bg
        : ImGuiWrapper::to_ImVec4(DEFAULT_BG_LIGHT_COLOR);
    const ImU32 border_col = m_is_dark ? IM_COL32(207, 207, 207, 255) : IM_COL32(130, 130, 128, 255);
    constexpr float kPaintSwatchBorderDeltaE = 12.f;
    constexpr float kPaintSwatchBorderWidth  = 1.f;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(window_padding, window_padding));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(spacing, spacing));
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, scrollbar_size);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, window_bg);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, window_bg);
    const ImVec4 scrollbar_grab(0.42f, 0.42f, 0.42f, 1.00f);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, scrollbar_grab);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, scrollbar_grab);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, scrollbar_grab);

    const float scale = get_scale();
    const float gap = 8.0f * scale;
    const float left = m_assembly_steps && m_assembly_steps->get_return_toolbar_right_x() > 0.0f
        ? m_assembly_steps->get_return_toolbar_right_x() + gap : return_button_margin;
    const float tools = m_main_toolbar.is_enabled() ? m_main_toolbar.get_width() : 0.0f;
    const float right = canvas_w - gap - tools - gap;
    const float stride = button_size.x + spacing;
    const float padding = 2.0f * window_padding;
    const float available = right - left;
    const auto capacity = [&](float extent) {
        return std::max(1, int(std::floor((extent - padding + spacing) / stride)));
    };
    // Wrap at the available width. Only very tall palettes need to scroll.
    const int visible_rows = capacity(get_canvas_size().get_height() * 0.5f);
    int columns = std::min(extruder_num, capacity(available));
    const bool scroll = extruder_num > columns * visible_rows;
    if (scroll)
        columns = capacity(available - scrollbar_size);
    const int rows = std::min(visible_rows, (extruder_num + columns - 1) / columns);
    if (!scroll)
        columns = (extruder_num + rows - 1) / rows; // Balance rows instead of leaving a lone swatch.
    const float width = std::ceil(padding + columns * stride - spacing + (scroll ? scrollbar_size : 0.0f));
    const float height = std::ceil(padding + rows * stride - spacing);
    const float x = std::clamp(std::floor((canvas_w - width) * 0.5f), std::min(left, right - width), right - width);
    imgui.set_next_window_pos(x, 5.0f, ImGuiCond_Always);
    imgui.set_next_window_size(width, height, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1, 1));
    int window_flags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar;
    if (!scroll)
        window_flags |= ImGuiWindowFlags_NoScrollbar;
    imgui.begin(_L("Paint Toolbar"), window_flags);

    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    const bool disabled = !wxGetApp().plater()->can_fillcolor();
    for (int i = 0; i < extruder_num; ++i) {
        if ((i % columns) > 0)
            ImGui::SameLine();
        const bool filament_disabled = disabled ||
            !texture_mapping_id_is_assignable(preset_bundle, num_physical, unsigned(i + 1));

        ImGuiFilament::FilamentIconButtonOpts opts;
        opts.size               = button_size;
        opts.disabled           = filament_disabled;
        opts.hover_ring         = false;
        opts.fallback_hex_color = colors[i].c_str();
        if (ImGuiFilament::filament_icon_button(i, opts))
            wxPostEvent(m_canvas, IntEvent(EVT_GLTOOLBAR_FILLCOLOR, i + 1));

        const bool is_close_to_bg = ImGuiFilament::is_close_to_background(i, swatch_reference_bg, kPaintSwatchBorderDeltaE);
        if (is_close_to_bg)
            draw_list->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), border_col, 0.f, 0, kPaintSwatchBorderWidth);

        if (!filament_disabled && ImGui::IsItemHovered()) {
            wxString tooltip_text;
            if (i < (int) filament_text_first_line.size() && !filament_text_first_line[i].empty())
                tooltip_text = wxString::FromUTF8(filament_text_first_line[i]);
            if (i < (int) filament_text_second_line.size() && !filament_text_second_line[i].empty()) {
                if (!tooltip_text.empty())
                    tooltip_text += " ";
                tooltip_text += wxString::FromUTF8(filament_text_second_line[i]);
            }
            if (!tooltip_text.empty())
                tooltip_text += "\n";
            tooltip_text += _L("Shortcut Key ") + std::to_string(i + 1);
            if (is_close_to_bg) {
                tooltip_text += "\n";
                tooltip_text += _L("This border is used to distinguish it from the background");
            }
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {10.0f * f_scale, 6.0f * f_scale});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 3.0f * f_scale);
            imgui.tooltip(tooltip_text, ImGui::GetFontSize() * 20.0f);
            ImGui::PopStyleVar(2);
        }
    }

    const ImVec2 pos = ImGui::GetWindowPos();
    m_assembly_toolbar_left = pos.x + ImGui::GetWindowWidth() + gap;
    publish_bounds(pos.x, ImGui::GetWindowHeight());
    imgui.end();
    ImGui::PopStyleVar(5);
    ImGui::PopStyleColor(5);
}

// BBS
float GLCanvas3D::_show_assembly_tooltip_information() const
{
    ImGuiWrapper* imgui = wxGetApp().imgui();
    GLGizmosManager::ShortcutHelpRows rows;
    for (const auto* key : {"object_selection", "part_selection", "number_key"})
        rows.emplace_back(m_assembly_view_desc.at(std::string(key) + "_caption"), m_assembly_view_desc.at(key));
    m_gizmos.render_shortcut_help(rows);
    float same_line_x = ImGui::GetCursorPosX() + ImGui::GetItemRectSize().x * 1.8f;
    ImGui::SameLine(same_line_x);
    same_line_x += imgui->calc_text_size(std::string_view{"|"}).x + imgui->calc_text_size(std::string_view{"  "}).x;
    imgui->text_colored(ImGuiWrapper::COL_ACTIVE, "|");
    ImGui::SameLine(same_line_x);
    return same_line_x;
}

void GLCanvas3D::_render_assemble_control()
{
    if (m_canvas_type != ECanvasType::CanvasAssembleView) {
        GLVolume::explosion_ratio = m_explosion_ratio = 1.0;
        return;
    }

    if (m_assembly_steps) {
        m_assembly_steps->set_assembly_overlay_rect(
            AssemblyStepsUtils::AssemblyOverlayRect::AssembleControl, ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f));
        if (m_assembly_steps->is_play_or_export_mode())
            return;
    }

    auto* clipper = m_gizmos.m_assemble_view_data ? m_gizmos.m_assemble_view_data->model_objects_clipper() : nullptr;
    if (!clipper)
        return;

    const GLGizmosManager::EType gizmo_type = m_gizmos.get_current_type();
    if (gizmo_type == GLGizmosManager::EType::Move ||
        gizmo_type == GLGizmosManager::EType::Rotate ||
        gizmo_type == GLGizmosManager::EType::Assembly ||
        gizmo_type == GLGizmosManager::EType::Measure ||
        gizmo_type == GLGizmosManager::EType::MmuSegmentation ||
        (m_assembly_steps && m_assembly_steps->has_selected_step_node())) {
        clipper->set_position(0.0, true);
        return;
    }

    ImGuiWrapper* imgui = wxGetApp().imgui();

    ImGuiWrapper::push_toolbar_style(get_scale());

    const float canvas_w = float(get_canvas_size().get_width());
    const float canvas_h = float(get_canvas_size().get_height());

    const float text_padding = 7.0f;
    const float text_size_x  = std::max(imgui->calc_text_size(_L("Reset direction")).x + 2 * ImGui::GetStyle().FramePadding.x,
                                        std::max(imgui->calc_text_size(_L("Explosion Ratio")).x,
                                                 imgui->calc_text_size(_L("Section View")).x));
    const float slider_width = 136.0f * get_scale();
    const float value_size   = imgui->calc_text_size(std::string_view{"3.00"}).x + text_padding * 2;
    const float item_spacing = imgui->get_item_spacing().x;

    const float assemble_panel_scale = get_scale();
    const ImVec2 assemble_panel_size(763.0f * assemble_panel_scale, 48.0f * assemble_panel_scale);
    imgui->set_next_window_pos(canvas_w / 2, canvas_h - 16.0f * assemble_panel_scale,
                               ImGuiCond_Always, 0.5f, 1.0f);
    ImGui::SetNextWindowSize(assemble_panel_size, ImGuiCond_Always);
    const float assemble_panel_padding_y =
        std::max(0.0f, (assemble_panel_size.y - ImGui::GetFrameHeight()) * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(20.0f * assemble_panel_scale, assemble_panel_padding_y));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * assemble_panel_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    imgui->begin(_L("Assemble Control"),
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse);

    if (m_assembly_steps) {
        const ImVec2 window_pos  = ImGui::GetWindowPos();
        const ImVec2 window_size = ImGui::GetWindowSize();
        m_assembly_steps->set_assembly_overlay_rect(
            AssemblyStepsUtils::AssemblyOverlayRect::AssembleControl, window_pos,
            ImVec2(window_pos.x + window_size.x, window_pos.y + window_size.y));
    }

    ImGui::AlignTextToFramePadding();
    float same_line_x = _show_assembly_tooltip_information();

    {
        float clp_dist = clipper->get_position();
        if (clp_dist == 0.0f) {
            ImGui::AlignTextToFramePadding();
            imgui->text(_L("Section View"));
        } else if (imgui->button(_L("Reset direction"))) {
            wxGetApp().CallAfter([this]() {
                if (auto* current = m_gizmos.m_assemble_view_data ? m_gizmos.m_assemble_view_data->model_objects_clipper() : nullptr)
                    current->set_position(-1.0, false);
            });
        }

        same_line_x += text_size_x + item_spacing;
        ImGui::SameLine(same_line_x);
        ImGui::PushItemWidth(slider_width);
        const bool view_slider_changed =
            imgui->bbl_slider_float_style("##clp_dist", &clp_dist, 0.0f, 1.0f, "%.2f", 1.0f, true);

        same_line_x += slider_width + item_spacing;
        ImGui::SameLine(same_line_x);
        ImGui::PushItemWidth(value_size);
        const bool view_input_changed =
            ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");

        if (view_slider_changed || view_input_changed)
            clipper->set_position(clp_dist, true);

        same_line_x += value_size + item_spacing * 2.0f;
    }

    {
        const bool disable_explosion = m_assembly_steps && m_assembly_steps->has_selected_node();

        ImGui::SameLine(same_line_x);
        imgui->disabled_begin(disable_explosion);
        imgui->text(_L("Explosion Ratio"));

        same_line_x += imgui->calc_text_size(_L("Explosion Ratio")).x + item_spacing;
        ImGui::SameLine(same_line_x);
        ImGui::PushItemWidth(slider_width);
        imgui->bbl_slider_float_style("##ratio_slider", &m_explosion_ratio, 1.0f, 3.0f, "%1.2f");

        same_line_x += slider_width + item_spacing;
        ImGui::SameLine(same_line_x);
        ImGui::PushItemWidth(value_size);
        ImGui::BBLDragFloat("##ratio_input", &m_explosion_ratio, 0.1f, 1.0f, 3.0f, "%1.2f");
        imgui->disabled_end();

        same_line_x += value_size + item_spacing * 2.0f;
    }

    {
        const std::vector<std::string> modes = {_u8L("Object"), _u8L("Part")};
        int selection_idx = m_selection.get_mode() == Selection::Instance ? 0 : 1;
        const std::string label = _u8L("Selection Mode") + ":";

        float max_text_width = 0.0f;
        for (const std::string& mode : modes)
            max_text_width = std::max(max_text_width, imgui->calc_text_size(mode).x);

        const float arrow_size          = ImGui::GetFrameHeight();
        const float combo_visible_width = arrow_size + max_text_width + 2.0f * ImGui::GetStyle().FramePadding.x;
        const float combo_item_width    = combo_visible_width + 2.0f * arrow_size;

        ImGui::SameLine(same_line_x);
        ImGui::AlignTextToFramePadding();
        imgui->text(label);

        same_line_x = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + imgui->calc_text_size(std::string_view{" "}).x;
        ImGui::SameLine(same_line_x);
        ImGui::SetNextItemWidth(combo_item_width);

        int selection_out = selection_idx;
        ImGuiWrapper::push_combo_style(get_scale());
        if (ImGui::BBLBeginCombo("##assembly_selection_mode", modes[selection_idx].c_str(), 0)) {
            for (int index = 0; index < int(modes.size()); ++index) {
                ImGui::PushID(index);
                if (ImGui::Selectable("", index == selection_idx))
                    selection_out = index;
                ImGui::SameLine();
                ImGui::TextUnformatted(modes[index].c_str());
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        ImGuiWrapper::pop_combo_style();

        if (selection_out != selection_idx) {
            if (selection_out == 0)
                m_selection.unlock_volume_selection_mode();

            const Selection::EMode mode = selection_out == 1 ? Selection::Volume : Selection::Instance;
            m_selection.set_volume_selection_mode(mode);
            m_selection.set_mode(mode);

            if (selection_out == 1)
                m_selection.lock_volume_selection_mode();
        }
    }

    imgui->end();
    ImGui::PopStyleVar(3);

    ImGuiWrapper::pop_toolbar_style();

    // BBS check ratio changed
    if (m_explosion_ratio != GLVolume::explosion_ratio) {
        for (GLVolume* volume : m_volumes.volumes)
            volume->set_bounding_boxes_as_dirty();
        GLVolume::explosion_ratio = m_explosion_ratio;
    }
}void GLCanvas3D::_render_assemble_info() const
{
    if (m_canvas_type != ECanvasType::CanvasAssembleView) {
        return;
    }

    if (m_selection.is_empty()) {
        return;
    }

    ImGuiWrapper* imgui       = wxGetApp().imgui();
    auto          canvas_w    = float(get_canvas_size().get_width());
    auto          canvas_h    = float(get_canvas_size().get_height());
    float         space_size  = imgui->get_style_scaling() * 8.0f;
    float         caption_max = imgui->calc_text_size(_L("Total Volume:")).x + 3 * space_size;
    char          buf[3][64];

    ImGuiIO& io        = ImGui::GetIO();
    ImFont*  font      = io.Fonts->Fonts[0];
    float    origScale = font->Scale;
    font->Scale        = 1.2;
    ImGui::PushFont(font);
    ImGui::PopFont();
    float margin = 10.0f * get_scale();
    imgui->set_next_window_pos(margin, canvas_h - margin, ImGuiCond_Always, 0.0f, 1.0f);
    ImGuiWrapper::push_common_window_style(get_scale()); // ORCA use window style for popups with title
    imgui->begin(_L("Assembly Info"),
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);
    font->Scale = origScale;
    ImGui::PushFont(font);
    ImGui::PopFont();

    double size0 = m_selection.get_bounding_box().size()(0);
    double size1 = m_selection.get_bounding_box().size()(1);
    double size2 = m_selection.get_bounding_box().size()(2);
    if (!m_selection.is_empty()) {
        ImGui::Text(_L("Volume:").ToUTF8());
        ImGui::SameLine(caption_max);
        ImGui::Text("%.2f", size0 * size1 * size2);
        ImGui::Text(_L("Size:").ToUTF8());
        ImGui::SameLine(caption_max);
        ImGui::Text("%.2f x %.2f x %.2f", size0, size1, size2);
    }
    imgui->end();
    ImGuiWrapper::pop_common_window_style();
}

#if ENABLE_SHOW_CAMERA_TARGET
void GLCanvas3D::_render_camera_target()
{
    static const float half_length = 5.0f;

    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glLineWidth(2.0f));
    const Vec3f& target         = wxGetApp().plater()->get_camera().get_target().cast<float>();
    bool         target_changed = !m_camera_target.target.isApprox(target.cast<double>());
    m_camera_target.target      = target.cast<double>();

    for (int i = 0; i < 3; ++i) {
        if (!m_camera_target.axis[i].is_initialized() || target_changed) {
            m_camera_target.axis[i].reset();

            GLModel::Geometry init_data;
            init_data.format = {GLModel::Geometry::EPrimitiveType::Lines, GLModel::Geometry::EVertexLayout::P3,
                                GLModel::Geometry::EIndexType::USHORT};
            init_data.color  = (i == X) ? ColorRGBA::X() : ((i == Y) ? ColorRGBA::Y() : ColorRGBA::Z());
            init_data.reserve_vertices(2);
            init_data.reserve_indices(2);

            // vertices
            if (i == X) {
                init_data.add_vertex(Vec3f(target.x() - half_length, target.y(), target.z()));
                init_data.add_vertex(Vec3f(target.x() + half_length, target.y(), target.z()));
            } else if (i == Y) {
                init_data.add_vertex(Vec3f(target.x(), target.y() - half_length, target.z()));
                init_data.add_vertex(Vec3f(target.x(), target.y() + half_length, target.z()));
            } else {
                init_data.add_vertex(Vec3f(target.x(), target.y(), target.z() - half_length));
                init_data.add_vertex(Vec3f(target.x(), target.y(), target.z() + half_length));
            }

            // indices
            init_data.add_line(0, 1);

            m_camera_target.axis[i].init_from(std::move(init_data));
        }
    }

    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader != nullptr) {
        shader->start_using();
        const Camera& camera = wxGetApp().plater()->get_camera();
        shader->set_uniform("view_model_matrix", camera.get_view_matrix());
        shader->set_uniform("projection_matrix", camera.get_projection_matrix());
        for (int i = 0; i < 3; ++i) {
            m_camera_target.axis[i].render();
        }
        shader->stop_using();
    }
}
#endif // ENABLE_SHOW_CAMERA_TARGET

void GLCanvas3D::_render_selection_sidebar_hints() { m_selection.render_sidebar_hints(m_sidebar_field, m_gizmos.get_uniform_scaling()); }

void GLCanvas3D::_update_volumes_hover_state()
{
    for (GLVolume* v : m_volumes.volumes) {
        v->hover = GLVolume::HS_None;
    }

    if (m_hover_volume_idxs.empty())
        return;

    bool ctrl_pressed  = wxGetKeyState(WXK_CONTROL); // additive select/deselect
    bool shift_pressed = wxGetKeyState(WXK_SHIFT);   // select by rectangle
    bool alt_pressed   = wxGetKeyState(WXK_ALT);     // deselect by rectangle

    if (alt_pressed && (shift_pressed || ctrl_pressed)) {
        // illegal combinations of keys
        m_hover_volume_idxs.clear();
        return;
    }

    bool selection_modifiers_only = m_selection.is_empty() || m_selection.is_any_modifier();

    bool hover_modifiers_only = true;
    for (int i : m_hover_volume_idxs) {
        if (!m_volumes.volumes[i]->is_modifier) {
            hover_modifiers_only = false;
            break;
        }
    }

    std::set<std::pair<int, int>> hover_instances;
    for (int i : m_hover_volume_idxs) {
        const GLVolume& v = *m_volumes.volumes[i];
        hover_instances.insert(std::make_pair(v.object_idx(), v.instance_idx()));
    }

    bool hover_from_single_instance = hover_instances.size() == 1;

    if (hover_modifiers_only && !hover_from_single_instance) {
        // do not allow to select volumes from different instances
        m_hover_volume_idxs.clear();
        return;
    }

    for (int i : m_hover_volume_idxs) {
        GLVolume& volume = *m_volumes.volumes[i];
        if (volume.hover != GLVolume::HS_None)
            continue;

        bool deselect = volume.selected && ((ctrl_pressed && !shift_pressed) || alt_pressed);
        // (volume->is_modifier && !selection_modifiers_only && !is_ctrl_pressed) -> allows hovering on selected modifiers belonging to
        // selection of type Instance
        bool select = (!volume.selected || (volume.is_modifier && !selection_modifiers_only && !ctrl_pressed)) && !alt_pressed;

        if (select || deselect) {
            bool as_volume = volume.is_modifier && hover_from_single_instance && !ctrl_pressed &&
                             ((!deselect) || (deselect && !m_selection.is_single_full_instance() &&
                                              (volume.object_idx() == m_selection.get_object_idx()) &&
                                              (volume.instance_idx() == m_selection.get_instance_idx())));

            if (as_volume)
                volume.hover = deselect ? GLVolume::HS_Deselect : GLVolume::HS_Select;
            else {
                int object_idx   = volume.object_idx();
                int instance_idx = volume.instance_idx();

                for (GLVolume* v : m_volumes.volumes) {
                    if (v->object_idx() == object_idx && v->instance_idx() == instance_idx)
                        v->hover = deselect ? GLVolume::HS_Deselect : GLVolume::HS_Select;
                }
            }
        } else if (volume.selected)
            volume.hover = GLVolume::HS_Hover;
    }
}

void GLCanvas3D::_perform_layer_editing_action(wxMouseEvent* evt)
{
    int object_idx_selected = m_layers_editing.last_object_id;
    if (object_idx_selected == -1)
        return;

    // A volume is selected. Test, whether hovering over a layer thickness bar.
    if (evt != nullptr) {
        const Rect& rect             = LayersEditing::get_bar_rect_screen(*this);
        float       b                = rect.get_bottom();
        m_layers_editing.last_z      = m_layers_editing.object_max_z() * (b - evt->GetY() - 1.0f) / (b - rect.get_top());
        m_layers_editing.last_action = evt->ShiftDown() ?
                                           (evt->RightIsDown() ? LAYER_HEIGHT_EDIT_ACTION_SMOOTH : LAYER_HEIGHT_EDIT_ACTION_REDUCE) :
                                           (evt->RightIsDown() ? LAYER_HEIGHT_EDIT_ACTION_INCREASE : LAYER_HEIGHT_EDIT_ACTION_DECREASE);
    }

    m_layers_editing.adjust_layer_height_profile();
    _refresh_if_shown_on_screen();

    // Automatic action on mouse down with the same coordinate.
    _start_timer();
}

Vec3d GLCanvas3D::_mouse_to_3d(const Point& mouse_pos, float* z)
{
    if (m_canvas == nullptr)
        return Vec3d(DBL_MAX, DBL_MAX, DBL_MAX);

    if (z == nullptr) {
        const SceneRaycaster::HitResult hit = m_scene_raycaster.hit(mouse_pos.cast<double>(), wxGetApp().plater()->get_camera(), nullptr);
        return hit.is_valid() ? hit.position.cast<double>() : _mouse_to_bed_3d(mouse_pos);
    } else {
        const Camera& camera = wxGetApp().plater()->get_camera();
        const Vec4i32 viewport(camera.get_viewport().data());
        Vec3d         out;
        igl::unproject(Vec3d(mouse_pos.x(), viewport[3] - mouse_pos.y(), *z), camera.get_view_matrix().matrix(),
                       camera.get_projection_matrix().matrix(), viewport, out);
        return out;
    }
}

Vec3d GLCanvas3D::_mouse_to_bed_3d(const Point& mouse_pos) { return mouse_ray(mouse_pos).intersect_plane(0.0); }

void GLCanvas3D::_start_timer() { m_timer.Start(100, wxTIMER_CONTINUOUS); }

void GLCanvas3D::_stop_timer() { m_timer.Stop(); }

void GLCanvas3D::_load_print_toolpaths(const BuildVolume& build_volume)
{
    const Print* print = this->fff_print();
    if (print == nullptr)
        return;

    if (!print->is_step_done(psSkirtBrim))
        return;

    if (!print->has_skirt() && !print->has_brim())
        return;

    const ColorRGBA color = ColorRGBA::GREENISH();

    // number of skirt layers
    size_t total_layer_count = 0;
    for (const PrintObject* print_object : print->objects()) {
        total_layer_count = std::max(total_layer_count, print_object->total_layer_count());
    }
    size_t skirt_height = print->has_infinite_skirt() ? total_layer_count :
                                                        std::min<size_t>(print->config().skirt_height.value, total_layer_count);
    if (skirt_height == 0 && print->has_brim())
        skirt_height = 1;

    // Get first skirt_height layers.
    // FIXME This code is fishy. It may not work for multiple objects with different layering due to variable layer height feature.
    // This is not critical as this is just an initial preview.
    const PrintObject* highest_object = *std::max_element(print->objects().begin(), print->objects().end(),
                                                          [](auto l, auto r) { return l->layers().size() < r->layers().size(); });
    std::vector<float> print_zs;
    print_zs.reserve(skirt_height * 2);
    for (size_t i = 0; i < std::min(skirt_height, highest_object->layers().size()); ++i)
        print_zs.emplace_back(float(highest_object->layers()[i]->print_z));
    // Only add skirt for the raft layers.
    for (size_t i = 0;
         i < std::min(skirt_height, std::min(highest_object->slicing_parameters().raft_layers(), highest_object->support_layers().size()));
         ++i)
        print_zs.emplace_back(float(highest_object->support_layers()[i]->print_z));
    sort_remove_duplicates(print_zs);
    skirt_height = std::min(skirt_height, print_zs.size());
    print_zs.erase(print_zs.begin() + skirt_height, print_zs.end());

    GLVolume*         volume = m_volumes.new_toolpath_volume(color);
    GLModel::Geometry init_data;
    init_data.format = {GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3};
    for (size_t i = 0; i < skirt_height; ++i) {
        volume->print_zs.emplace_back(print_zs[i]);
        volume->offsets.emplace_back(init_data.indices_count());
        // BBS: usage of m_brim are deleted
        _3DScene::extrusionentity_to_verts(print->skirt(), print_zs[i], Point(0, 0), init_data);
        // Ensure that no volume grows over the limits. If the volume is too large, allocate a new one.
        if (init_data.vertices_size_bytes() > MAX_VERTEX_BUFFER_SIZE) {
            volume->model.init_from(std::move(init_data));
            GLVolume& vol = *volume;
            volume        = m_volumes.new_toolpath_volume(vol.color);
        }
    }
    volume->model.init_from(std::move(init_data));
    volume->is_outside = !contains(build_volume, volume->model);
}

void GLCanvas3D::_load_print_object_toolpaths(const PrintObject&                    print_object,
                                              const BuildVolume&                    build_volume,
                                              const std::vector<std::string>&       str_tool_colors,
                                              const std::vector<CustomGCode::Item>& color_print_values)
{
    std::vector<ColorRGBA> tool_colors;
    decode_colors(str_tool_colors, tool_colors);

    struct Ctxt
    {
        const PrintInstances*                 shifted_copies;
        std::vector<const Layer*>             layers;
        bool                                  has_perimeters;
        bool                                  has_infill;
        bool                                  has_support;
        const std::vector<ColorRGBA>*         tool_colors;
        bool                                  is_single_material_print;
        int                                   filaments_cnt;
        const std::vector<CustomGCode::Item>* color_print_values;

        static ColorRGBA color_perimeters() { return ColorRGBA::YELLOW(); }
        static ColorRGBA color_infill() { return ColorRGBA::REDISH(); }
        static ColorRGBA color_support() { return ColorRGBA::GREENISH(); }
        static ColorRGBA color_pause_or_custom_code() { return ColorRGBA::GRAY(); }

        // For cloring by a tool, return a parsed color.
        bool             color_by_tool() const { return tool_colors != nullptr; }
        size_t           number_tools() const { return color_by_tool() ? tool_colors->size() : 0; }
        const ColorRGBA& color_tool(size_t tool) const { return (*tool_colors)[tool]; }

        // For coloring by a color_print(M600), return a parsed color.
        bool         color_by_color_print() const { return color_print_values != nullptr; }
        const size_t color_print_color_idx_by_layer_idx(const size_t layer_idx) const
        {
            const CustomGCode::Item value{layers[layer_idx]->print_z + EPSILON, CustomGCode::Custom, 0, ""};
            auto                    it = std::lower_bound(color_print_values->begin(), color_print_values->end(), value);
            return (it - color_print_values->begin()) % number_tools();
        }

        const size_t color_print_color_idx_by_layer_idx_and_extruder(const size_t layer_idx, const int extruder) const
        {
            const coordf_t print_z = layers[layer_idx]->print_z;

            auto it = std::find_if(color_print_values->begin(), color_print_values->end(),
                                   [print_z](const CustomGCode::Item& code) { return fabs(code.print_z - print_z) < EPSILON; });
            if (it != color_print_values->end()) {
                CustomGCode::Type type = it->type;
                // pause print or custom Gcode
                if (type == CustomGCode::PausePrint || (type != CustomGCode::ColorChange && type != CustomGCode::ToolChange))
                    return number_tools() - 1; // last color item is a gray color for pause print or custom G-code

                // change tool (extruder)
                if (type == CustomGCode::ToolChange)
                    return get_color_idx_for_tool_change(it, extruder);
                // change color for current extruder
                if (type == CustomGCode::ColorChange) {
                    int color_idx = get_color_idx_for_color_change(it, extruder);
                    if (color_idx >= 0)
                        return color_idx;
                }
            }

            const CustomGCode::Item value{print_z + EPSILON, CustomGCode::Custom, 0, ""};
            it = std::lower_bound(color_print_values->begin(), color_print_values->end(), value);
            while (it != color_print_values->begin()) {
                --it;
                // change color for current extruder
                if (it->type == CustomGCode::ColorChange) {
                    int color_idx = get_color_idx_for_color_change(it, extruder);
                    if (color_idx >= 0)
                        return color_idx;
                }
                // change tool (extruder)
                if (it->type == CustomGCode::ToolChange)
                    return get_color_idx_for_tool_change(it, extruder);
            }

            return std::min<int>(filaments_cnt - 1, std::max<int>(extruder - 1, 0));
            ;
        }

    private:
        int get_m600_color_idx(std::vector<CustomGCode::Item>::const_iterator it) const
        {
            int shift = 0;
            while (it != color_print_values->begin()) {
                --it;
                if (it->type == CustomGCode::ColorChange)
                    shift++;
            }
            return filaments_cnt + shift;
        }

        int get_color_idx_for_tool_change(std::vector<CustomGCode::Item>::const_iterator it, const int extruder) const
        {
            const int current_extruder = it->extruder == 0 ? extruder : it->extruder;
            if (number_tools() == size_t(filaments_cnt + 1)) // there is no one "M600"
                return std::min<int>(filaments_cnt - 1, std::max<int>(current_extruder - 1, 0));

            auto it_n = it;
            while (it_n != color_print_values->begin()) {
                --it_n;
                if (it_n->type == CustomGCode::ColorChange && it_n->extruder == current_extruder)
                    return get_m600_color_idx(it_n);
            }

            return std::min<int>(filaments_cnt - 1, std::max<int>(current_extruder - 1, 0));
        }

        int get_color_idx_for_color_change(std::vector<CustomGCode::Item>::const_iterator it, const int extruder) const
        {
            if (filaments_cnt == 1)
                return get_m600_color_idx(it);

            auto it_n           = it;
            bool is_tool_change = false;
            while (it_n != color_print_values->begin()) {
                --it_n;
                if (it_n->type == CustomGCode::ToolChange) {
                    is_tool_change = true;
                    if (it_n->extruder == it->extruder || (it_n->extruder == 0 && it->extruder == extruder))
                        return get_m600_color_idx(it);
                    break;
                }
            }
            if (!is_tool_change && it->extruder == extruder)
                return get_m600_color_idx(it);

            return -1;
        }

    } ctxt;

    ctxt.has_perimeters           = print_object.is_step_done(posPerimeters);
    ctxt.has_infill               = print_object.is_step_done(posInfill);
    ctxt.has_support              = print_object.is_step_done(posSupportMaterial);
    ctxt.tool_colors              = tool_colors.empty() ? nullptr : &tool_colors;
    ctxt.color_print_values       = color_print_values.empty() ? nullptr : &color_print_values;
    ctxt.is_single_material_print = this->fff_print()->extruders().size() == 1;
    ctxt.filaments_cnt            = wxGetApp().filaments_cnt();

    ctxt.shifted_copies = &print_object.instances();

    // order layers by print_z
    {
        size_t nlayers = 0;
        if (ctxt.has_perimeters || ctxt.has_infill)
            nlayers = print_object.layers().size();
        if (ctxt.has_support)
            nlayers += print_object.support_layers().size();
        ctxt.layers.reserve(nlayers);
    }
    if (ctxt.has_perimeters || ctxt.has_infill)
        for (const Layer* layer : print_object.layers())
            ctxt.layers.emplace_back(layer);
    if (ctxt.has_support)
        for (const Layer* layer : print_object.support_layers())
            ctxt.layers.emplace_back(layer);
    std::sort(ctxt.layers.begin(), ctxt.layers.end(), [](const Layer* l1, const Layer* l2) { return l1->print_z < l2->print_z; });

    // Maximum size of an allocation block: 32MB / sizeof(float)
    BOOST_LOG_TRIVIAL(debug) << "Loading print object toolpaths in parallel - start" << m_volumes.log_memory_info() << log_memory_info();

    const bool is_selected_separate_extruder = m_selected_extruder > 0 && ctxt.color_by_color_print();
    const MixedFilamentManager &mixed_mgr = print_object.print()->mixed_filament_manager();
    const size_t num_physical_filaments = print_object.print()->config().filament_diameter.size();

    // FIXME Improve the heuristics for a grain size.
    size_t          grain_size = std::max(ctxt.layers.size() / 16, size_t(1));
    tbb::spin_mutex new_volume_mutex;
    auto            new_volume = [this, &new_volume_mutex](const ColorRGBA& color) {
        // Allocate the volume before locking.
        GLVolume* volume          = new GLVolume(color);
        volume->is_extrusion_path = true;
        // to prevent sending data to gpu (in the main thread) while
        // editing the model geometry
        volume->model.disable_render();
        tbb::spin_mutex::scoped_lock lock;
        // Lock by ROII, so if the emplace_back() fails, the lock will be released.
        lock.acquire(new_volume_mutex);
        m_volumes.volumes.emplace_back(volume);
        lock.release();
        return volume;
    };
    const size_t volumes_cnt_initial = m_volumes.volumes.size();
    tbb::parallel_for(tbb::blocked_range<size_t>(0, ctxt.layers.size(), grain_size), [&ctxt, &new_volume, is_selected_separate_extruder,
                                                                                      &mixed_mgr, num_physical_filaments,
                                                                                      this](const tbb::blocked_range<size_t>& range) {
        GLVolumePtrs                   vols;
        std::vector<GLModel::Geometry> geometries;
        auto mixed_inner_wall_uses = [&mixed_mgr, num_physical_filaments](unsigned int filament_id,
                                                                           unsigned int physical_id) {
            const MixedFilament *mixed = mixed_mgr.mixed_filament_from_id(filament_id, num_physical_filaments);
            return mixed != nullptr && std::find(mixed->inner_wall_filaments.begin(),
                                                  mixed->inner_wall_filaments.end(),
                                                  physical_id) != mixed->inner_wall_filaments.end();
        };
        auto inner_wall_index_for = [](const ExtrusionEntityCollection &collection) {
            if (collection.inset_idx > 0)
                return size_t(collection.inset_idx - 1);
            for (const ExtrusionEntity *wall : collection.entities)
                if (wall != nullptr && is_inner_wall_extrusion(*wall) && wall->inset_idx > 0)
                    return size_t(wall->inset_idx - 1);
            return size_t(0);
        };
        auto inner_wall_filament_for = [&mixed_mgr, num_physical_filaments, &inner_wall_index_for](
                                           unsigned int configured, const ExtrusionEntityCollection &collection) {
            return mixed_mgr.resolve_inner_wall_filament(
                configured, num_physical_filaments, inner_wall_index_for(collection));
        };
        auto select_geometry = [&ctxt, &geometries](size_t layer_idx, int extruder, int feature) -> GLModel::Geometry& {
            return geometries[ctxt.color_by_color_print() ? ctxt.color_print_color_idx_by_layer_idx_and_extruder(layer_idx, extruder) :
                              ctxt.color_by_tool()        ? std::min<int>(ctxt.number_tools() - 1, std::max<int>(extruder - 1, 0)) :
                                                            feature];
        };
        if (ctxt.color_by_color_print() || ctxt.color_by_tool()) {
            for (size_t i = 0; i < ctxt.number_tools(); ++i) {
                vols.emplace_back(new_volume(ctxt.color_tool(i)));
                geometries.emplace_back(GLModel::Geometry());
            }
        } else {
            vols       = {new_volume(ctxt.color_perimeters()), new_volume(ctxt.color_infill()), new_volume(ctxt.color_support())};
            geometries = {GLModel::Geometry(), GLModel::Geometry(), GLModel::Geometry()};
        }

        assert(vols.size() == geometries.size());
        for (GLModel::Geometry& g : geometries) {
            g.format = {GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3};
        }
        for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++idx_layer) {
            const Layer* layer = ctxt.layers[idx_layer];

            if (is_selected_separate_extruder) {
                bool at_least_one_has_correct_extruder = false;
                for (const LayerRegion* layerm : layer->regions()) {
                    if (layerm->slices.surfaces.empty())
                        continue;
                    const PrintRegionConfig& cfg = layerm->region().config();
                    if (cfg.wall_filament.value == m_selected_extruder ||
                        mixed_inner_wall_uses(cfg.wall_filament.value, m_selected_extruder) ||
                        cfg.sparse_infill_filament.value == m_selected_extruder ||
                        cfg.solid_infill_filament.value == m_selected_extruder) {
                        at_least_one_has_correct_extruder = true;
                        break;
                    }
                }
                if (!at_least_one_has_correct_extruder)
                    continue;
            }

            for (size_t i = 0; i < vols.size(); ++i) {
                GLVolume* vol = vols[i];
                if (vol->print_zs.empty() || vol->print_zs.back() != layer->print_z) {
                    vol->print_zs.emplace_back(layer->print_z);
                    vol->offsets.emplace_back(geometries[i].indices_count());
                }
            }

            for (const PrintInstance& instance : *ctxt.shifted_copies) {
                const Point& copy = instance.shift;
                for (const LayerRegion* layerm : layer->regions()) {
                    if (is_selected_separate_extruder) {
                        const PrintRegionConfig& cfg = layerm->region().config();
                        if (cfg.wall_filament.value != m_selected_extruder &&
                            !mixed_inner_wall_uses(cfg.wall_filament.value, m_selected_extruder) &&
                            cfg.sparse_infill_filament.value != m_selected_extruder &&
                            cfg.solid_infill_filament.value != m_selected_extruder)
                            continue;
                    }
                    if (ctxt.has_perimeters) {
                        const PrintRegionConfig &cfg = layerm->region().config();
                        for (const ExtrusionEntity *entity : layerm->perimeters.entities) {
                            const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(entity);
                            if (collection == nullptr || collection->entities.empty())
                                continue;
                            const bool only_inner_walls = std::all_of(
                                collection->entities.begin(), collection->entities.end(),
                                [](const ExtrusionEntity *wall) { return is_inner_wall_extrusion(*wall); });
                            const unsigned int filament = only_inner_walls ?
                                inner_wall_filament_for(cfg.wall_filament.value, *collection) :
                                unsigned(cfg.wall_filament.value);
                            _3DScene::extrusionentity_to_verts(*collection, float(layer->print_z), copy,
                                select_geometry(idx_layer, filament, 0));
                        }
                    }
                    if (ctxt.has_infill) {
                        for (const ExtrusionEntity* ee : layerm->fills.entities) {
                            // fill represents infill extrusions of a single island.
                            const auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(ee);
                            if (!fill->entities.empty())
                                _3DScene::extrusionentity_to_verts(*fill, float(layer->print_z), copy,
                                                                   select_geometry(idx_layer,
                                                                                   is_solid_infill(fill->entities.front()->role()) ?
                                                                                       layerm->region().config().solid_infill_filament :
                                                                                       layerm->region().config().sparse_infill_filament,
                                                                                   1));
                        }
                    }
                }
                if (ctxt.has_support) {
                    const SupportLayer* support_layer = dynamic_cast<const SupportLayer*>(layer);
                    if (support_layer) {
                        for (const ExtrusionEntity* extrusion_entity : support_layer->support_fills.entities)
                            _3DScene::extrusionentity_to_verts(extrusion_entity, float(layer->print_z), copy,
                                                               select_geometry(idx_layer,
                                                                               (extrusion_entity->role() == erSupportMaterial ||
                                                                                extrusion_entity->role() == erSupportTransition) ?
                                                                                   support_layer->object()->config().support_filament :
                                                                                   support_layer->object()
                                                                                       ->config()
                                                                                       .support_interface_filament,
                                                                               2));
                    }
                }
            }
            // Ensure that no volume grows over the limits. If the volume is too large, allocate a new one.
            for (size_t i = 0; i < vols.size(); ++i) {
                GLVolume& vol = *vols[i];
                if (geometries[i].vertices_size_bytes() > MAX_VERTEX_BUFFER_SIZE) {
                    vol.model.init_from(std::move(geometries[i]));
                    vols[i] = new_volume(vol.color);
                }
            }
        }
        for (size_t i = 0; i < vols.size(); ++i) {
            if (!geometries[i].is_empty())
                vols[i]->model.init_from(std::move(geometries[i]));
        }
    });

    BOOST_LOG_TRIVIAL(debug) << "Loading print object toolpaths in parallel - finalizing results" << m_volumes.log_memory_info()
                             << log_memory_info();
    // Remove empty volumes from the newly added volumes.
    {
        for (auto ptr_it = m_volumes.volumes.begin() + volumes_cnt_initial; ptr_it != m_volumes.volumes.end(); ++ptr_it)
            if ((*ptr_it)->empty()) {
                delete *ptr_it;
                *ptr_it = nullptr;
            }
        m_volumes.volumes.erase(std::remove(m_volumes.volumes.begin() + volumes_cnt_initial, m_volumes.volumes.end(), nullptr),
                                m_volumes.volumes.end());
    }
    for (size_t i = volumes_cnt_initial; i < m_volumes.volumes.size(); ++i) {
        GLVolume* v   = m_volumes.volumes[i];
        v->is_outside = !contains(build_volume, v->model);
        // We are done editinig the model, now it can be sent to gpu
        v->model.enable_render();
    }

    BOOST_LOG_TRIVIAL(debug) << "Loading print object toolpaths in parallel - end" << m_volumes.log_memory_info() << log_memory_info();
}

void GLCanvas3D::_load_wipe_tower_toolpaths(const BuildVolume& build_volume, const std::vector<std::string>& str_tool_colors)
{
    const Print* print = this->fff_print();
    if (print == nullptr || print->wipe_tower_data().tool_changes.empty())
        return;

    if (!print->is_step_done(psWipeTower))
        return;

    std::vector<ColorRGBA> tool_colors;
    decode_colors(str_tool_colors, tool_colors);

    struct Ctxt
    {
        const Print*                  print;
        const std::vector<ColorRGBA>* tool_colors;
        Vec2f                         wipe_tower_pos;
        float                         wipe_tower_angle;

        static ColorRGBA color_support() { return ColorRGBA::GREENISH(); }

        // For cloring by a tool, return a parsed color.
        bool             color_by_tool() const { return tool_colors != nullptr; }
        size_t           number_tools() const { return this->color_by_tool() ? tool_colors->size() : 0; }
        const ColorRGBA& color_tool(size_t tool) const { return (*tool_colors)[tool]; }
        int              volume_idx(int tool, int feature) const
        {
            return this->color_by_tool() ? std::min<int>(this->number_tools() - 1, std::max<int>(tool, 0)) : feature;
        }

        const std::vector<WipeTower::ToolChangeResult>& tool_change(size_t idx)
        {
            const auto& tool_changes = print->wipe_tower_data().tool_changes;
            return priming.empty() ? ((idx == tool_changes.size()) ? final : tool_changes[idx]) :
                                     ((idx == 0)                       ? priming :
                                      (idx == tool_changes.size() + 1) ? final :
                                                                         tool_changes[idx - 1]);
        }
        std::vector<WipeTower::ToolChangeResult> priming;
        std::vector<WipeTower::ToolChangeResult> final;
    } ctxt;

    ctxt.print       = print;
    ctxt.tool_colors = tool_colors.empty() ? nullptr : &tool_colors;
    const bool enable_all_extruder_priming = false;
    if (enable_all_extruder_priming && print->wipe_tower_data().priming)
        for (int i = 0; i < (int) print->wipe_tower_data().priming.get()->size(); ++i)
            ctxt.priming.emplace_back(print->wipe_tower_data().priming.get()->at(i));
    if (print->wipe_tower_data().final_purge)
        ctxt.final.emplace_back(*print->wipe_tower_data().final_purge.get());

    ctxt.wipe_tower_angle = ctxt.print->config().wipe_tower_rotation_angle.value / 180.f * PI;

    // BBS: add partplate logic
    int    plate_idx    = print->get_plate_index();
    Vec3d  plate_origin = print->get_plate_origin();
    double wipe_tower_x = ctxt.print->config().wipe_tower_x.get_at(plate_idx) + plate_origin(0);
    double wipe_tower_y = ctxt.print->config().wipe_tower_y.get_at(plate_idx) + plate_origin(1);
    ctxt.wipe_tower_pos = Vec2f(wipe_tower_x, wipe_tower_y);

    BOOST_LOG_TRIVIAL(debug) << "Loading wipe tower toolpaths in parallel - start" << m_volumes.log_memory_info() << log_memory_info();

    // FIXME Improve the heuristics for a grain size.
    size_t          n_items    = print->wipe_tower_data().tool_changes.size() + (ctxt.priming.empty() ? 0 : 1);
    size_t          grain_size = std::max(n_items / 128, size_t(1));
    tbb::spin_mutex new_volume_mutex;
    auto            new_volume = [this, &new_volume_mutex](const ColorRGBA& color) {
        auto* volume              = new GLVolume(color);
        volume->is_extrusion_path = true;
        // to prevent sending data to gpu (in the main thread) while
        // editing the model geometry
        volume->model.disable_render();
        tbb::spin_mutex::scoped_lock lock;
        lock.acquire(new_volume_mutex);
        m_volumes.volumes.emplace_back(volume);
        lock.release();
        return volume;
    };
    const size_t                    volumes_cnt_initial = m_volumes.volumes.size();
    std::vector<GLVolumeCollection> volumes_per_thread(n_items);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, n_items, grain_size), [&ctxt, &new_volume](const tbb::blocked_range<size_t>& range) {
        // Bounding box of this slab of a wipe tower.
        GLVolumePtrs                   vols;
        std::vector<GLModel::Geometry> geometries;
        if (ctxt.color_by_tool()) {
            for (size_t i = 0; i < ctxt.number_tools(); ++i) {
                vols.emplace_back(new_volume(ctxt.color_tool(i)));
                geometries.emplace_back(GLModel::Geometry());
            }
        } else {
            vols       = {new_volume(ctxt.color_support())};
            geometries = {GLModel::Geometry()};
        }

        assert(vols.size() == geometries.size());
        for (GLModel::Geometry& g : geometries) {
            g.format = {GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3};
        }
        for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++idx_layer) {
            const std::vector<WipeTower::ToolChangeResult>& layer = ctxt.tool_change(idx_layer);
            for (size_t i = 0; i < vols.size(); ++i) {
                GLVolume& vol = *vols[i];
                if (vol.print_zs.empty() || vol.print_zs.back() != layer.front().print_z) {
                    vol.print_zs.emplace_back(layer.front().print_z);
                    vol.offsets.emplace_back(geometries[i].indices_count());
                }
            }
            for (const WipeTower::ToolChangeResult& extrusions : layer) {
                for (size_t i = 1; i < extrusions.extrusions.size();) {
                    const WipeTower::Extrusion& e = extrusions.extrusions[i];
                    if (e.width == 0.) {
                        ++i;
                        continue;
                    }
                    size_t j = i + 1;
                    if (ctxt.color_by_tool())
                        for (; j < extrusions.extrusions.size() && extrusions.extrusions[j].tool == e.tool &&
                               extrusions.extrusions[j].width > 0.f;
                             ++j)
                            ;
                    else
                        for (; j < extrusions.extrusions.size() && extrusions.extrusions[j].width > 0.f; ++j)
                            ;
                    size_t              n_lines = j - i;
                    Lines               lines;
                    std::vector<double> widths;
                    std::vector<double> heights;
                    lines.reserve(n_lines);
                    widths.reserve(n_lines);
                    heights.assign(n_lines, extrusions.layer_height);
                    WipeTower::Extrusion e_prev = extrusions.extrusions[i - 1];

                    if (!extrusions.priming) { // wipe tower extrusions describe the wipe tower at the origin with no rotation
                        e_prev.pos = Eigen::Rotation2Df(ctxt.wipe_tower_angle) * e_prev.pos;
                        e_prev.pos += ctxt.wipe_tower_pos;
                    }

                    for (; i < j; ++i) {
                        WipeTower::Extrusion e = extrusions.extrusions[i];
                        assert(e.width > 0.f);
                        if (!extrusions.priming) {
                            e.pos = Eigen::Rotation2Df(ctxt.wipe_tower_angle) * e.pos;
                            e.pos += ctxt.wipe_tower_pos;
                        }

                        lines.emplace_back(Point::new_scale(e_prev.pos.x(), e_prev.pos.y()), Point::new_scale(e.pos.x(), e.pos.y()));
                        widths.emplace_back(e.width);

                        e_prev = e;
                    }
                    _3DScene::thick_lines_to_verts(lines, widths, heights, lines.front().a == lines.back().b, extrusions.print_z,
                                                   geometries[ctxt.volume_idx(e.tool, 0)]);
                }
            }
        }
        for (size_t i = 0; i < vols.size(); ++i) {
            GLVolume& vol = *vols[i];
            if (geometries[i].vertices_size_bytes() > MAX_VERTEX_BUFFER_SIZE) {
                vol.model.init_from(std::move(geometries[i]));
                vols[i] = new_volume(vol.color);
            }
        }
        for (size_t i = 0; i < vols.size(); ++i) {
            if (!geometries[i].is_empty())
                vols[i]->model.init_from(std::move(geometries[i]));
        }
    });

    BOOST_LOG_TRIVIAL(debug) << "Loading wipe tower toolpaths in parallel - finalizing results" << m_volumes.log_memory_info()
                             << log_memory_info();
    // Remove empty volumes from the newly added volumes.
    {
        for (auto ptr_it = m_volumes.volumes.begin() + volumes_cnt_initial; ptr_it != m_volumes.volumes.end(); ++ptr_it)
            if ((*ptr_it)->empty()) {
                delete *ptr_it;
                *ptr_it = nullptr;
            }
        m_volumes.volumes.erase(std::remove(m_volumes.volumes.begin() + volumes_cnt_initial, m_volumes.volumes.end(), nullptr),
                                m_volumes.volumes.end());
    }
    for (size_t i = volumes_cnt_initial; i < m_volumes.volumes.size(); ++i) {
        GLVolume* v   = m_volumes.volumes[i];
        v->is_outside = !contains(build_volume, v->model);
        // We are done editinig the model, now it can be sent to gpu
        v->model.enable_render();
    }

    BOOST_LOG_TRIVIAL(debug) << "Loading wipe tower toolpaths in parallel - end" << m_volumes.log_memory_info() << log_memory_info();
}

// While it looks like we can call
// this->reload_scene(true, true)
// the two functions are quite different:
// 1) This function only loads objects, for which the step slaposSliceSupports already finished. Therefore objects outside of the print bed
// never load. 2) This function loads object mesh with the relative scaling correction (the "relative_correction" parameter) was applied,
// therefore the mesh may be slightly larger or smaller than the mesh shown in the 3D scene.
void GLCanvas3D::_load_sla_shells()
{
    const SLAPrint* print = this->sla_print();
    if (print->objects().empty())
        // nothing to render, return
        return;

    auto add_volume = [this](const SLAPrintObject& object, int volume_id, const SLAPrintObject::Instance& instance,
                             const TriangleMesh& mesh, const ColorRGBA& color, bool outside_printer_detection_enabled) {
        m_volumes.volumes.emplace_back(new GLVolume(color));
        GLVolume& v = *m_volumes.volumes.back();
#if ENABLE_SMOOTH_NORMALS
        v.model.init_from(mesh, true);
#else
        v.model.init_from(mesh);
#endif // ENABLE_SMOOTH_NORMALS
        v.shader_outside_printer_detection_enabled = outside_printer_detection_enabled;
        v.composite_id.volume_id                   = volume_id;
        v.set_instance_offset(unscale(instance.shift.x(), instance.shift.y(), 0.0));
        v.set_instance_rotation({0.0, 0.0, (double) instance.rotation});
        v.set_instance_mirror(X, object.is_left_handed() ? -1. : 1.);
        v.set_convex_hull(mesh.convex_hull_3d());
    };

    // adds objects' volumes
    for (const SLAPrintObject* obj : print->objects())
        if (obj->is_step_done(slaposSliceSupports)) {
            unsigned int initial_volumes_count = (unsigned int) m_volumes.volumes.size();
            for (const SLAPrintObject::Instance& instance : obj->instances()) {
                add_volume(*obj, 0, instance, obj->get_mesh_to_print(), GLVolume::MODEL_COLOR[0], true);
                // Set the extruder_id and volume_id to achieve the same color as in the 3D scene when
                // through the update_volumes_colors_by_extruder() call.
                m_volumes.volumes.back()->extruder_id = obj->model_object()->volumes.front()->extruder_id();
                if (obj->is_step_done(slaposSupportTree) && obj->has_mesh(slaposSupportTree))
                    add_volume(*obj, -int(slaposSupportTree), instance, obj->support_mesh(), GLVolume::SLA_SUPPORT_COLOR, true);
                if (obj->is_step_done(slaposPad) && obj->has_mesh(slaposPad))
                    add_volume(*obj, -int(slaposPad), instance, obj->pad_mesh(), GLVolume::SLA_PAD_COLOR, false);
            }
            double shift_z = obj->get_current_elevation();
            for (unsigned int i = initial_volumes_count; i < m_volumes.volumes.size(); ++i) {
                // apply shift z
                m_volumes.volumes[i]->set_sla_shift_z(shift_z);
            }
        }

    update_volumes_colors_by_extruder();
}

void GLCanvas3D::_update_sla_shells_outside_state() { check_volumes_outside_state(); }

void GLCanvas3D::_set_warning_notification_if_needed(EWarning warning)
{
    _set_current();
    bool show = false;
    if (warning == EWarning::GCodeConflict && m_gcode_viewer.get_conflict_result() &&
        m_gcode_viewer.get_conflict_result()->path_overlap) {
        // A prepared plate can contain colliding paths with both objects entirely on the bed.
        show = m_gcode_viewer.has_data() && m_gcode_viewer.is_contained_in_bed();
    } else if (!m_volumes.empty()) {
        show = _is_any_volume_outside();
        show &= m_gcode_viewer.has_data() && m_gcode_viewer.is_contained_in_bed() && m_gcode_viewer.get_conflict_result().has_value();
    } else {
        if (wxGetApp().is_editor()) {
            if (current_printer_technology() != ptSLA) {
                if (warning == EWarning::ToolHeightOutside) { // check if max z_layer height exceeds max print height
                    if (m_gcode_viewer.has_data()) {
                        const auto layers_z = m_gcode_viewer.get_layers_zs();
                        const auto range = clamp_preview_layer_range(m_gcode_viewer.get_layers_z_range(), layers_z.size());
                        const double max_print_height = m_gcode_viewer.get_max_print_height();
                        show = range && layers_z[range->back()] - max_print_height >= 1e-6 &&
                               max_print_height >= 1e-6 && !wxGetApp().preset_bundle->machine_is_belt();
                    }
                }
                else if (warning == EWarning::ToolpathOutside) { // check if max x,y coords exceed bed area
                    const bool has_data            = m_gcode_viewer.has_data();
                    const bool outside_by_fallback = has_data &&
                                                     (m_gcode_viewer.is_toolpath_outside() || !m_gcode_viewer.is_contained_in_bed());

                    if (has_data && m_gcode_viewer.has_printable_area()) {
                        // If G-code carries source printable area (3505 path), prefer that geometry check.
                        BoundingBoxf3 plater_box  = m_gcode_viewer.get_printable_area();
                        BoundingBoxf3 preview_box = m_gcode_viewer.get_paths_bounding_box_ex();
                        if (plater_box.max.x() > 0)
                            show = !plater_box.contains(preview_box);
                        else
                            show = outside_by_fallback;
                    } else {
                        // Fallback to slice result / bed containment when source printable area is unavailable.
                        show = outside_by_fallback;
                    }

                    if (m_gcode_viewer.get_extruders_count() > 1 && !show) {
                        GUI::PartPlate* curr_plate = GUI::wxGetApp().plater()->get_partplate_list().get_selected_plate();
                        if (curr_plate != nullptr) {
                            bool                 is_multi_color = false;
                            const BoundingBoxf3& exclude_area   = curr_plate->color_bed_exclude_area(&is_multi_color);
                            if (exclude_area.area() > 0) {
                                BoundingBoxf3 preview_box = m_gcode_viewer.get_paths_bounding_box_ex();
                                show                      = exclude_area.intersects(preview_box) || exclude_area.contains(preview_box);
                            }
                        }
                    }
                } else if (warning == EWarning::SupportOutsideBed) {
                    const Print* print = this->fff_print();
                    if (print) {
                        for (const PrintObject* obj : print->objects()) {
                            if (obj->has_support_outside()) {
                                show = true;
                                break;
                            }
                        }
                    }
                }

                else if (warning == EWarning::GCodeConflict)
                    show = m_gcode_viewer.has_data() && m_gcode_viewer.is_contained_in_bed() &&
                           m_gcode_viewer.get_conflict_result().has_value();
            }
        }
    }

    _set_warning_notification(warning, show);

#if AUTO_CONVERT_3MF
    if (wxGetApp().is_editor()) {
        if (current_printer_technology() != ptSLA) {
            if ((warning == EWarning::ToolHeightOutside || warning == EWarning::ToolpathOutside || warning == EWarning::GCodeConflict) &&
                show) {
                wxGetApp().auto_convert_3mf_mgr.set_serious_warning_state(true);
            }
        }
    }
#endif
}

void GLCanvas3D::_set_warning_notification(EWarning warning, bool state)
{
    enum ErrorType { PLATER_WARNING, PLATER_ERROR, SLICING_SERIOUS_WARNING, SLICING_ERROR };
    std::string        text;
    ErrorType          error       = ErrorType::PLATER_WARNING;
    const ModelObject* conflictObj = nullptr;
    nlohmann::json diagnostic_context = nlohmann::json::object();
    if (!wxGetApp().plater())
        return;
    auto& notification_manager = *wxGetApp().plater()->get_notification_manager();
    switch (warning) {
    case EWarning::GCodeConflict: {
        static std::string prevConflictText;
        error = ErrorType::SLICING_SERIOUS_WARNING;
        const auto &conflict = m_gcode_viewer.get_conflict_result();
        if (!state || !conflict) {
            text.swap(prevConflictText);
            break;
        }
        double height = conflict->_height;
        int layer = conflict->layer;
        if (conflict->path_overlap) {
            const auto levels = m_gcode_viewer.get_layers_zs();
            const auto level = std::find_if(levels.begin(), levels.end(), [height](double z) { return z >= height; });
            if (level != levels.end()) {
                layer = int(std::distance(levels.begin(), level)) + 1;
                height = *level;
            }
        }
        diagnostic_context["facts"] = {{"layer_number", layer}, {"height_mm", height},
            {"object_names", {conflict->_objName1, conflict->_objName2}}};
        if (conflict->path_overlap && !conflict->_obj1)
            text = _u8L("Layer") + " " + std::to_string(layer) + "  " +
                _u8L("The prime tower overlaps the model, support, brim or skirt. Move the prime tower and slice again.");
        else
            text = (boost::format(_u8L("Conflicts of gcode paths have been found at layer %d, z = %.2lf mm. Please separate the conflicted "
                                       "objects farther (%s <-> %s).")) %
                    layer % height % conflict->_objName1 % conflict->_objName2).str();
        if (const auto &overlap = conflict->path_overlap)
            text += (boost::format(" XY (%.4f, %.4f) mm, Z [%.4f, %.4f] mm.") %
                     overlap->xy_mm.x() % overlap->xy_mm.y() % overlap->bottom_z % overlap->top_z).str();
        if (!prevConflictText.empty() && prevConflictText != text)
            notification_manager.close_slicing_serious_warning_notification(prevConflictText);
        prevConflictText = text;
        if (const Print *print = fff_print()) {
            const auto &objects = print->objects();
            const auto obj = std::find(objects.begin(), objects.end(), static_cast<const PrintObject*>(conflict->_obj2));
            if (obj != objects.end())
                conflictObj = (*obj)->model_object();
        }
        break;
    }
    case EWarning::ObjectOutside: text = _u8L("An object is layed over the boundary of plate."); break;
    case EWarning::ToolHeightOutside:
        text  = _u8L("A G-code path goes beyond the max print height.");
        error = ErrorType::SLICING_ERROR;
        break;
    case EWarning::ToolpathOutside: {
        text  = _u8L("A G-code path goes beyond the boundary of plate.");
        error = ErrorType::SLICING_ERROR;
        if (!m_gcode_viewer.get_toolpath_outside_result()) {
            break;
        }
        std::string        objName = m_gcode_viewer.get_toolpath_outside_result().value()._objName;
        const PrintObject* obj     = reinterpret_cast<const PrintObject*>(m_gcode_viewer.get_toolpath_outside_result().value()._obj);
        conflictObj            = obj->model_object();
        break;
    }
    case EWarning::SupportOutsideBed: {
        text               = _u8L("Tree support is generated outside the printing bed.");
        error              = ErrorType::SLICING_SERIOUS_WARNING;
        const Print* print = this->fff_print();
        if (print) {
            for (const PrintObject* obj : print->objects()) {
                if (obj->has_support_outside()) {
                    conflictObj = obj->model_object();
                    break;
                }
            }
        }
        break;
    }
    // BBS: remove _u8L() for SLA
    case EWarning::SlaSupportsOutside:
        text  = _u8L("SLA supports outside the print area were detected.");
        error = ErrorType::PLATER_ERROR;
        break;
    case EWarning::SomethingNotShown: text = _u8L("Only the object being edit is visible."); break;
    case EWarning::ObjectClashed:
        text  = _u8L("An object is laid over the boundary of plate or exceeds the height limit.\n"
                      "Please solve the problem by moving it totally on or off the plate, and confirming that the height is within the build "
                      "volume.");
        error = ErrorType::PLATER_ERROR;
        break;
    }
    const bool offer_ai = warning == EWarning::GCodeConflict || warning == EWarning::ObjectOutside ||
        warning == EWarning::ObjectClashed || warning == EWarning::ToolHeightOutside ||
        warning == EWarning::ToolpathOutside || warning == EWarning::SupportOutsideBed;
    switch (warning) {
    case EWarning::GCodeConflict: diagnostic_context["scenario"] = "gcode_conflict"; break;
    case EWarning::ObjectOutside:
    case EWarning::ObjectClashed: diagnostic_context["scenario"] = "model_outside"; break;
    case EWarning::ToolHeightOutside:
        diagnostic_context["scenario"] = "toolpath_outside";
        diagnostic_context["facts"]["reason"] = "height_limit";
        break;
    case EWarning::ToolpathOutside:
    case EWarning::SupportOutsideBed: diagnostic_context["scenario"] = "toolpath_outside"; break;
    default: break;
    }
    if (conflictObj) {
        diagnostic_context["facts"]["object_name"] = conflictObj->name;
        diagnostic_context["facts"]["object_uid"] = std::to_string(conflictObj->id().id);
    }

    switch (error) {
    case PLATER_WARNING:
        if (state)
            notification_manager.push_plater_warning_notification(text, offer_ai, diagnostic_context);
        else
            notification_manager.close_plater_warning_notification(text);
        break;
    case PLATER_ERROR:
        if (state)
            notification_manager.push_plater_error_notification(text, offer_ai, diagnostic_context);
        else
            notification_manager.close_plater_error_notification(text);
        break;
    case SLICING_SERIOUS_WARNING:
        if (state)
            notification_manager.push_slicing_serious_warning_notification(text, conflictObj ?
                                                                                     std::vector<ModelObject const*>{conflictObj} :
                                                                                     std::vector<ModelObject const*>{}, offer_ai, diagnostic_context);
        else
            notification_manager.close_slicing_serious_warning_notification(text);
        break;
    case SLICING_ERROR:
        if (state)
            notification_manager.push_slicing_error_notification(text, conflictObj ? std::vector<ModelObject const*>{conflictObj} :
                                                                                     std::vector<ModelObject const*>{}, diagnostic_context);
        else
            notification_manager.close_slicing_error_notification(text);
        break;
    default: break;
    }
#if AUTOMATION_TOOL

#ifdef _WIN32 // Output automation log on Windows
    if (AutomationMgr::enabled()) {
        if (state) {
            AutomationMgr::outputLog(text, 1);
        }
    }
#endif // _WIN32

#endif // AUTOMATION_TOOL
}

bool GLCanvas3D::_is_any_volume_outside() const
{
    for (const GLVolume* volume : m_volumes.volumes) {
        if (volume != nullptr && volume->is_outside)
            return true;
    }

    return false;
}

void GLCanvas3D::_update_selection_from_hover()
{
    bool ctrl_pressed = wxGetKeyState(WXK_CONTROL);

    if (m_hover_volume_idxs.empty()) {
        if (!ctrl_pressed && (m_rectangle_selection.get_state() == GLSelectionRectangle::Select))
            m_selection.remove_all();

        return;
    }

    GLSelectionRectangle::EState state = m_rectangle_selection.get_state();

    bool hover_modifiers_only = true;
    for (int i : m_hover_volume_idxs) {
        if (!m_volumes.volumes[i]->is_modifier) {
            hover_modifiers_only = false;
            break;
        }
    }

    bool selection_changed = false;
    if (state == GLSelectionRectangle::Select) {
        bool contains_all = true;
        for (int i : m_hover_volume_idxs) {
            if (!m_selection.contains_volume((unsigned int) i)) {
                contains_all = false;
                break;
            }
        }

        // the selection is going to be modified (Add)
        if (!contains_all) {
            wxGetApp().plater()->take_snapshot(std::string("Select by rectangle"), UndoRedo::SnapshotType::Selection);
            selection_changed = true;
        }
    } else {
        bool contains_any = false;
        for (int i : m_hover_volume_idxs) {
            if (m_selection.contains_volume((unsigned int) i)) {
                contains_any = true;
                break;
            }
        }

        // the selection is going to be modified (Remove)
        if (contains_any) {
            wxGetApp().plater()->take_snapshot(std::string("Unselect by rectangle"), UndoRedo::SnapshotType::Selection);
            selection_changed = true;
        }
    }

    if (!selection_changed)
        return;

    Plater::SuppressSnapshots suppress(wxGetApp().plater());

    if ((state == GLSelectionRectangle::Select) && !ctrl_pressed)
        m_selection.clear();

    for (int i : m_hover_volume_idxs) {
        if (state == GLSelectionRectangle::Select) {
            if (hover_modifiers_only) {
                const GLVolume& v = *m_volumes.volumes[i];
                m_selection.add_volume(v.object_idx(), v.volume_idx(), v.instance_idx(), false);
            } else
                m_selection.add(i, false);
        } else
            m_selection.remove(i);
    }

    if (m_selection.is_empty())
        update_gizmo_after_selection_cleared(m_gizmos);
    else
        m_gizmos.refresh_on_off_state();

    m_gizmos.update_data();
    post_event(SimpleEvent(EVT_GLCANVAS_OBJECT_SELECT));
    m_dirty = true;
}

bool GLCanvas3D::_deactivate_arrange_menu()
{
    if (m_main_toolbar.is_item_pressed("arrange")) {
        GLToolbarItem* arrange_item = m_main_toolbar.get_item("arrange");
        arrange_item->set_visible(false);
        m_main_toolbar.force_right_action(m_main_toolbar.get_item_id("arrange"), *this);
        return true;
    }

    return false;
}

// BBS: add deactivate orient menu
bool GLCanvas3D::_deactivate_orient_menu()
{
    if (m_main_toolbar.is_item_pressed("orient")) {
        m_main_toolbar.force_left_action(m_main_toolbar.get_item_id("orient"), *this);
        return true;
    }
    if (m_object_manipulate_toolbar.is_item_pressed("orient")) {
        m_object_manipulate_toolbar.force_left_action(m_object_manipulate_toolbar.get_item_id("orient"), *this);
        return true;
    }

    return false;
}

// BBS: add deactivate layersediting menu
bool GLCanvas3D::_deactivate_layersediting_menu()
{
    if (m_main_toolbar.is_item_pressed("layersediting")) {
        m_main_toolbar.force_left_action(m_main_toolbar.get_item_id("layersediting"), *this);
        return true;
    }

    return false;
}

bool GLCanvas3D::_deactivate_collapse_toolbar_items() { return false; }

void GLCanvas3D::highlight_toolbar_item(const std::string& item_name)
{
    GLToolbarItem* item = m_main_toolbar.get_item(item_name);
    if (!item || !item->is_visible())
        return;
    m_toolbar_highlighter.init(item, this);
}

void GLCanvas3D::highlight_gizmo(const std::string& gizmo_name)
{
    GLGizmosManager::EType gizmo = m_gizmos.get_gizmo_from_name(gizmo_name);
    if (gizmo == GLGizmosManager::EType::Undefined)
        return;
    m_gizmo_highlighter.init(&m_gizmos, gizmo, this);
}

const Print* GLCanvas3D::fff_print() const { return (m_process == nullptr) ? nullptr : m_process->fff_print(); }

const SLAPrint* GLCanvas3D::sla_print() const { return (m_process == nullptr) ? nullptr : m_process->sla_print(); }

void GLCanvas3D::WipeTowerInfo::apply_wipe_tower() const
{
    // BBS: add partplate logic
    DynamicConfig&    proj_cfg     = wxGetApp().preset_bundle->project_config;
    Vec3d             plate_origin = wxGetApp().plater()->get_partplate_list().get_plate(m_plate_idx)->get_origin();
    ConfigOptionFloat wipe_tower_x(m_pos(X) - plate_origin(0));
    ConfigOptionFloat wipe_tower_y(m_pos(Y) - plate_origin(1));

    ConfigOptionFloats* wipe_tower_x_opt = proj_cfg.option<ConfigOptionFloats>("wipe_tower_x", true);
    ConfigOptionFloats* wipe_tower_y_opt = proj_cfg.option<ConfigOptionFloats>("wipe_tower_y", true);
    wipe_tower_x_opt->set_at(&wipe_tower_x, m_plate_idx, 0);
    wipe_tower_y_opt->set_at(&wipe_tower_y, m_plate_idx, 0);

    // q->update();
}

void GLCanvas3D::RenderTimer::Notify() { wxPostEvent((wxEvtHandler*) GetOwner(), RenderTimerEvent(EVT_GLCANVAS_RENDER_TIMER, *this)); }

void GLCanvas3D::ToolbarHighlighterTimer::Notify()
{
    wxPostEvent((wxEvtHandler*) GetOwner(), ToolbarHighlighterTimerEvent(EVT_GLCANVAS_TOOLBAR_HIGHLIGHTER_TIMER, *this));
}

void GLCanvas3D::GizmoHighlighterTimer::Notify()
{
    wxPostEvent((wxEvtHandler*) GetOwner(), GizmoHighlighterTimerEvent(EVT_GLCANVAS_GIZMO_HIGHLIGHTER_TIMER, *this));
}

GLCanvas3D::RenderPipelineStageModifier::RenderPipelineStageModifier(GLCanvas3D& canvas, ERenderPipelineStage stage) : m_canvas(canvas)
{
    m_canvas._push_render_stage(stage);
}

GLCanvas3D::RenderPipelineStageModifier::~RenderPipelineStageModifier() { m_canvas._pop_render_stage(); }

void GLCanvas3D::ToolbarHighlighter::set_timer_owner(wxEvtHandler* owner, int timerid /* = wxID_ANY*/) { m_timer.SetOwner(owner, timerid); }

void GLCanvas3D::ToolbarHighlighter::init(GLToolbarItem* toolbar_item, GLCanvas3D* canvas)
{
    if (m_timer.IsRunning())
        invalidate();
    if (!toolbar_item || !canvas)
        return;

    m_timer.Start(300, false);

    m_toolbar_item = toolbar_item;
    m_canvas       = canvas;
}

void GLCanvas3D::ToolbarHighlighter::invalidate()
{
    m_timer.Stop();

    if (m_toolbar_item) {
        m_toolbar_item->set_highlight(GLToolbarItem::EHighlightState::NotHighlighted);
    }
    m_toolbar_item  = nullptr;
    m_blink_counter = 0;
    m_render_arrow  = false;
}

void GLCanvas3D::ToolbarHighlighter::blink()
{
    if (m_toolbar_item) {
        char state = m_toolbar_item->get_highlight();
        if (state != (char) GLToolbarItem::EHighlightState::HighlightedShown)
            m_toolbar_item->set_highlight(GLToolbarItem::EHighlightState::HighlightedShown);
        else
            m_toolbar_item->set_highlight(GLToolbarItem::EHighlightState::HighlightedHidden);

        m_render_arrow = !m_render_arrow;
        m_canvas->set_as_dirty();
    } else
        invalidate();

    if ((++m_blink_counter) >= 11)
        invalidate();
}

void GLCanvas3D::GizmoHighlighter::set_timer_owner(wxEvtHandler* owner, int timerid /* = wxID_ANY*/) { m_timer.SetOwner(owner, timerid); }

void GLCanvas3D::GizmoHighlighter::init(GLGizmosManager* manager, GLGizmosManager::EType gizmo, GLCanvas3D* canvas)
{
    if (m_timer.IsRunning())
        invalidate();
    if (!gizmo || !canvas)
        return;

    m_timer.Start(300, false);

    m_gizmo_manager = manager;
    m_gizmo_type    = gizmo;
    m_canvas        = canvas;
}

void GLCanvas3D::GizmoHighlighter::invalidate()
{
    m_timer.Stop();

    if (m_gizmo_manager) {
        m_gizmo_manager->set_highlight(GLGizmosManager::EType::Undefined, false);
    }
    m_gizmo_manager = nullptr;
    m_gizmo_type    = GLGizmosManager::EType::Undefined;
    m_blink_counter = 0;
    m_render_arrow  = false;
}

void GLCanvas3D::GizmoHighlighter::blink()
{
    if (m_gizmo_manager) {
        if (m_blink_counter % 2 == 0)
            m_gizmo_manager->set_highlight(m_gizmo_type, true);
        else
            m_gizmo_manager->set_highlight(m_gizmo_type, false);

        m_render_arrow = !m_render_arrow;
        m_canvas->set_as_dirty();
    } else
        invalidate();

    if ((++m_blink_counter) >= 11)
        invalidate();
}

void GLCanvas3D::_update_process_toolbar_item_icons() const
{
    auto&                  plater  = *wxGetApp().plater();
    ProcessBar::GLToolbar& toolbar = plater.get_process_toolbar();
    if (!toolbar.is_enabled())
        return;

    wxPanel* atab      = wxGetApp().params_panel()->get_current_tab();
    Tab*     tab_print = dynamic_cast<Tab*>(atab);

    if (tab_print != nullptr) {
        unsigned int cnt = toolbar.get_items_count();
        for (size_t i = 0; i < cnt; i++) {
            ProcessBar::GLToolbarItem* item      = toolbar.get_item(i);
            if (item && !item->is_separator()) {
                const std::string& name      = item->get_name();
                const std::string& icon_file = item->get_icon_filename();

                bool is_modified = tab_print->get_page_is_modified_values(L(name));

                const auto new_icon_file = ProcessBar::GLToolbar::get_process_toolbar_item_icon_file(name, m_is_dark, is_modified);

                if (new_icon_file != icon_file) {
                    item->set_icon_filename(new_icon_file);
                    toolbar.set_icon_dirty();
                }
            }
        }
    }
}

static bool s_filament_grouping_preview_folded = false;
static ImTextureID s_filament_grouping_collapse_texture = nullptr;
static unsigned s_filament_grouping_collapse_texture_size = 0;

static void render_filament_nozzle_mapping_preview_summary(float scale, const GLGizmosManager& gizmos)
{
    Plater* plater = wxGetApp().plater();
    if (plater == nullptr)
        return;

    PartPlate* current_plate = plater->get_partplate_list().get_curr_plate();
    if (plater->is_background_process_slicing() || current_plate == nullptr ||
        !current_plate->is_slice_result_valid())
        return;

    const GCodeProcessorResult* slice_result = current_plate->get_slice_result();
    if (slice_result == nullptr || !slice_result->generated_filament_map_present ||
        slice_result->generated_filament_map.empty())
        return;

    const std::vector<int>& filament_map = slice_result->generated_filament_map;
    const size_t filament_count = filament_map.size();
    const int mapped_nozzle_count = *std::max_element(filament_map.begin(), filament_map.end());
    const size_t nozzle_count = std::min<size_t>(
        4, !slice_result->nozzle_diameters.empty()
               ? slice_result->nozzle_diameters.size()
               : static_cast<size_t>(std::max(0, mapped_nozzle_count)));
    if (nozzle_count == 0)
        return;

    std::vector<std::string> filament_types(filament_count, _u8L("Filament"));
    for (size_t filament = 0; filament < filament_count; ++filament) {
        if (filament < slice_result->creality_extruder_types.size() &&
            !slice_result->creality_extruder_types[filament].empty())
            filament_types[filament] = slice_result->creality_extruder_types[filament];
    }

    std::vector<std::string> filament_colours(filament_count, "#4F5965");
    const std::vector<std::string>* sliced_filament_colours = nullptr;
    if (!slice_result->creality_complete_extruder_colors.empty())
        sliced_filament_colours = &slice_result->creality_complete_extruder_colors;
    else if (!slice_result->extruder_colors.empty())
        sliced_filament_colours = &slice_result->extruder_colors;
    if (sliced_filament_colours != nullptr) {
        const size_t colour_count = std::min(filament_count, sliced_filament_colours->size());
        std::copy_n(sliced_filament_colours->begin(), colour_count, filament_colours.begin());
    }

    std::vector<std::vector<size_t>> nozzle_filaments(nozzle_count);
    for (size_t filament = 0; filament < filament_count; ++filament) {
        if (filament >= slice_result->rendered_extruder_used.size() ||
            !slice_result->rendered_extruder_used[filament])
            continue;
        const int nozzle = filament_map[filament];
        if (nozzle >= 1 && static_cast<size_t>(nozzle) <= nozzle_count)
            nozzle_filaments[static_cast<size_t>(nozzle - 1)].emplace_back(filament);
    }

    const bool dark_mode = wxGetApp().dark_mode();
    const ImU32 card_header = dark_mode ? IM_COL32(255, 255, 255, 15) : IM_COL32(32, 35, 45, 10);
    const ImU32 card_border = dark_mode ? IM_COL32(87, 101, 119, 130) : IM_COL32(165, 181, 198, 140);
    const ImU32 primary_text = dark_mode ? IM_COL32(242, 242, 243, 255) : IM_COL32(32, 35, 45, 255);
    const ImU32 secondary_text = dark_mode ? IM_COL32(178, 186, 198, 255) : IM_COL32(67, 83, 99, 255);

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    const float panel_header_height = 24.0f * scale;
    const float title_y = ImGui::GetCursorPosY();
    const ImVec2 header_screen_pos = ImGui::GetCursorScreenPos();
    const std::string title_label = _u8L("Nozzle filament grouping");

    const float collapse_size = panel_header_height;
    const float right_edge = ImGui::GetWindowContentRegionMax().x;
    const float collapse_x = right_edge - collapse_size;
    const float collapse_canvas_size = 22.0f * scale;
    const unsigned collapse_raster_size =
        std::max(1u, static_cast<unsigned>(std::ceil(collapse_canvas_size)));
    if (s_filament_grouping_collapse_texture == nullptr ||
        s_filament_grouping_collapse_texture_size != collapse_raster_size) {
        IMTexture::release_texture(s_filament_grouping_collapse_texture);
        s_filament_grouping_collapse_texture_size = 0;
        if (IMTexture::load_from_svg_file(Slic3r::resources_dir() + "/images/fold_dark_default.svg",
                                           collapse_raster_size, collapse_raster_size,
                                           s_filament_grouping_collapse_texture))
            s_filament_grouping_collapse_texture_size = collapse_raster_size;
    }
    ImGui::SetCursorPos(ImVec2(collapse_x, title_y));
    const ImVec2 collapse_pos = ImGui::GetCursorScreenPos();
    if (ImGui::InvisibleButton("##filament_grouping_collapse",
                               ImVec2(collapse_size, collapse_size))) {
        s_filament_grouping_preview_folded = !s_filament_grouping_preview_folded;
        if (GLCanvas3D* canvas = plater->get_current_canvas3D()) {
            canvas->set_as_dirty();
            canvas->request_extra_frames(3);
        }
        imgui.set_requires_extra_frame();
    }
    ImGuiWrapper::draw_panel_button_feedback(scale, dark_mode);
    if (s_filament_grouping_collapse_texture != nullptr) {
        const float canvas_inset = (collapse_size - collapse_canvas_size) * 0.5f;
        const ImVec2 canvas_min = collapse_pos + ImVec2(canvas_inset, canvas_inset);
        const ImVec2 canvas_max = canvas_min + ImVec2(collapse_canvas_size, collapse_canvas_size);
        const float uv_top = s_filament_grouping_preview_folded ? 1.0f : 0.0f;
        const float uv_bottom = s_filament_grouping_preview_folded ? 0.0f : 1.0f;
        const ImU32 arrow_tint = dark_mode ? IM_COL32_WHITE : IM_COL32(65, 65, 65, 255);
        draw_list->AddImage(s_filament_grouping_collapse_texture, canvas_min, canvas_max,
                            ImVec2(0.0f, uv_top), ImVec2(1.0f, uv_bottom), arrow_tint);
    }

    const float regroup_x = collapse_x - 4.0f * scale - panel_header_height;
    ImGui::SetCursorPos(ImVec2(regroup_x, title_y));
    const float title_width = ImGui::GetCursorScreenPos().x - header_screen_pos.x - 4.0f * scale;
    imgui.draw_preview_heading(title_label, header_screen_pos + ImVec2(0, panel_header_height * 0.5f),
                               title_width, primary_text);

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4, 4) * scale);
    const bool regroup = gizmos.render_tool_reset_button("##regroup_filaments");
    ImGui::PopStyleVar();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", _u8L("Regroup").c_str());
    if (regroup) {
        if (FilamentPanel* filament_panel = dynamic_cast<FilamentPanel*>(plater->sidebar().filament_panel())) {
            filament_panel->CallAfter([filament_panel]() {
                if (!filament_panel->IsBeingDeleted())
                    filament_panel->open_filament_grouping_dialog();
            });
        }
    }
    ImGui::SetCursorPosY(title_y + panel_header_height);
    if (s_filament_grouping_preview_folded)
        return;

    ImGui::SetCursorPosY(title_y + panel_header_height + 8.0f * scale);
    const float available_width = ImGui::GetContentRegionAvail().x;
    const float column_gap = 8.0f * scale;
    const float row_gap = 8.0f * scale;
    const float card_width = (available_width - column_gap) * 0.5f;
    const float header_height = 26.0f * scale;
    const float body_min_height = 40.0f * scale;
    const float body_padding = 7.0f * scale;
    const float filament_row_height = 22.0f * scale;
    const float swatch_size = 18.0f * scale;
    const float card_rounding = 4.0f * scale;

    for (size_t row = 0; row < (nozzle_count + 1) / 2; ++row) {
        const size_t first_nozzle = row * 2;
        const size_t second_nozzle = first_nozzle + 1;
        size_t max_filament_rows = nozzle_filaments[first_nozzle].size();
        if (second_nozzle < nozzle_count)
            max_filament_rows = std::max(max_filament_rows, nozzle_filaments[second_nozzle].size());
        const float body_height = std::max(body_min_height,
            body_padding * 2.0f + static_cast<float>(max_filament_rows) * filament_row_height);
        const float card_height = header_height + body_height;
        const ImVec2 row_origin = ImGui::GetCursorScreenPos();

        for (size_t column = 0; column < 2; ++column) {
            const size_t nozzle = first_nozzle + column;
            if (nozzle >= nozzle_count)
                continue;

            const ImVec2 card_min(row_origin.x + static_cast<float>(column) * (card_width + column_gap), row_origin.y);
            const ImVec2 card_max(card_min.x + card_width, card_min.y + card_height);
            const ImVec2 header_max(card_max.x, card_min.y + header_height);
            draw_list->AddRectFilled(card_min, header_max, card_header, card_rounding, ImDrawFlags_RoundCornersTop);
            draw_list->AddRect(card_min, card_max, card_border, card_rounding, ImDrawFlags_RoundCornersAll, 1.0f * scale);

            const std::string nozzle_title = into_u8(wxString::Format(_L("Nozzle %d"), static_cast<int>(nozzle + 1)));
            const ImVec2 header_text_size = ImGui::CalcTextSize(nozzle_title.c_str());
            draw_list->AddText(ImVec2(card_min.x + 8.0f * scale,
                                      card_min.y + (header_height - header_text_size.y) * 0.5f),
                               primary_text, nozzle_title.c_str());

            const auto& filaments = nozzle_filaments[nozzle];
            if (filaments.empty()) {
                const std::string empty_text = _u8L("No filament");
                const ImVec2 empty_size = ImGui::CalcTextSize(empty_text.c_str());
                draw_list->AddText(ImVec2(card_min.x + (card_width - empty_size.x) * 0.5f,
                                          header_max.y + (body_height - empty_size.y) * 0.5f),
                                   secondary_text, empty_text.c_str());
                continue;
            }

            for (size_t item = 0; item < filaments.size(); ++item) {
                const size_t filament = filaments[item];
                wxColour colour(from_u8(filament_colours[filament]));
                if (!colour.IsOk())
                    colour = wxColour("#4F5965");
                const ImU32 swatch_colour = IM_COL32(colour.Red(), colour.Green(), colour.Blue(), 255);
                const int luminance = (299 * colour.Red() + 587 * colour.Green() + 114 * colour.Blue()) / 1000;
                const ImU32 swatch_text = luminance >= 150 ? IM_COL32(35, 42, 50, 255) : IM_COL32_WHITE;
                const float row_y = header_max.y + body_padding + static_cast<float>(item) * filament_row_height;
                const ImVec2 swatch_min(card_min.x + 7.0f * scale, row_y);
                const ImVec2 swatch_max(swatch_min.x + swatch_size, swatch_min.y + swatch_size);
                const float swatch_rounding = 3.0f * scale;
                draw_list->AddRectFilled(swatch_min, swatch_max, swatch_colour, swatch_rounding);
                if (luminance >= 150) {
                    const float border_width = std::max(1.0f, 1.0f * scale);
                    const float border_inset = border_width * 0.5f;
                    draw_list->AddRect(swatch_min + ImVec2(border_inset, border_inset),
                                       swatch_max - ImVec2(border_inset, border_inset),
                                       IM_COL32(0xD5, 0xD9, 0xE1, 255), swatch_rounding,
                                       ImDrawFlags_RoundCornersAll, border_width);
                }

                const std::string filament_number = std::to_string(filament + 1);
                const ImVec2 number_size = ImGui::CalcTextSize(filament_number.c_str());
                draw_list->AddText(ImVec2(swatch_min.x + (swatch_size - number_size.x) * 0.5f,
                                          swatch_min.y + (swatch_size - number_size.y) * 0.5f),
                                   swatch_text, filament_number.c_str());

                const float label_x = swatch_max.x + 5.0f * scale;
                const float label_width = std::max(1.0f, card_max.x - 7.0f * scale - label_x);
                const std::string label = ImGuiWrapper::trunc(filament_types[filament], label_width, "...");
                const ImVec2 label_size = ImGui::CalcTextSize(label.c_str());
                draw_list->AddText(ImVec2(label_x, swatch_min.y + (swatch_size - label_size.y) * 0.5f),
                                   primary_text, label.c_str());
            }
        }

        ImGui::Dummy(ImVec2(available_width, card_height));
        if (row + 1 < (nozzle_count + 1) / 2)
            ImGui::Dummy(ImVec2(0.0f, row_gap));
    }
}

void GLCanvas3D::_render_printer_preset_and_obj_list(float prepare_printer_bottom)
{
    m_printer_objects_panel_size = m_printer_objects_panel_pos = ImVec2(0.0f, 0.0f);
    m_prepare_printer_options_size = ImVec2();

    if (!wxGetApp().plater()->is_sidebar_enabled())
        return;

    if(wxGetApp().easy_mode()) {
        if (m_canvas_type == ECanvasType::CanvasPreview)
            return;
    }

    if (m_canvas_type != ECanvasType::CanvasAssembleView) {
        ImGuiWrapper& imgui      = *wxGetApp().imgui();
        float         view_scale = get_scale();
        bool          is_dark    = wxGetApp().dark_mode();

        const bool preview_panel = m_canvas_type == ECanvasType::CanvasPreview;
        const float rd = 6.0f * view_scale;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, rd);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, is_dark ? 0.0f : 1.0f);

        const ImVec4 bgc(43.0f / 255.0f, 43.0f / 255.0f, 43.0f / 255.0f, 0.6f);
        const ImVec4 bgc_light = LightTheme::imgui(LightTheme::Role::PopupBackground);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, is_dark ? bgc : bgc_light);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, is_dark ? bgc : bgc_light);
        ImGui::PushStyleColor(ImGuiCol_PopupBg, is_dark ? ImVec4(0.0, 0.0, 0.0, 0.9) : LightTheme::imgui(LightTheme::Role::PanelBackground));
        // ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0, 0.0, 0.0, 0.9));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImGuiWrapper::COL_CREALITY);
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImGuiWrapper::COL_CREALITY);
        ImGui::PushStyleColor(ImGuiCol_Border, is_dark ? ImVec4(225.0f / 255.0f, 228.0f / 255.0f, 233.0f / 255.0f, 1.0f) : LightTheme::imgui(LightTheme::Role::BorderSubtle));
        ImVec4 tmp_color = ImVec4(158.0f / 255.0, 158.0f / 255.0, 158.0f / 255.0, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImGui::ColorConvertU32ToFloat4(IM_COL32_BLACK_TRANS));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, tmp_color);
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, tmp_color);
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, tmp_color);

        ImVec4 transparent(0.0f, 0.0f, 0.0f, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_Button, transparent);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, transparent);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, transparent);

        int window_flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                           ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_AlwaysAutoResize;
        ObjectList* obj_list = wxGetApp().obj_list();
        bool        fold     = obj_list->get_left_panel_fold();
        const ImVec2 normal_padding = ImGui::GetStyle().WindowPadding;
        const ImVec2 normal_spacing = ImGui::GetStyle().ItemSpacing;
        const bool integrated_toolbar = m_canvas_type == ECanvasType::CanvasView3D &&
                                        !wxGetApp().easy_mode() && m_main_toolbar.is_enabled();
        const bool show_summary = integrated_toolbar || fold;
        const float min_width = integrated_toolbar
            ? prepare_printer_width(view_scale, get_prepare_toolbar_width())
            : (show_summary ? 239.0f : 300.0f) * view_scale;
        const float summary_padding = integrated_toolbar ? GLToolbar::Prepare_Padding_X : 10.0f;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, show_summary ? ImVec2(summary_padding, 0.0f) * view_scale : normal_padding);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, show_summary ? ImVec2(4.0f, 0.0f) * view_scale : normal_spacing);
        const float panel_left_inset = printer_panel_left_inset * view_scale;
        const float panel_top_inset = 5.0f * view_scale;
        const ImVec2 panel_origin = m_canvas_type == ECanvasType::CanvasView3D
            ? (integrated_toolbar
                ? ImVec2(get_prepare_toolbar_left(), get_prepare_toolbar_inset())
                : ImVec2(panel_left_inset, panel_top_inset))
            : ImVec2((90.0f + 35.0f) * view_scale, 10.0f * view_scale);
        const float panel_gap = 8.0f * view_scale;

        const auto set_next_panel_layout = [&](const ImVec2& position, float width) {
            imgui.set_next_window_pos(position.x, position.y, ImGuiCond_Always, 0.0f, 0.0f);
            ImGui::SetNextWindowSizeConstraints(ImVec2(width, -1), ImVec2(width, -1));
        };
        const auto draw_panel_shadow = [&]() {
            if (wxGetApp().get_shader("prepare_glass")) return;
            if (!is_dark) {
                const ImVec2 position = ImGui::GetWindowPos();
                const ImVec2 size = ImGui::GetWindowSize();
                LightTheme::draw_shadow(ImGui::GetBackgroundDrawList(), position,
                    ImVec2(position.x + size.x, position.y + size.y), ImGui::GetStyle().WindowRounding, view_scale);
                return;
            }
            if (!preview_panel)
                return;
            const ImGuiStyle& style     = ImGui::GetStyle();
            const ImVec2      win_pos   = ImGui::GetWindowPos();
            const ImVec2      win_sz    = ImGui::GetWindowSize();
            ImDrawList*       bg        = ImGui::GetBackgroundDrawList();
            const ImVec4      sh_rgb    = ImVec4(118.0f / 255.0f, 142.0f / 255.0f, 171.0f / 255.0f, 1.0f);
            const float       alphas[8] = {0.050f, 0.040f, 0.032f, 0.026f, 0.020f, 0.014f, 0.010f, 0.006f};
            const float       steps[8]  = {2.00f, 1.60f, 1.20f, 0.90f, 0.70f, 0.50f, 0.35f, 0.20f};
            for (int i = 0; i < 8; ++i) {
                const float spread = steps[i] * view_scale;
                const float round  = style.WindowRounding + spread;
                const float off_x  = spread * 0.10f;
                const float off_y  = spread * 0.80f;
                const ImU32 col    = ImGui::ColorConvertFloat4ToU32(
                    ImVec4(sh_rgb.x, sh_rgb.y, sh_rgb.z, alphas[i]));
                bg->AddRectFilled(ImVec2(win_pos.x - off_x, win_pos.y + off_y),
                                  ImVec2(win_pos.x + win_sz.x + off_x, win_pos.y + win_sz.y + off_y),
                                  col, round);
            }
        };
        const auto render_object_preview = [&](bool attached = false) {
            if (obj_list->get_left_panel_fold())
                return;

            if (attached) {
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f * view_scale);
                const ImVec2 pos = ImGui::GetCursorScreenPos();
                const float width = ImGui::GetContentRegionAvail().x;
                const ImU32 color = is_dark ? IM_COL32(87, 101, 119, 100) :
                    ImGui::ColorConvertFloat4ToU32(LightTheme::imgui(LightTheme::Role::BorderSubtle));
                ImGui::GetWindowDrawList()->AddLine(pos, pos + ImVec2(width, 0.0f), color);
                ImGui::Dummy(ImVec2(width, std::max(1.0f, view_scale)));
            } else {
                ImGui::Dummy(ImVec2(0.0f, 5.0f * view_scale));
            }
            const bool show_objects = _render_global_objects_switch_button();
            if (show_objects) {
                ImGui::Dummy(ImVec2(0.0f, 5.0f * view_scale));
                const float table_top = ImGui::GetWindowPos().y + ImGui::GetCursorPosY();
                const float table_height_limit = attached && prepare_printer_bottom >= 0.0f
                    ? std::max(ImGui::GetFrameHeightWithSpacing(), prepare_printer_bottom - table_top - ImGui::GetStyle().WindowPadding.y)
                    : -1.0f;
                obj_list->render_plate_tree_by_ImGui(table_height_limit);
            }
        };

        PartPlate* grouping_plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
        const GCodeProcessorResult* grouping_result =
            grouping_plate != nullptr ? grouping_plate->get_slice_result() : nullptr;
        const bool has_filament_grouping_result =
            !wxGetApp().plater()->is_background_process_slicing() && grouping_plate != nullptr &&
            grouping_plate->is_slice_result_valid() && grouping_result != nullptr &&
            grouping_result->generated_filament_map_present && !grouping_result->generated_filament_map.empty();
        const bool separate_grouping_panel =
            preview_panel && !is_all_plates_selected() && has_filament_grouping_result &&
            grouping_plate->slice_grouping_confirmed() && !wxGetApp().plater()->only_gcode_mode() &&
            !wxGetApp().plater()->using_exported_file();
        if (integrated_toolbar) {
            // Keep this transparent summary at a fixed width when the full panel opens.
            // Its background is the same GL surface used by the adjacent toolbar.
            float nozzle_top = -1.0f;
            imgui.set_next_window_pos(panel_origin.x, panel_origin.y, ImGuiCond_Always, 0.0f, 0.0f);
            ImGui::SetNextWindowSize(ImVec2(min_width, GLToolbar::Prepare_Height * view_scale), ImGuiCond_Always);
            if (ImGui::Begin("##printer_toolbar_summary", nullptr,
                    static_cast<ImGuiWindowFlags>(window_flags | ImGuiWindowFlags_NoBackground))) {
                obj_list->render_printer_preset_by_ImGui(true, true, &nozzle_top);
                m_printer_objects_panel_size = ImGui::GetWindowSize();
                m_printer_objects_panel_pos = ImGui::GetWindowPos();
            }
            ImGui::End();

            const float expanded_top = panel_origin.y + GLToolbar::Prepare_Height * view_scale;
            if (!obj_list->get_left_panel_fold() && m_printer_objects_panel_size.x > 0.0f && prepare_printer_bottom > expanded_top) {
                const float width = m_printer_objects_panel_size.x;
                // The expanded options start at the bottom edge of the single-row toolbar.
                const float options_top = expanded_top;
                imgui.set_next_window_pos(m_printer_objects_panel_pos.x, options_top, ImGuiCond_Always, 0.0f, 0.0f);
                ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, prepare_printer_bottom - options_top));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 12.0f) * view_scale);
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f, 8.0f) * view_scale);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
                // Opening the options must not give navigation focus to the first dropdown.
                // Keep the outer scrollbar available for short windows, but leave wheel scrolling to the object list.
                const ImGuiWindowFlags options_flags = (window_flags & ~ImGuiWindowFlags_NoScrollbar) |
                    ImGuiWindowFlags_NoBackground |
                    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing;
                if (ImGui::Begin("##printer_toolbar_options", nullptr, options_flags)) {
                    const ImVec2 pos = ImGui::GetWindowPos();
                    const ImVec2 end = pos + ImGui::GetWindowSize();
                    // The toolbar glass pass uses this size to shade the connected outline.
                    if (!ImGui::GetCurrentWindow()->Hidden)
                        m_prepare_printer_options_size = ImVec2(end.x - pos.x, std::max(0.0f, end.y - expanded_top));
                    if (!wxGetApp().get_shader("prepare_glass")) {
                        const ImU32 fill = is_dark ? IM_COL32(32, 37, 44, 255) : ImGui::ColorConvertFloat4ToU32(bgc_light);
                        const ImU32 border = is_dark ? IM_COL32(59, 68, 79, 255) :
                            ImGui::ColorConvertFloat4ToU32(LightTheme::imgui(LightTheme::Role::BorderSubtle));
                        ImDrawList* draw = ImGui::GetWindowDrawList();
                        draw->PushClipRectFullScreen();
                        draw->AddRectFilled(pos, end, fill, rd, ImDrawFlags_RoundCornersBottom);
                        const ImVec2 stroke(std::max(1.0f, view_scale) * 0.5f, std::max(1.0f, view_scale) * 0.5f);
                        draw->AddRect(pos + stroke, end - stroke, border, rd, ImDrawFlags_RoundCornersBottom, stroke.x * 2.0f);
                        draw->PopClipRect();
                    }

                    if (nozzle_top >= 0.0f)
                        ImGui::SetCursorPosY(nozzle_top - pos.y);
                    obj_list->render_printer_options_by_ImGui(true);
                    render_object_preview(true);
                    m_printer_objects_panel_size.y = end.y - m_printer_objects_panel_pos.y;
                }
                ImGui::End();
                ImGui::PopStyleVar(3);
            }
        } else if (separate_grouping_panel) {
            const ImGuiWindowFlags auto_size_flags =
                static_cast<ImGuiWindowFlags>(window_flags | ImGuiWindowFlags_AlwaysAutoResize);
            ImVec2 printer_position = panel_origin;
            ImVec2 printer_size(min_width, 0.0f);
            float printer_bottom = panel_origin.y;

            set_next_panel_layout(panel_origin, min_width);
            wxGetApp().imgui()->prepare_glass_window("##printer_panel");
            if (ImGui::Begin("##printer_panel", nullptr, auto_size_flags)) {
                draw_panel_shadow();
                obj_list->render_printer_preset_by_ImGui(fold, preview_panel && !fold);
                render_object_preview();
                printer_position = ImGui::GetWindowPos();
                printer_size = ImGui::GetWindowSize();
                printer_bottom = printer_position.y + ImGui::GetCursorPosY() + ImGui::GetStyle().WindowPadding.y;
            }
            ImGui::End();

            const ImVec2 grouping_position(panel_origin.x, printer_bottom + panel_gap);
            float grouping_bottom = grouping_position.y;
            set_next_panel_layout(grouping_position, 300.0f * view_scale);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, normal_padding);
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, normal_spacing);
            wxGetApp().imgui()->prepare_glass_window("##filament_grouping_panel");
            if (ImGui::Begin("##filament_grouping_panel", nullptr, auto_size_flags)) {
                draw_panel_shadow();
                render_filament_nozzle_mapping_preview_summary(view_scale, m_gizmos);
                grouping_bottom = grouping_position.y + ImGui::GetCursorPosY() + ImGui::GetStyle().WindowPadding.y;
            }
            ImGui::End();
            ImGui::PopStyleVar(2);

            // BaseRenderer positions the real G-code preview below this public
            // panel rectangle. Include the independent grouping module in that
            // rectangle so the two separately rendered overlays cannot overlap.
            m_printer_objects_panel_pos = printer_position;
            m_printer_objects_panel_size = ImVec2(
                std::max(printer_size.x, 300.0f * view_scale), std::max(0.0f, grouping_bottom - printer_position.y));
        } else {
            set_next_panel_layout(panel_origin, min_width);
            wxGetApp().imgui()->prepare_glass_window("##obj_tree");
            if (ImGui::Begin("##obj_tree", nullptr, (ImGuiWindowFlags) window_flags)) {
                draw_panel_shadow();
                obj_list->render_printer_preset_by_ImGui(fold, preview_panel && !fold);
                render_object_preview();
                m_printer_objects_panel_size = ImGui::GetWindowSize();
                m_printer_objects_panel_pos  = ImGui::GetWindowPos();
            }
            ImGui::End();
        }

        ImGui::PopStyleColor(13);
        ImGui::PopStyleVar(4);
    }
}

bool GLCanvas3D::_render_global_objects_switch_button()
{
    const float scale   = get_scale();
    bool  enable_object = wxGetApp().params_panel()->get_switch_of_object();

    const auto select_mode = [&](bool objects) {
        if (objects == enable_object)
            return;
        if (objects)
            wxGetApp().params_panel()->switch_to_object();
        else
            wxGetApp().params_panel()->switch_to_global();
        set_as_dirty();
        request_extra_frames(2);
        wxGetApp().imgui()->set_requires_extra_frame();
    };

    std::string global  = _u8L("Global");
    std::string objects = _u8L("Objects");
    const float padding = 2.0f * scale;
    const ImVec2 inset(padding, padding);
    const auto& imgui = *wxGetApp().imgui();
    const float font_size = ImGui::ToolPopupFontPixelSize(scale); // 12 pt at 96 DPI.
    ImFont* font = imgui.tool_popup_body_font(scale);
    if (!font)
        font = ImGui::GetFont();
    const ImVec2 global_text = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, global.c_str());
    const ImVec2 objects_text = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, objects.c_str());
    const float available_width = ImGui::GetContentRegionAvail().x - 2.0f * padding;
    if (available_width <= 0.0f)
        return enable_object;

    // Keep the 104 x 28 design width for short labels and allow longer translations to fit.
    const float segment_width = std::min(std::max(50.0f * scale, std::max(global_text.x, objects_text.x) + 12.0f * scale),
                                         available_width * 0.5f);
    const ImVec2 segment_size(segment_width, 24.0f * scale);
    const ImVec2 track_size(segment_width * 2.0f + 2.0f * padding, 28.0f * scale);
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const ImVec2 end = start + track_size;
    const ImVec2 line_inset(scale, scale);
    ImDrawList* draw = ImGui::GetWindowDrawList();

    const auto feedback = [&](bool selected, bool pressed) {
        const wxColour colour = scope_switch_feedback_colour(m_is_dark, selected, pressed);
        return IM_COL32(colour.Red(), colour.Green(), colour.Blue(), colour.Alpha());
    };

    // Fill both track layers with concentric curves to keep the rim even.
    const ImU32 track_color = m_is_dark ? IM_COL32(37, 42, 50, 255) : IM_COL32(247, 248, 250, 255);
    const ImU32 track_border = m_is_dark ? IM_COL32(86, 99, 114, 255) : IM_COL32(219, 221, 229, 255);
    ImGuiWrapper::draw_scope_switch_capsule(*draw, start, end, track_border);
    ImGuiWrapper::draw_scope_switch_capsule(*draw, start + line_inset, end - line_inset, track_color);

    const ImVec2 global_pos = start + inset;
    const ImVec2 objects_pos = global_pos + ImVec2(segment_width, 0.0f);

    ImGui::BeginGroup();
    ImGui::Dummy(track_size);
    ImGui::SetCursorScreenPos(global_pos);
    const bool global_clicked = ImGui::InvisibleButton("##printer_global", segment_size);
    const bool global_hovered = ImGui::IsItemHovered();
    const bool global_pressed = global_hovered && ImGui::IsItemActive();
    ImGui::SetCursorScreenPos(objects_pos);
    const bool objects_clicked = ImGui::InvisibleButton("##printer_objects", segment_size);
    const bool objects_hovered = ImGui::IsItemHovered();
    const bool objects_pressed = objects_hovered && ImGui::IsItemActive();

    if (global_clicked || objects_clicked) {
        select_mode(objects_clicked);
        enable_object = wxGetApp().params_panel()->get_switch_of_object();
    }

    const bool thumb_hovered = enable_object ? objects_hovered : global_hovered;
    const bool thumb_pressed = enable_object ? objects_pressed : global_pressed;
    const bool other_pressed = enable_object ? global_pressed : objects_pressed;
    if (other_pressed) {
        const ImVec2 hover_pos = enable_object ? global_pos : objects_pos;
        ImGuiWrapper::draw_scope_switch_capsule(*draw, hover_pos, hover_pos + segment_size, feedback(false, other_pressed));
    }

    const ImVec2 lens_min = enable_object ? objects_pos : global_pos;
    const ImVec2 lens_max = lens_min + segment_size;
    ImGuiWrapper::draw_scope_switch_capsule(*draw, lens_min, lens_max, IM_COL32(31, 202, 99, 255));
    if (thumb_hovered)
        ImGuiWrapper::draw_scope_switch_capsule(*draw, lens_min, lens_max, feedback(true, thumb_pressed));

    const ImU32 selected_text = IM_COL32_WHITE;
    const auto render_label = [&](const ImVec2& lo, const std::string& label, const ImVec2& text_size,
                                  bool hovered, bool pressed) {
        const ImVec2 hi = lo + segment_size;
        const ImVec2 text_pos(lo.x + std::max(3.0f * scale, (segment_width - text_size.x) * 0.5f),
                              lo.y + (segment_size.y - text_size.y) * 0.5f);
        const ImVec4 clip(lo.x, lo.y, hi.x - 3.0f * scale, hi.y);
        const float center_x = lo.x + segment_width * 0.5f;
        const bool over_thumb = center_x >= lens_min.x && center_x < lens_max.x;
        const auto ink = ControlFeedback::scope_text(m_is_dark, hovered && !pressed);
        const ImU32 idle_text = IM_COL32(ink.r, ink.g, ink.b, 255);
        draw->AddText(font, font_size, text_pos, over_thumb ? selected_text : idle_text, label.c_str(), nullptr, 0.0f, &clip);
        if (hovered && text_size.x > segment_width - 6.0f * scale)
            ImGui::SetTooltip("%s", label.c_str());
    };
    render_label(global_pos, global, global_text, global_hovered, global_pressed);
    render_label(objects_pos, objects, objects_text, objects_hovered, objects_pressed);
    ImGui::EndGroup();
    return enable_object;
}

float GLCanvas3D::_right_leaning_widget_margin() const
{
    return is_layers_editing_enabled() ? GLCanvas3D::LayersEditing::THICKNESS_BAR_WIDTH + _layer_editing_profile_right_margin() : 0.0f;
}

float GLCanvas3D::_layer_editing_profile_right_margin() const
{
    auto* plater = wxGetApp().plater();
    return plater && plater->get_sidebar_docking_state() == Sidebar::Right && !plater->is_sidebar_collapsed() &&
            plater->get_process_toolbar().is_enabled() ? plater->get_process_toolbar().get_width() + 1.0f : 1.0f;
}

void GLCanvas3D::set_left_panel_fold(ECanvasType type, bool fold) {}

const ModelVolume* get_model_volume(const GLVolume& v, const Model& model)
{
    const ModelVolume* ret = nullptr;

    if (v.object_idx() < (int) model.objects.size()) {
        const ModelObject* obj = model.objects[v.object_idx()];
        if (v.volume_idx() < (int) obj->volumes.size())
            ret = obj->volumes[v.volume_idx()];
    }

    return ret;
}

ModelVolume* get_model_volume(const ObjectID& volume_id, const ModelObjectPtrs& objects)
{
    for (const ModelObject* obj : objects)
        for (ModelVolume* vol : obj->volumes)
            if (vol->id() == volume_id)
                return vol;
    return nullptr;
}

ModelVolume* get_model_volume(const GLVolume& v, const ModelObject& object)
{
    if (v.volume_idx() < 0)
        return nullptr;

    size_t volume_idx = static_cast<size_t>(v.volume_idx());
    if (volume_idx >= object.volumes.size())
        return nullptr;

    return object.volumes[volume_idx];
}

ModelVolume* get_model_volume(const GLVolume& v, const ModelObjectPtrs& objects)
{
    if (v.object_idx() < 0)
        return nullptr;
    size_t objext_idx = static_cast<size_t>(v.object_idx());
    if (objext_idx >= objects.size())
        return nullptr;
    if (objects[objext_idx] == nullptr)
        return nullptr;
    return get_model_volume(v, *objects[objext_idx]);
}

GLVolume* get_first_hovered_gl_volume(const GLCanvas3D& canvas)
{
    int hovered_id_signed = canvas.get_first_hover_volume_idx();
    if (hovered_id_signed < 0)
        return nullptr;

    size_t              hovered_id = static_cast<size_t>(hovered_id_signed);
    const GLVolumePtrs& volumes    = canvas.get_volumes().volumes;
    if (hovered_id >= volumes.size())
        return nullptr;

    return volumes[hovered_id];
}

GLVolume* get_selected_gl_volume(const GLCanvas3D& canvas)
{
    const GLVolume* gl_volume = get_selected_gl_volume(canvas.get_selection());
    if (gl_volume == nullptr)
        return nullptr;

    const GLVolumePtrs& gl_volumes = canvas.get_volumes().volumes;
    for (GLVolume* v : gl_volumes)
        if (v->composite_id == gl_volume->composite_id)
            return v;
    return nullptr;
}

ModelObject* get_model_object(const GLVolume& gl_volume, const Model& model) { return get_model_object(gl_volume, model.objects); }

ModelObject* get_model_object(const GLVolume& gl_volume, const ModelObjectPtrs& objects)
{
    if (gl_volume.object_idx() < 0)
        return nullptr;
    size_t objext_idx = static_cast<size_t>(gl_volume.object_idx());
    if (objext_idx >= objects.size())
        return nullptr;
    return objects[objext_idx];
}

ModelInstance* get_model_instance(const GLVolume& gl_volume, const Model& model) { return get_model_instance(gl_volume, model.objects); }

ModelInstance* get_model_instance(const GLVolume& gl_volume, const ModelObjectPtrs& objects)
{
    if (gl_volume.instance_idx() < 0)
        return nullptr;
    ModelObject* object = get_model_object(gl_volume, objects);
    return object ? get_model_instance(gl_volume, *object) : nullptr;
}

ModelInstance* get_model_instance(const GLVolume& gl_volume, const ModelObject& object)
{
    if (gl_volume.instance_idx() < 0)
        return nullptr;
    size_t instance_idx = static_cast<size_t>(gl_volume.instance_idx());
    if (instance_idx >= object.instances.size())
        return nullptr;
    return object.instances[instance_idx];
}

void GLCanvas3D::set_mouse_scheme(int scheme)
{
    scheme = (scheme == 0) ? 0 : 1;
    if (m_mouse_scheme == scheme)
        return;
    m_mouse_scheme = scheme;
    wxGetApp().app_config->set("mouse_scheme", std::to_string(scheme));
    request_extra_frame();
}

void GLCanvas3D::OnMouseSchemeChanged(wxCommandEvent& e)
{
    const int s = e.GetInt();
    if (s != m_mouse_scheme) {
        m_mouse_scheme = (s == 1 ? 1 : 0);
    }
}

}} // namespace Slic3r::GUI

namespace Slic3r {

void GLVolumeCollection::set_use_volume_color_override(bool use)
{
    if (!use) {
        clear_all_volume_color_overrides();
        return;
    }
    m_use_volume_color_override = true;
}

void GLVolumeCollection::set_volume_color_override(unsigned int volume_idx, const std::array<float, 4>& color)
{
    if (volume_idx >= volumes.size())
        return;
    GLVolume* v = volumes[volume_idx];
    if (v == nullptr)
        return;

    m_use_volume_color_override = true;
    const ColorRGBA override_color(color[0], color[1], color[2], color[3]);
    auto            it = m_volume_color_overrides.find(volume_idx);
    if (it == m_volume_color_overrides.end()) {
        m_volume_color_overrides.emplace(volume_idx,
                                         VolumeColorOverrideState{v->color, v->force_native_color, v->force_neutral_color, override_color});
    } else {
        it->second.override_color = override_color;
    }

    v->color               = override_color;
    v->force_native_color  = true;
    v->force_neutral_color = false;
}

void GLVolumeCollection::set_volumes_color_override(const std::vector<unsigned int>& volume_indices, const std::array<float, 4>& color)
{
    m_use_volume_color_override = true;
    for (unsigned int idx : volume_indices)
        set_volume_color_override(idx, color);
}

void GLVolumeCollection::clear_volume_color_override(unsigned int volume_idx)
{
    auto it = m_volume_color_overrides.find(volume_idx);
    if (it == m_volume_color_overrides.end())
        return;

    if (volume_idx < volumes.size()) {
        if (GLVolume* v = volumes[volume_idx]) {
            v->color               = it->second.original_color;
            v->force_native_color  = it->second.original_force_native_color;
            v->force_neutral_color = it->second.original_force_neutral_color;
        }
    }

    m_volume_color_overrides.erase(it);
    if (m_volume_color_overrides.empty())
        m_use_volume_color_override = false;
}

void GLVolumeCollection::clear_all_volume_color_overrides()
{
    for (const auto& kv : m_volume_color_overrides) {
        unsigned int                    idx = kv.first;
        const VolumeColorOverrideState& st  = kv.second;
        if (idx >= volumes.size())
            continue;
        GLVolume* v = volumes[idx];
        if (v == nullptr)
            continue;
        v->color               = st.original_color;
        v->force_native_color  = st.original_force_native_color;
        v->force_neutral_color = st.original_force_neutral_color;
    }

    m_volume_color_overrides.clear();
    m_use_volume_color_override = false;
}

void GLVolumeCollection::remap_volume_color_overrides(const std::vector<size_t>& old_to_new)
{
    if (!m_use_volume_color_override || m_volume_color_overrides.empty())
        return;

    std::unordered_map<unsigned int, VolumeColorOverrideState> new_overrides;
    new_overrides.reserve(m_volume_color_overrides.size());

    for (const auto& kv : m_volume_color_overrides) {
        const unsigned int              old_idx   = kv.first;
        const VolumeColorOverrideState& old_state = kv.second;
        if (old_idx >= old_to_new.size())
            continue;

        const size_t new_idx_sz = old_to_new[old_idx];
        if (new_idx_sz == size_t(-1) || new_idx_sz >= volumes.size())
            continue;

        GLVolume* v = volumes[new_idx_sz];
        if (v == nullptr)
            continue;

        VolumeColorOverrideState st = old_state;
        // After a scene reload, base colors/flags may have changed. Capture current values as "original",
        // then re-apply the boolean override color to keep the gizmo visualization stable.
        st.original_color               = v->color;
        st.original_force_native_color  = v->force_native_color;
        st.original_force_neutral_color = v->force_neutral_color;

        v->color               = st.override_color;
        v->force_native_color  = true;
        v->force_neutral_color = false;

        new_overrides.emplace((unsigned int) new_idx_sz, st);
    }

    m_volume_color_overrides.swap(new_overrides);
    if (m_volume_color_overrides.empty())
        m_use_volume_color_override = false;
}

} // namespace Slic3r
