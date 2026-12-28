#include "slic3r/Utils/TestHelper.hpp"
#include "GLGizmoFdmSupports.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/ModelInstance.hpp"
//BBS
#include "libslic3r/Layer.hpp"
#include "libslic3r/Thread.hpp"

//#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/GUI/GUI.hpp"
//#include "slic3r/GUI/BedShapeDialog.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/Acceleration.hpp"
#include <imgui/imgui.h>
#include <imgui/imgui_internal.h>
#include <glad/gl.h>

#include <boost/log/trivial.hpp>
#include <algorithm>

namespace Slic3r::GUI {

GLGizmoFdmSupports::GLGizmoFdmSupports(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id)
    : GLGizmoPainterBase(parent, icon_filename, sprite_id), m_current_tool(ImGui::CircleButtonIcon)
{
    m_tool_type = ToolType::BRUSH;
    m_cursor_type = TriangleSelector::CursorType::CIRCLE;
}

void GLGizmoFdmSupports::on_shutdown()
{
    //BBS
    //wait the thread
    if (m_thread.joinable()) {
        Print *print = m_print_instance.print_object->print();
        if (print) {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << "cancel the print";
            print->cancel();
        }
        //join the thread
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << "try to join thread for 2000 ms";
        auto ret = m_thread.try_join_for(boost::chrono::milliseconds(2000));
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << "join thread returns "<<ret;
    }

    m_print_instance.print_object = NULL;
    m_print_instance.model_instance = NULL;

    m_highlight_by_angle_threshold_deg = 0.f;
    m_parent.use_slope(false);
    m_parent.toggle_model_objects_visibility(true);
}

//BBS: add on_open
void GLGizmoFdmSupports::on_opening()
{
    m_angle_threshold_deg = 40;
    m_parent.set_slope_normal_angle(90.f - m_angle_threshold_deg);
    if (! m_parent.is_using_slope()) {
        m_parent.use_slope(true);
        m_parent.set_as_dirty();
    }
    m_print_instance.print_object = NULL;
    m_print_instance.model_instance = NULL;
    m_edit_state = state_idle;

    m_volume_ready = false;
    m_volume_valid = false;
}

std::string GLGizmoFdmSupports::on_get_name() const
{
    return _u8L("Supports Painting");
}

bool GLGizmoFdmSupports::on_init()
{
    // BBS
    m_shortcut_key = WXK_CONTROL_L;

    m_desc["clipping_of_view_caption"] = _L("Alt + Mouse wheel");
    m_desc["clipping_of_view"]      = _L("Section view");
    m_desc["reset_direction"]       = _L("Reset direction");
    m_desc["cursor_size_caption"]   = _L("Ctrl + Mouse wheel");
    m_desc["cursor_size"]           = _L("Pen size");
    m_desc["enforce_caption"]       = _L("Left mouse button");
    m_desc["enforce"]               = _L("Enforce supports");
    m_desc["block_caption"]         = _L("Right mouse button");
    m_desc["block"]                 = _L("Block supports");
    m_desc["remove_caption"]        = _L("Shift + Left mouse button");
    m_desc["remove"]                = _L("Erase");
    m_desc["remove_all"]            = _L("Erase all painting");
    m_desc["highlight_by_angle"]    = _L("Highlight overhang areas");
    m_desc["gap_fill"]              = _L("Gap fill");
    m_desc["perform"]               = _L("Perform");
    m_desc["gap_area_caption"]      = _L("Ctrl + Mouse wheel");
    m_desc["gap_area"]              = _L("Gap area");
    m_desc["tool_type"]             = _L("Tool type");
    m_desc["smart_fill_angle_caption"] = _L("Ctrl + Mouse wheel");
    m_desc["smart_fill_angle"]      = _L("Smart fill angle");
    m_desc["on_overhangs_only"] = _L("On overhangs only");

    memset(&m_print_instance, sizeof(m_print_instance), 0);
    return true;
}

void GLGizmoFdmSupports::render_painter_gizmo()
{
    const Selection& selection = m_parent.get_selection();

    glsafe(::glEnable(GL_BLEND));
    glsafe(::glEnable(GL_DEPTH_TEST));

    render_triangles(selection);
    //BBS: draw support volumes
    if (m_volume_ready && m_support_volume && (m_edit_state != state_generating))
    {
        // TODO: FIXME
        m_support_volume->set_render_color({0.f, 0.7f, 0.f, 0.7f});
        m_support_volume->render();
    }

    m_c->object_clipper()->render_cut();
    m_c->instances_hider()->render_cut();
    render_cursor();

    if (auto* plater = wxGetApp().plater())
        plater->close_support_manual_hint();

    glsafe(::glDisable(GL_BLEND));
}

// BBS
bool GLGizmoFdmSupports::on_key_down_select_tool_type(int keyCode) {
    const auto old_tool = m_current_tool;
    switch (keyCode)
    {
    case 'F':
        m_current_tool = ImGui::FillButtonIcon;
        break;
    case 'S':
        m_current_tool = ImGui::SphereButtonIcon;
        break;
    case 'C':
        m_current_tool = ImGui::CircleButtonIcon;
        break;
    case 'G':
        m_current_tool = ImGui::GapFillIcon;
        break;
    default:
        return false;
    }
    tool_changed(old_tool, m_current_tool);
    return true;
}

// BBS
void GLGizmoFdmSupports::render_triangles(const Selection& selection) const
{
    ClippingPlaneDataWrapper clp_data = this->get_clipping_plane_data();
    auto* shader = wxGetApp().get_shader("mm_gouraud");
    if (!shader)
        return;
    shader->start_using();
    shader->set_uniform("clipping_plane", clp_data.clp_dataf);
    shader->set_uniform("z_range", clp_data.z_range);
    ScopeGuard guard([shader]() { if (shader) shader->stop_using(); });

    const ModelObject* mo = m_c->selection_info()->model_object();
    if (mo == nullptr)
    {
        return;
    }
    
    int                mesh_id = -1;
    for (const ModelVolume* mv : mo->volumes) {
        if (!mv->is_model_part())
            continue;

        ++mesh_id;

        const Transform3d trafo_matrix = mo->instances[selection.get_instance_idx()]->get_transformation().get_matrix() * mv->get_matrix();

        bool is_left_handed = trafo_matrix.matrix().determinant() < 0.;
        if (is_left_handed)
            glsafe(::glFrontFace(GL_CW));

        const Camera& camera = wxGetApp().plater()->get_camera();
        const Transform3d& view_matrix = camera.get_view_matrix();
        shader->set_uniform("view_model_matrix", view_matrix * trafo_matrix);
        shader->set_uniform("projection_matrix", camera.get_projection_matrix());
        const Matrix3d view_normal_matrix = view_matrix.matrix().block(0, 0, 3, 3) * trafo_matrix.matrix().block(0, 0, 3, 3).inverse().transpose();
        shader->set_uniform("view_normal_matrix", view_normal_matrix);

        float normal_z = -::cos(Geometry::deg2rad(m_highlight_by_angle_threshold_deg));
        Matrix3f normal_matrix = static_cast<Matrix3f>(trafo_matrix.matrix().block(0, 0, 3, 3).inverse().transpose().cast<float>());

        shader->set_uniform("volume_world_matrix", trafo_matrix);
        shader->set_uniform("volume_mirrored", is_left_handed);
        shader->set_uniform("slope.actived", m_parent.is_using_slope());
        shader->set_uniform("slope.volume_world_normal_matrix", normal_matrix);
        shader->set_uniform("slope.normal_z", normal_z);
        render_selector_mesh(mesh_id, trafo_matrix);

        if (is_left_handed)
            glsafe(::glFrontFace(GL_CCW));
    }
}

void GLGizmoFdmSupports::on_set_state()
{
    GLGizmoPainterBase::on_set_state();

    if (get_state() == On) {
        m_support_threshold_angle = -1;
    }
    else if (get_state() == Off) {
        ModelObject* mo = m_c->selection_info()->model_object();
        if (mo) Slic3r::save_object_mesh(*mo);
    }
}

void GLGizmoFdmSupports::on_render_input_window(float x, float y, float bottom_limit, bool force_update_pos)
{
    init_print_instance();
    if (! m_c->selection_info()->model_object())
        return;
    if (Test::enable_test) Test::gpu_paint_test_begin_ui_frame();

    auto* model_tab = dynamic_cast<TabPrintModel*>(wxGetApp().get_model_tab());
    if (!model_tab)
        return;

    // BBS
    wchar_t old_tool = m_current_tool;

    int support_threshold_angle = get_selection_support_threshold_angle();
    // when support painting tool is on, reset highlight threshold angle
    if (m_support_threshold_angle == -1) {
        m_highlight_by_angle_threshold_deg = support_threshold_angle;
        m_parent.set_slope_normal_angle(90.f - m_highlight_by_angle_threshold_deg);
    }
    m_support_threshold_angle = support_threshold_angle;

    const float approx_height = m_imgui->scaled(23.f);
    y = std::min(y, bottom_limit - approx_height);

    GizmoImguiSetNextWIndowPos(x, y, ImGuiCond_Always, 0.0f, 0.0f, force_update_pos);

    //BBS
    ImGuiWrapper::push_toolbar_style(m_parent.get_scale());
    GizmoImguiBegin(get_name(false), ImGuiWrapper::TOOLBAR_WINDOW_FLAGS);

    // First calculate width of all the texts that are could possibly be shown. We will decide set the dialog width based on that:
    const float space_size = m_imgui->get_style_scaling() * 8;
    const float slider_label_padding = ImGui::GetStyle().WindowPadding.x + 8.0f * m_parent.get_scale();
    const float clipping_slider_left = m_imgui->clipping_slider_offset(m_desc.at("clipping_of_view"), m_desc.at("reset_direction"));
    const float cursor_slider_left      = m_imgui->calc_text_size(m_desc.at("cursor_size")).x + slider_label_padding;
    const float gap_fill_slider_left    = m_imgui->calc_text_size(m_desc.at("gap_fill")).x + slider_label_padding;
    const float highlight_slider_left   = m_imgui->calc_text_size(m_desc.at("highlight_by_angle")).x + slider_label_padding;
    const float on_overhangs_only_width  = m_imgui->calc_text_size(m_desc["on_overhangs_only"]).x + m_imgui->scaled(1.5f);
    const float remove_btn_width        = m_imgui->calc_text_size(m_desc.at("remove_all")).x + m_imgui->scaled(1.5f);
    const float filter_btn_width        = m_imgui->calc_text_size(m_desc.at("perform")).x + m_imgui->scaled(1.5f);
    const float gap_area_txt_width = m_imgui->calc_text_size(m_desc.at("gap_area")).x + slider_label_padding;
    const float smart_fill_angle_txt_width = m_imgui->calc_text_size(m_desc.at("smart_fill_angle")).x + slider_label_padding;
    const float buttons_width           = remove_btn_width + filter_btn_width + m_imgui->scaled(1.5f);

    const float tips_width           = m_imgui->calc_text_size(_L("Auto support threshold angle: ") + " 90 ").x + m_imgui->scaled(1.5f);
    const float minimal_slider_width = m_imgui->scaled(4.f);

    float caption_max    = 0.f;
    float total_text_max = 0.f;
    for (const auto &t : std::array<std::string, 5>{"enforce", "block", "remove", "cursor_size", "clipping_of_view"}) {
        caption_max    = std::max(caption_max, m_imgui->calc_text_size(m_desc[t + "_caption"]).x);
        total_text_max = std::max(total_text_max, m_imgui->calc_text_size(m_desc[t]).x);
    }
    total_text_max += caption_max + m_imgui->scaled(1.f);
    caption_max += m_imgui->scaled(1.f);

    const float sliders_left_width = std::max({gap_area_txt_width, smart_fill_angle_txt_width, cursor_slider_left,
                                               clipping_slider_left, highlight_slider_left, gap_fill_slider_left});
    const float slider_icon_width  = m_imgui->get_slider_icon_size().x;
    const float max_tooltip_width = ImGui::GetFontSize() * 20.0f;

    const float sliders_width = m_imgui->scaled(7.0f);
    const float drag_left_width = sliders_left_width + sliders_width + 12.0f * m_parent.get_scale();

    float drag_pos_times     = 0.7;

    const bool support_enabled = boost::any_cast<bool>(model_tab->value("enable_support"));
    const int support_type = static_cast<int>(boost::any_cast<SupportType>(model_tab->value("support_type")));
    m_IsSupport = support_enabled;
    m_CurType = support_type;

    const bool option_busy = gpu_paint_acceleration_enabled() && !gpu_paint_input_activity().can_begin();
    const auto set_support_option = [this, model_tab, option_busy](const t_config_option_key& key, const boost::any& value) {
        const auto page = model_tab->get_page(L("Support"));
        const auto group = page ? page->get_optgroup(L("Support")) : nullptr;
        if (!group || option_busy)
            return;
        // The active object page may show the same option under Frequent.
        if (Field* field = model_tab->get_field(key))
            field->set_value(value, false);
        group->on_change_OG(key, value);
    };

    m_imgui->disabled_begin(option_busy);
    ImGui::AlignTextToFramePadding();
    m_imgui->text(_L("Enable support"));
    ImGui::SameLine();
    m_imgui->bbl_checkbox("", m_IsSupport);
    if (Test::enable_test) {
        const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
        Test::gpu_paint_test_record_ui_rect("support.enabled",a.x,a.y,b.x,b.y,!option_busy,m_IsSupport);
    }

    if (m_IsSupport != support_enabled)
        set_support_option("enable_support", m_IsSupport);
    m_imgui->disabled_end();
    // 绂佺敤褰撳墠椤甸潰
    ImGui::PushItemFlag(ImGuiItemFlags_Disabled, !m_IsSupport);
    m_imgui->disabled_begin(option_busy);
    render_combo(_u8L("Type"), m_SupportTypes, m_CurType);
    m_imgui->disabled_end();
    if (m_CurType != support_type)
        set_support_option("support_type", m_CurType);

    ImGui::AlignTextToFramePadding();
    m_imgui->text(m_desc.at("tool_type"));
    std::array<wchar_t, 4> tool_ids = { ImGui::CircleButtonIcon, ImGui::SphereButtonIcon, ImGui::FillButtonIcon, ImGui::GapFillIcon };
    std::array<wchar_t, 4> icons;
    if (m_is_dark_mode)
        icons = { ImGui::CircleButtonDarkIcon, ImGui::SphereButtonDarkIcon, ImGui::FillButtonDarkIcon, ImGui::GapFillDarkIcon };
    else
        icons = { ImGui::CircleButtonIcon, ImGui::SphereButtonIcon, ImGui::FillButtonIcon, ImGui::GapFillIcon };

    const ImVec2 tool_size(28.f * m_parent.get_scale(), 28.f * m_parent.get_scale());
    std::array<wxString, 4> tool_tips = { _L("Circle"), _L("Sphere"), _L("Fill"), _L("Gap Fill") };
    for (int i = 0; i < tool_ids.size(); i++) {
        std::string  str_label = std::string("##");
        std::wstring btn_name = icons[i] + boost::nowide::widen(str_label);

        if (i != 0) ImGui::SameLine();
        const bool btn_clicked = ImGuiWrapper::paint_tool_button(into_u8(btn_name).c_str(), tool_size, m_current_tool == tool_ids[i]);
        if (Test::enable_test) {
            static constexpr const char* ids[]={"tool.circle","tool.sphere","tool.fill","tool.gap"};
            const auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect(ids[i],a.x,a.y,b.x,b.y,m_IsSupport,m_current_tool==tool_ids[i]);
        }
        if (btn_clicked && m_current_tool != tool_ids[i]) {
            m_current_tool = tool_ids[i];
            for (auto& triangle_selector : m_triangle_selectors) {
                triangle_selector->seed_fill_unselect_all_triangles();
                triangle_selector->request_update_render_data();
            }
        }

        if (ImGui::IsItemHovered()) {
            m_imgui->tooltip(tool_tips[i], max_tooltip_width);
        }
    }

    const float previous_overhang_angle = overhang_filter_angle();
    const float previous_smart_fill_angle = m_smart_fill_angle;
    m_imgui->bbl_checkbox(m_desc["on_overhangs_only"], m_paint_on_overhangs_only);
    if (Test::enable_test) {
        const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        Test::gpu_paint_test_record_ui_rect("support.overhang_only", a.x, a.y, b.x, b.y, m_IsSupport, m_paint_on_overhangs_only);
    }
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(format_wxstr(_L("Allows painting only on facets selected by: \"%1%\""), m_desc["highlight_by_angle"]), max_tooltip_width);
    ImGui::Separator();

    if (m_current_tool != old_tool)
        this->tool_changed(old_tool, m_current_tool);


    if (m_current_tool == ImGui::CircleButtonIcon) {
        m_cursor_type = TriangleSelector::CursorType::CIRCLE;
        m_tool_type = ToolType::BRUSH;

        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc.at("cursor_size"));
        ImGui::SameLine(sliders_left_width);
        ImGui::PushItemWidth(sliders_width);
        m_imgui->bbl_slider_float_style("##cursor_radius", &m_cursor_radius, CursorRadiusMin, CursorRadiusMax, "%.2f", 1.0f, true);
        ImGui::SameLine(drag_left_width);
        //ImGui::PushItemWidth(1.5 * slider_icon_width);
        //ImGui::BBLDragFloat("##cursor_radius_input", &m_cursor_radius, 0.05f, 0.0f, 0.0f, "%.2f");

        cp_drag_float("##cursor_radius_input", &m_cursor_radius, 0.10f, CursorRadiusMin, CursorRadiusMax, "%.2f");

    } else if (m_current_tool == ImGui::SphereButtonIcon) {
        m_cursor_type = TriangleSelector::CursorType::SPHERE;
        m_tool_type = ToolType::BRUSH;

        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc.at("cursor_size"));
        ImGui::SameLine(sliders_left_width);
        ImGui::PushItemWidth(sliders_width);
        m_imgui->bbl_slider_float_style("##cursor_radius", &m_cursor_radius, CursorRadiusMin, CursorRadiusMax, "%.2f", 1.0f, true);
        ImGui::SameLine(drag_left_width);
        //ImGui::PushItemWidth(1.5 * slider_icon_width);
        //ImGui::BBLDragFloat("##cursor_radius_input", &m_cursor_radius, 0.05f, 0.0f, 0.0f, "%.2f");

        cp_drag_float("##cursor_radius_input", &m_cursor_radius, 0.1f, CursorRadiusMin, CursorRadiusMax, "%.2f");

    } else if (m_current_tool == ImGui::FillButtonIcon) {
        m_cursor_type = TriangleSelector::CursorType::POINTER;
        m_tool_type = ToolType::SMART_FILL;

        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc.at("smart_fill_angle"));
        std::string format_str = std::string("%.f") + I18N::translate_utf8("", "Face angle threshold, placed after the number with no whitespace in between.");
        ImGui::SameLine(sliders_left_width);
        ImGui::PushItemWidth(sliders_width);
        m_imgui->bbl_slider_float_style("##smart_fill_angle", &m_smart_fill_angle, SmartFillAngleMin, SmartFillAngleMax, format_str.data(), 1.0f, true);
        ImGui::SameLine(drag_left_width);
        //ImGui::PushItemWidth(1.5 * slider_icon_width);
        //ImGui::BBLDragFloat("##smart_fill_angle_input", &m_smart_fill_angle, 0.05f, 0.0f, 0.0f, "%.2f");

        if (cp_drag_float("##smart_fill_angle_input", &m_smart_fill_angle, 1.0f, SmartFillAngleMin, SmartFillAngleMax, "%.2f"))
            m_smart_fill_angle = std::clamp(m_smart_fill_angle, SmartFillAngleMin, SmartFillAngleMax);

    } else if (m_current_tool == ImGui::GapFillIcon) {
        m_tool_type = ToolType::GAP_FILL;
        m_cursor_type = TriangleSelector::CursorType::POINTER;

        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc["gap_area"]);
        ImGui::SameLine(sliders_left_width);
        ImGui::PushItemWidth(sliders_width);
        std::string format_str = std::string("%.2f") + I18N::translate_utf8("", "Triangle patch area threshold,""triangle patch will be merged to neighbor if its area is less than threshold");
        m_imgui->bbl_slider_float_style("##gap_area", &TriangleSelectorPatch::gap_area, TriangleSelectorPatch::GapAreaMin, TriangleSelectorPatch::GapAreaMax, format_str.data(), 1.0f, true);
        ImGui::SameLine(drag_left_width);

        //ImGui::PushItemWidth(1.5 * slider_icon_width);
        //ImGui::BBLDragFloat("##gap_area_input", &TriangleSelectorPatch::gap_area, 0.05f, 0.0f, 0.0f, "%.2f");

        cp_drag_float("##gap_area_input", &TriangleSelectorPatch::gap_area, 0.1f, TriangleSelectorPatch::GapAreaMin,
                      TriangleSelectorPatch::GapAreaMax, "%.2f");
        ImGui::Dummy(ImVec2(0, 0));
    }

    float position_before_text_y = ImGui::GetCursorPos().y;
    ImGui::AlignTextToFramePadding();
    m_imgui->text(m_desc["highlight_by_angle"]);
    ImGui::AlignTextToFramePadding();
    float position_after_text_y = ImGui::GetCursorPos().y;
    ImGui::SameLine(sliders_left_width);

    float slider_height = m_imgui->get_slider_float_height();
    // Makes slider to be aligned to bottom of the multi-line text.
    float slider_start_position_y = std::max(position_before_text_y, position_after_text_y - slider_height);
    ImGui::SetCursorPosY(slider_start_position_y);

    std::string format_str = std::string("%.f");
    ImGui::PushItemWidth(sliders_width);
    wxString tooltip = _L("Highlight faces according to overhang angle.");
    const bool highlight_slider_changed = m_imgui->bbl_slider_float_style("##angle_threshold_deg", &m_highlight_by_angle_threshold_deg,
        0.f, 90.f, format_str.data(), 1.0f, true, tooltip);
    if (Test::enable_test) {
        const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        Test::gpu_paint_test_record_ui_rect("support.overhang_angle", a.x, a.y, b.x, b.y, m_IsSupport);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        if (m_support_threshold_angle != 0) {
            wxString str_tooltip = (_L("Auto support threshold angle: ") + std::to_string(m_support_threshold_angle));
            m_imgui->text_colored(ImGuiWrapper::COL_WINDOW_BG, str_tooltip);
        } else {
            wxString s_tooltip = (_L("No auto support"));
            m_imgui->text_colored(ImGuiWrapper::COL_WINDOW_BG, s_tooltip);
        }
        ImGui::EndTooltip();
    }
    ImGui::SameLine(drag_left_width);
    //ImGui::PushItemWidth(1.5 * slider_icon_width);
    //ImGui::BBLDragFloat("##angle_threshold_deg_input", &m_highlight_by_angle_threshold_deg, 0.05f, 0.0f, 0.0f, "%.2f");

    const bool highlight_input_changed = cp_drag_float("##angle_threshold_deg_input", &m_highlight_by_angle_threshold_deg,
        1.0f, 0.f, 90.f, "%.2f");
    if (highlight_slider_changed || highlight_input_changed) {
        m_highlight_by_angle_threshold_deg = std::clamp(m_highlight_by_angle_threshold_deg, 0.f, 90.f);
        m_parent.set_slope_normal_angle(90.f - m_highlight_by_angle_threshold_deg);
        if (!m_parent.is_using_slope())
            m_parent.use_slope(true);
        m_parent.set_as_dirty();
    }

    if (m_tool_type == ToolType::SMART_FILL &&
        (overhang_filter_angle() != previous_overhang_angle || m_smart_fill_angle != previous_smart_fill_angle)) {
        // The CPU fill applies the hover selection before selecting the clicked facet.
        for (auto& triangle_selector : m_triangle_selectors)
            triangle_selector->clear_seed_fill_preview();
        m_seed_fill_last_mesh_id = -1;
    }

    if (m_current_tool != ImGui::GapFillIcon) {
        ImGui::Separator();
        auto clp_dist = float(m_c->object_clipper()->get_position());
        const bool b_bbl_slider_float = render_section_view_slider(clp_dist, sliders_left_width, sliders_width,
            m_desc.at("clipping_of_view"), m_desc.at("reset_direction"));

        ImGui::SameLine(drag_left_width);
        //ImGui::PushItemWidth(1.5 * slider_icon_width);
        //bool b_drag_input = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");

        bool b_drag_input = cp_drag_float("##clp_dist_input", &clp_dist, 0.05f, 0.f, 1.f, "%.2f");

        if (b_bbl_slider_float || b_drag_input) m_c->object_clipper()->set_position_by_ratio(clp_dist, true);
    }

    ImGui::ToolPopupFooterSeparator();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGuiWrapper::tool_popup_button_gap(6.0f), 10.0f));
    show_tooltip_information();

    float f_scale =m_parent.get_gizmos_manager().get_layout_scale();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 4.0f * f_scale));

    ImGui::SameLine();

    // Perform button is for gap fill
    wxString gap_status_text;
    if (m_current_tool == ImGui::GapFillIcon) {
        const bool gap_ready = m_IsSupport && gpu_paint_input_activity().can_begin() && gpu_page_gap_ready();
        m_imgui->disabled_begin(!gap_ready);
        const bool perform_clicked = m_imgui->button(m_desc.at("perform"));
        if (Test::enable_test) {
            const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            Test::gpu_paint_test_record_ui_rect("gap.perform", a.x, a.y, b.x, b.y, gap_ready);
        }
        m_imgui->disabled_end();
        if (!gap_ready && m_IsSupport && gpu_paint_input_activity().can_begin() && gpu_page_fill_available(0)) {
            const auto status = m_gpu_page_gap_session ? m_gpu_page_gap_session->observation().status : PageFill::HoverStatus::Pending;
            gap_status_text = status == PageFill::HoverStatus::Rejected ?
                _L("Gap fill could not be prepared for this model's complex paint data. Your painting is retained. "
                   "Exit painting, turn off \"GPU-accelerated painting\" in Preferences, and try again.") :
                _L("Preparing gap fill...");
        }
        if (perform_clicked && !enqueue_gpu_region_operation(GpuPaintOperationKind::GapFill, 0)) {
            const auto apply_legacy_gap = [this]() {
                // Preflight every volume before demotion; retain Page history on refusal.
                for (int i = 0; i < m_triangle_selectors.size(); ++i)
                    if (!prepare_exact_legacy_selector_from_authority(i, "unsupported_gap_fill_preflight", false))
                        return;
                for (int i = 0; i < m_triangle_selectors.size(); ++i)
                    if (!prepare_exact_legacy_selector_from_authority(i, "unsupported_gap_fill", true))
                        return;
                const size_t snapshot_before = wxGetApp().plater()->get_active_snapshot_time();
                Plater::TakeSnapshot snapshot(wxGetApp().plater(), "Gap fill", UndoRedo::SnapshotType::GizmoAction);
                if (wxGetApp().plater()->get_active_snapshot_time() <= snapshot_before)
                    return;

                update_gap_fill_transforms();
                for (auto& selector : m_triangle_selectors) {
                    auto* ts_mm = dynamic_cast<TriangleSelectorPatch*>(selector.get());
                    ts_mm->ensure_render_data_ready_for_cpu_fallback();
                    ts_mm->update_selector_triangles();
                    ts_mm->request_update_render_data(true);
                }
                update_model_object();
                m_parent.set_as_dirty();
            };
            apply_legacy_gap();
        }
    }

    ImGui::SameLine();
    //The 鈥楻emove All鈥?function is always available.
    const bool page_disabled = !m_IsSupport;
    if (page_disabled) ImGui::PopItemFlag(); 

    const bool remove_all_clicked = m_imgui->button(m_desc.at("remove_all"));
    if (Test::enable_test) {
        const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        Test::gpu_paint_test_record_ui_rect("erase_all", a.x, a.y, b.x, b.y, !wants_canvas_navigation_only());
    }
    if (remove_all_clicked && !wants_canvas_navigation_only() &&
        !enqueue_gpu_region_operation(GpuPaintOperationKind::ClearAll, 0)) {
        const auto reset = [this]() {
            if (!prepare_gpu_paint_legacy_reset_snapshot())
                return;
            const size_t snapshot_before = wxGetApp().plater()->get_active_snapshot_time();
            Plater::TakeSnapshot snapshot(wxGetApp().plater(), "Reset selection", UndoRedo::SnapshotType::GizmoAction);
            if (wxGetApp().plater()->get_active_snapshot_time() <= snapshot_before)
                return;
            clear_gpu_paint_after_legacy_reset();
            ModelObject* mo = m_c->selection_info()->model_object();
            int idx = -1;
            for (ModelVolume* mv : mo->volumes)
                if (mv->is_model_part()) {
                    ++idx;
                    m_triangle_selectors[idx]->reset();
                    m_triangle_selectors[idx]->request_update_render_data(true);
                }
            update_model_object();
            m_parent.set_as_dirty();
        };
        if (!defer_internal_reset(reset))
            reset();
    }
    // Keep status text below the complete action row, including long translations.
    if (!gap_status_text.empty())
        m_imgui->text_wrapped(gap_status_text, ImGui::GetContentRegionAvail().x);
    if (page_disabled) ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
    ImGui::PopStyleVar(2);

    GizmoImguiEnd();

    // BBS
    ImGuiWrapper::pop_toolbar_style();
    // 鎭㈠鎺т欢鐘舵€?
    ImGui::PopItemFlag();
}

void GLGizmoFdmSupports::tool_changed(wchar_t old_tool, wchar_t new_tool)
{
    if ((old_tool == ImGui::GapFillIcon && new_tool == ImGui::GapFillIcon) ||
        (old_tool != ImGui::GapFillIcon && new_tool != ImGui::GapFillIcon))
        return;

    for (auto& selector_ptr : m_triangle_selectors) {
        TriangleSelectorPatch* tsp = dynamic_cast<TriangleSelectorPatch*>(selector_ptr.get());
        tsp->set_filter_state(new_tool == ImGui::GapFillIcon);
    }
}

void GLGizmoFdmSupports::show_tooltip_information()
{
    std::vector<std::string> tip_items;
    switch (m_tool_type) {
        case ToolType::BRUSH:
            tip_items = {"enforce", "block", "remove", "cursor_size", "clipping_of_view"};
            break;
        case ToolType::BUCKET_FILL:
            break;
        case ToolType::SMART_FILL:
            tip_items = {"enforce", "block", "remove", "smart_fill_angle", "clipping_of_view"};
            break;
        case ToolType::GAP_FILL:
            tip_items = {"gap_area"};
            break;
        default:
            break;
    }
    GLGizmosManager::ShortcutHelpRows rows;
    for (const auto& item : tip_items)
        rows.emplace_back(m_desc.at(std::string(item) + "_caption"), m_desc.at(item));
    m_parent.get_gizmos_manager().render_shortcut_help(rows);
}

// BBS
int GLGizmoFdmSupports::get_selection_support_threshold_angle()
{
    auto sel_info = m_c->selection_info();
    if (sel_info == nullptr)
        return -1;

    const DynamicPrintConfig& obj_cfg = sel_info->model_object()->config.get();
    const DynamicPrintConfig& glb_cfg = wxGetApp().preset_bundle->prints.get_edited_preset().config;
    bool enable_support = obj_cfg.option("enable_support") ? obj_cfg.opt_bool("enable_support") : glb_cfg.opt_bool("enable_support");
    SupportType support_type = obj_cfg.option("support_type") ? obj_cfg.opt_enum<SupportType>("support_type") : glb_cfg.opt_enum<SupportType>("support_type");
    int support_threshold_angle = obj_cfg.option("support_threshold_angle") ? obj_cfg.opt_int("support_threshold_angle") : glb_cfg.opt_int("support_threshold_angle");

    bool auto_support = enable_support && is_auto(support_type);
    return auto_support ? support_threshold_angle : 0;
}

void GLGizmoFdmSupports::select_facets_by_angle(float threshold_deg, bool block)
{
    float threshold = (float(M_PI)/180.f)*threshold_deg;
    const Selection& selection = m_parent.get_selection();
    const ModelObject* mo = m_c->selection_info()->model_object();
    const ModelInstance* mi = mo->instances[selection.get_instance_idx()];

    int mesh_id = -1;
    for (const ModelVolume* mv : mo->volumes) {
        if (! mv->is_model_part())
            continue;

        ++mesh_id;

        const Transform3d trafo_matrix = mi->get_matrix_no_offset() * mv->get_matrix_no_offset();
        Vec3f down  = (trafo_matrix.inverse() * (-Vec3d::UnitZ())).cast<float>().normalized();
        Vec3f limit = (trafo_matrix.inverse() * Vec3d(std::sin(threshold), 0, -std::cos(threshold))).cast<float>().normalized();

        float dot_limit = limit.dot(down);

        // Now calculate dot product of vert_direction and facets' normals.
        int idx = 0;
        const indexed_triangle_set &its = mv->mesh().its;
        for (const stl_triangle_vertex_indices &face : its.indices) {
            if (its_face_normal(its, face).dot(down) > dot_limit) {
                m_triangle_selectors[mesh_id]->set_facet(idx, block ? EnforcerBlockerType::BLOCKER : EnforcerBlockerType::ENFORCER);
                m_triangle_selectors.back()->request_update_render_data();
            }
            ++ idx;
        }
    }

    Plater::TakeSnapshot snapshot(wxGetApp().plater(), block ? "Block supports by angle"
                                                    : "Add supports by angle");
    update_model_object();
    m_parent.set_as_dirty();
}

//BBS: remove const
void GLGizmoFdmSupports::update_model_object()
{
    bool updated = false;
    ModelObject* mo = m_c->selection_info()->model_object();
    int idx = -1;
    for (ModelVolume* mv : mo->volumes) {
        if (! mv->is_model_part())
            continue;
        ++idx;
        updated |= update_gpu_paint_model_annotation(
            idx, *mv, mv->supported_facets);
    }

    if (updated) {
        const ModelObjectPtrs& mos = wxGetApp().model().objects;
        wxGetApp().obj_list()->update_info_items(std::find(mos.begin(), mos.end(), mo) - mos.begin());

        m_parent.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    }

    //BBS: invalid volume_support status
    invalid_support_volumes(true);
}

//BBS
void GLGizmoFdmSupports::update_from_model_object(bool first_update)
{
    wxBusyCursor wait;

    const ModelObject* mo = m_c->selection_info()->model_object();
    m_triangle_selectors.clear();
    //BBS: add timestamp logic
    m_volume_timestamps.clear();

    int volume_id = -1;
    std::vector<ColorRGBA> ebt_colors;
    ebt_colors.push_back(GLVolume::NEUTRAL_COLOR);
    ebt_colors.push_back(TriangleSelectorGUI::enforcers_color);
    ebt_colors.push_back(TriangleSelectorGUI::blockers_color);
    for (const ModelVolume* mv : mo->volumes) {
        if (! mv->is_model_part())
            continue;

        ++volume_id;

        // This mesh does not account for the possible Z up SLA offset.
        const TriangleMesh* mesh = &mv->mesh();
        auto selector = std::make_unique<TriangleSelectorPatch>(*mesh, ebt_colors);
        selector->set_filter_state(m_current_tool == ImGui::GapFillIcon);
        m_triangle_selectors.emplace_back(std::move(selector));
        // Reset of TriangleSelector is done inside TriangleSelectorGUI's constructor, so we don't need it to perform it again in deserialize().
        deserialize_gpu_paint_selector(*m_triangle_selectors.back(), *mv);
        m_triangle_selectors.back()->request_update_render_data();

        //BBS: add timestamp logic
        m_volume_timestamps.emplace_back(mv->supported_facets.timestamp());
    }

    //BBS: invalid volume_support status
    invalid_support_volumes(true);
}

PainterGizmoType GLGizmoFdmSupports::get_painter_type() const
{
    return PainterGizmoType::FDM_SUPPORTS;
}

bool GLGizmoFdmSupports::render_combo(const std::string& label, const std::vector<std::string>& lines, int& selection_idx)
{
    ImGui::AlignTextToFramePadding();
    bool   is_dark           = wxGetApp().dark_mode();
    ImVec4 borderColor_dark  = {110 / 255.f, 110 / 255.f, 114 / 255.f, 1.0f};
    ImVec4 borderColor_light = {214 / 255.0f, 214 / 255.0f, 220 / 255.0f, 1.0f};
    ImGui::PushStyleColor(ImGuiCol_Border, is_dark ? borderColor_dark : borderColor_light);
    ImGuiWrapper::push_combo_style(m_parent.get_scale());
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f);
    const bool is_changed = m_imgui->combo(label, lines, selection_idx, 0, 60.0f * m_parent.get_scale(), 120.0f * m_parent.get_scale());
    if (Test::enable_test) {
        const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        // The UI observer retains previous keys while the painter stays open.
        // Refresh the selected bit for every type, including the previous one.
        for (size_t row = 0; row < lines.size(); ++row)
            Test::gpu_paint_test_record_ui_rect("support.type." + std::to_string(row), a.x, a.y, b.x, b.y,
                                                m_IsSupport, static_cast<int>(row) == selection_idx);
        // The wrapper renders all four Selectables in a separate popup. Observe
        // its actual row span so tests can click it at any DPI and window size.
        const auto& popups = ImGui::GetCurrentContext()->OpenPopupStack;
        if (!popups.empty() && popups.back().PopupId == ImHashStr("##ComboPopup", 0, ImGui::GetItemID())) {
            if (const auto* popup = popups.back().Window) {
                const auto& last = popup->DC.LastItemRect;
                Test::gpu_paint_test_record_ui_rect("support.options", last.Min.x, popup->DC.CursorStartPos.y,
                                                    last.Max.x, last.Max.y, m_IsSupport, false);
            }
        }
    }
    ImGui::PopStyleVar();
    ImGuiWrapper::pop_combo_style();
    ImGui::PopStyleColor();
    return is_changed;
}

wxString GLGizmoFdmSupports::handle_snapshot_action_name(bool shift_down, GLGizmoPainterBase::Button button_down) const
{
    // BBS remove _L()
    wxString action_name;
    if (shift_down)
        action_name = ("Unselect all");
    else {
        if (button_down == Button::Left)
            action_name = ("Enforce supports");
        else
            action_name = ("Block supports");
    }
    return action_name;
}

//BBS
void GLGizmoFdmSupports::init_print_instance()
{
    const PrintObject* print_object = NULL;
    PrintInstance print_instance = { 0 };
    const Print *print = m_parent.fff_print();

    if (!m_c->selection_info() || (m_print_instance.print_object))
    {
        //no selection or already got a print instance before
        return;
    }
    const ModelObject* model_object = m_c->selection_info()->model_object();
    if (!model_object)
    {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",model_object is null, selection may have been cleared\n";
        return;
    }
    int instance_index = m_c->selection_info()->get_active_instance();
    if (instance_index < 0 || instance_index >= (int)model_object->instances.size())
    {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",instance_index " << instance_index << " out of range\n";
        return;
    }
    const ModelInstance* model_instance = model_object->instances[instance_index];

    //check the print
    if (!print)
    {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",print invalid\n";
        return;
    }

    for (const PrintObject* object : print->objects())
    {
        if (object->model_object()->id() == model_object->id())
        {
            BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << ",found a PrintObject, id is" << model_object->id().id;
            print_object = object;
            break;
        }
    }

    //check the pring object
    if (!print_object)
    {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",can not find a PrintObject\n";
        return;
    }

    //find the print instance
    for (const PrintInstance &instance : print_object->instances())
    {
        if (instance.model_instance->id() == model_instance->id())
        {
            BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << ",found a PrintInstance, id is" << model_instance->id().id;
            m_print_instance = instance;
            break;
        }
    }

    //check the pring object
    if (!m_print_instance.print_object)
    {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",can not find a PrintInstance\n";
        return;
    }

    const PrintObjectConfig& config = m_print_instance.print_object->config();
    m_angle_threshold_deg = config.support_angle;
    m_is_tree_support = config.enable_support.value && is_tree(config.support_type.value);
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",get support_angle "<< m_angle_threshold_deg<<", is_tree "<<m_is_tree_support;

    return;
}

void GLGizmoFdmSupports::invalid_support_volumes(bool invalid_step)
{
    std::unique_lock<std::mutex> lck(m_mutex);
    m_volume_valid = false;

    if ((invalid_step) && (m_edit_state == state_generating) && m_print_instance.print_object)
    {
        Print *print = m_print_instance.print_object->print();
        if (print) {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << "cancel the print";
            print->cancel();
        }
    }
    m_edit_state = state_idle;
    lck.unlock();

    return;
}

bool GLGizmoFdmSupports::need_regenerate_support_volumes()
{
    if (!m_support_volume)
        return true;

    const ModelObject* mo = m_c->selection_info()->model_object();

    if (m_object_id != m_print_instance.print_object->id().id)
    {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",object_id changed from " << m_object_id << " to " << m_print_instance.print_object->id().id << ", need to regenerate";
        return true;
    }

    int volume_id = -1;
    for (const ModelVolume* mv : mo->volumes) {
        if (! mv->is_model_part())
            continue;

        ++volume_id;
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",volume_id "<<volume_id<<", record_timestamp "<< m_volume_timestamps[volume_id]
                <<", current_timestamp "<<mv->supported_facets.timestamp();
        if (m_volume_timestamps[volume_id] != mv->supported_facets.timestamp())
        {
            return true;
        }
    }

    return false;
}

void GLGizmoFdmSupports::update_support_volumes()
{
    //PrintInstance m_print_instance = get_current_print_instance();

    if ((!m_print_instance.print_object))
    {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",invalid param, m_volume_ready="<< m_volume_ready;
        return;
    }

    if (m_volume_valid || !need_regenerate_support_volumes())
    {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",no need to regenerate support volume, return directly";

        std::unique_lock<std::mutex> lck(m_mutex);
        m_volume_ready = true;
        m_volume_valid = true;
        m_edit_state = state_ready;
        lck.unlock();
        return;
    }

    //generate_support_preview in async mode
    std::unique_lock<std::mutex> lck(m_mutex);
    m_volume_ready = false;
    //destroy previous support volume
    if (m_support_volume)
    {
        delete m_support_volume;
        m_support_volume = NULL;
    }
    lck.unlock();

    if (m_thread.joinable()) {
        //join the thread in ui thread
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << "try to join thread for 100 ms";
        auto ret = m_thread.try_join_for(boost::chrono::milliseconds(100));
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << "join thread returns "<<ret;
    }
    m_cancel = false;
    m_thread = create_thread([this]{this->run_thread();});
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",created thread to generate support volumes";
    return;
}

void GLGizmoFdmSupports::run_thread()
{
    try {
        Print *print = m_print_instance.print_object->print();

        print->restart();
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",before generate_support_preview";
        m_print_instance.print_object->generate_support_preview();
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",after generate_support_preview";

        if (m_cancel)
        {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ", cancelled";
            goto _finished;
        }

        std::unique_lock<std::mutex> lck(m_mutex);
        m_support_volume = new GLVolume(0.5f, 0.5f, 0.5f, 0.5f);
        //m_support_volume->is_support_part = true;
        m_support_volume->force_native_color = true;
        m_support_volume->set_render_color();
        lck.unlock();

        auto record_timestamp = [this]()
        {
            const ModelObject* mo = m_c->selection_info()->model_object();

            int volume_id = -1;
            for (const ModelVolume* mv : mo->volumes) {
                if (!mv->is_model_part())
                    continue;

                ++volume_id;
                m_volume_timestamps[volume_id] = mv->supported_facets.timestamp();
            }
        };

        if (m_cancel)
        {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ", cancelled";
            goto _finished;
        }

        if (!m_print_instance.print_object->support_layers().size())
        {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",no support layer found, update status to 100%\n";
            print->set_status(100, L("Support Generated"));
            goto _finished;
        }
        GLModel::Geometry init_data;
        init_data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3 };
        for (const SupportLayer *support_layer : m_print_instance.print_object->support_layers())
        {
            for (const ExtrusionEntity *extrusion_entity : support_layer->support_fills.entities)
            {
                _3DScene::extrusionentity_to_verts(extrusion_entity, float(support_layer->print_z), m_print_instance.shift, init_data);
            }
        }
        m_support_volume->model.init_from(std::move(init_data));
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ", finished extrusionentity_to_verts, update status to 100%";
        print->set_status(100, L("Support Generated"));
        
        record_timestamp();
    }
    catch (...) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ",exception catched, mostly cancelling from gui!";
        //wxTheApp->OnUnhandledException();
    }

_finished:
    std::unique_lock<std::mutex> lck(m_mutex);
    if (m_edit_state == state_generating)
        m_edit_state = state_ready;

    lck.unlock();
    m_parent.set_as_dirty();
    m_parent.post_event(SimpleEvent(wxEVT_PAINT));
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ", finished all";
    return;
}

void GLGizmoFdmSupports::generate_support_volume()
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",before finalize_geometry";

    std::unique_lock<std::mutex> lck(m_mutex);
    m_volume_ready = true;
    m_volume_valid = true;
    m_object_id = m_print_instance.print_object->id().id;
    lck.unlock();

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ",finished finalize_geometry";
}

} // namespace Slic3r::GUI


