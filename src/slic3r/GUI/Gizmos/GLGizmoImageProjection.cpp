#include "GLGizmoImageProjection.hpp"

#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <imgui/imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace Slic3r::GUI {

namespace {

void push_projection_cancel_button_style()
{
    ImGuiWrapper::push_cancel_button_style();
    const bool dark = wxGetApp().dark_mode();
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, dark ? ImVec4(0.10f, 0.42f, 0.24f, 1.0f) : ImVec4(0.72f, 0.94f, 0.80f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, dark ? ImVec4(0.07f, 0.32f, 0.18f, 1.0f) : ImVec4(0.48f, 0.85f, 0.60f, 1.0f));
}

void pop_projection_cancel_button_style()
{
    ImGui::PopStyleColor(2);
    ImGuiWrapper::pop_cancel_button_style();
}

constexpr double DegreesToRadians = PI / 180.0;

bool valid_viewport(const std::array<int, 4>& viewport) { return viewport[2] > 0 && viewport[3] > 0; }

Vec2d overlay_center(const ImageProjectionOverlay& overlay)
{
    return Vec2d(overlay.left_px + 0.5 * overlay.width_px, overlay.top_px + 0.5 * overlay.height_px);
}

const Camera& projection_camera(GLCanvas3D& canvas)
{
    if (Plater* plater = wxGetApp().plater())
        return plater->get_camera();
    return canvas.get_camera();
}

} // namespace

GLGizmoImageProjection::GLGizmoImageProjection(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id)
    : GLGizmoBase(parent, icon_filename, sprite_id)
{}

bool GLGizmoImageProjection::start_session(SessionInput input)
{
    if (m_session.has_value() || !input.raster.valid() || input.targets.empty() || !input.on_project)
        return false;

    for (const MeshSnapshot& target : input.targets) {
        if (target.mesh.vertices.empty() || target.mesh.indices.empty() || !target.mesh_to_world.matrix().allFinite())
            return false;
    }

    SessionState state;
    state.raster     = std::move(input.raster);
    state.targets    = std::move(input.targets);
    state.on_project = std::move(input.on_project);
    state.on_cancel  = std::move(input.on_cancel);
    m_session        = std::move(state);
    m_initial_editor_state = input.initial_editor_state;

    m_overlay_texture_dirty = true;
    m_processing            = false;
    m_cancel_requested      = false;
    m_processing_status.clear();
    m_notice.clear();
    m_overlay_dragging = false;
    m_dragging         = false;
    // The fit runs on the first rendered frame, where the camera and the
    // target are guaranteed to be up to date. Until then the viewport
    // placement is only a provisional preview.
    m_preview_opacity = DefaultPreviewOpacity;
    m_scale           = 1.0f;
    m_rotation_deg    = 0.0f;
    m_base_overlay.rotation_radians = 0.0;
    place_overlay_in_viewport();
    m_fit_pending = true;
    mark_dirty();
    return true;
}

void GLGizmoImageProjection::clear_session(bool notify_cancel)
{
    std::function<void()> on_cancel;
    if (notify_cancel && m_session.has_value() && !m_cancel_requested)
        on_cancel = m_session->on_cancel;

    // clear_session() is also reached from keyboard and idle callbacks. Bind
    // the owning canvas context before deleting the GL object; if the context
    // is already gone, retain it for the next context-safe cleanup path.
    if (m_overlay_texture.valid() && m_parent.make_current_for_postinit())
        m_overlay_texture.reset();

    m_session.reset();
    m_overlay_texture_dirty = true;
    m_overlay_dragging      = false;
    m_dragging              = false;
    m_processing            = false;
    m_cancel_requested      = false;
    m_processing_status.clear();
    m_notice.clear();
    m_fit_pending = false;
    m_initial_editor_state.reset();
    mark_dirty();

    if (on_cancel)
        on_cancel();
}

void GLGizmoImageProjection::set_processing(bool processing, const wxString& status)
{
    if (!m_session.has_value())
        return;

    m_processing = processing;
    if (processing) {
        m_processing_status = status.empty() ? _L("Projection in progress...") : status;
        m_notice.clear();
    } else {
        m_processing_status.clear();
        m_cancel_requested = false;
        if (!status.empty())
            m_notice = status;
    }
    mark_dirty();
}

void GLGizmoImageProjection::request_cancel()
{
    if (!m_session.has_value() || m_cancel_requested)
        return;

    m_cancel_requested = true;
    m_overlay_dragging = false;
    m_dragging         = false;
    if (m_processing)
        m_processing_status = _L("Canceling projection...");
    const std::function<void()> on_cancel = m_session->on_cancel;
    mark_dirty();
    if (on_cancel)
        on_cancel();
}

ImageProjectionOverlay GLGizmoImageProjection::current_overlay() const
{
    ImageProjectionOverlay overlay = m_base_overlay;
    if (!overlay.valid())
        return overlay;

    const double scale  = std::clamp(double(m_scale), double(MinimumScale), double(MaximumScale));
    const Vec2d  center = overlay_center(overlay);
    overlay.width_px *= scale;
    overlay.height_px *= scale;
    overlay.left_px          = center.x() - 0.5 * overlay.width_px;
    overlay.top_px           = center.y() - 0.5 * overlay.height_px;
    overlay.rotation_radians = double(m_rotation_deg) * DegreesToRadians;
    return overlay;
}

bool GLGizmoImageProjection::on_mouse(const wxMouseEvent& mouse_event)
{
    if (!m_session.has_value() || m_processing || m_cancel_requested)
        return false;

    // Any modifier aborts an in-flight image drag and hands the current event
    // to the canvas. In particular, Alt remains an unconditional navigation
    // bypass; Shift/Ctrl/Cmd must not let the old image drag resume later.
    if (mouse_event.HasAnyModifiers()) {
        m_overlay_dragging = false;
        m_dragging         = false;
        return false;
    }

    const Vec2d mouse = mouse_framebuffer_position();
    if (mouse_event.LeftDown()) {
        if (mouse_event.HasAnyModifiers() || !image_projection_overlay_contains(current_overlay(), mouse))
            return false;

        m_overlay_dragging  = true;
        m_dragging          = true;
        m_drag_start_mouse  = mouse;
        m_drag_start_center = overlay_center(m_base_overlay);
        return true;
    }

    if (!m_overlay_dragging)
        return false;

    if (mouse_event.Dragging() && mouse_event.LeftIsDown() &&
        !mouse_event.MiddleIsDown() && !mouse_event.RightIsDown()) {
        const Vec2d center     = m_drag_start_center + mouse - m_drag_start_mouse;
        m_base_overlay.left_px = center.x() - 0.5 * m_base_overlay.width_px;
        m_base_overlay.top_px  = center.y() - 0.5 * m_base_overlay.height_px;
        mark_dirty();
        return true;
    }

    if (mouse_event.LeftUp()) {
        m_overlay_dragging = false;
        m_dragging         = false;
        mark_dirty();
        return true;
    }

    // Any event outside the active unmodified left drag merely releases our
    // drag capture. It must remain available to the canvas mouse scheme.
    m_overlay_dragging = false;
    m_dragging         = false;
    mark_dirty();
    return false;
}

bool GLGizmoImageProjection::on_init() { return true; }

std::string GLGizmoImageProjection::on_get_name() const { return _u8L("Image Projection"); }

void GLGizmoImageProjection::on_set_state()
{
    if (get_state() == On) {
        if (!m_session.has_value()) {
            m_state = Off;
            return;
        }
        m_parent.enable_picking(false);
        mark_dirty();
        return;
    }

    if (m_processing && m_session.has_value()) {
        request_cancel();
        if (m_processing && m_session.has_value()) {
            // Refuse deactivation until the controller confirms worker exit.
            m_state = On;
            mark_dirty();
            return;
        }
    }

    m_parent.enable_picking(true);
    if (m_session.has_value())
        clear_session(true);
}

bool GLGizmoImageProjection::on_is_selectable() const
{
    // This editor is entered only through Texture Mapping; it has no permanent
    // toolbar button of its own.
    return false;
}

bool GLGizmoImageProjection::on_is_activable() const { return m_session.has_value() && m_session->raster.valid(); }

std::array<int, 4> GLGizmoImageProjection::viewport() const { return projection_camera(m_parent).get_viewport(); }

Vec2d GLGizmoImageProjection::mouse_framebuffer_position() const
{
    // GLCanvas3D::get_local_mouse_position() performs the platform retina
    // conversion exactly once. Map that full-canvas framebuffer coordinate
    // into the camera viewport so non-zero viewport offsets remain explicit.
    const Vec2d              local       = m_parent.get_local_mouse_position();
    const Size               canvas_size = m_parent.get_canvas_size();
    const std::array<int, 4> current     = viewport();
    if (canvas_size.get_width() <= 0 || canvas_size.get_height() <= 0 || !valid_viewport(current))
        return local;

    return Vec2d(double(current[0]) + local.x() * double(current[2]) / double(canvas_size.get_width()),
                 double(current[1]) + local.y() * double(current[3]) / double(canvas_size.get_height()));
}

void GLGizmoImageProjection::sync_viewport()
{
    const std::array<int, 4> current = viewport();
    if (!valid_viewport(current))
        return;
    if (!valid_viewport(m_last_viewport)) {
        m_last_viewport = current;
        return;
    }
    if (current == m_last_viewport)
        return;

    if (m_base_overlay.valid()) {
        const Vec2d  old_center   = overlay_center(m_base_overlay);
        const double normalized_x = (old_center.x() - double(m_last_viewport[0])) / double(m_last_viewport[2]);
        const double normalized_y = (old_center.y() - double(m_last_viewport[1])) / double(m_last_viewport[3]);
        // Use the same reference as the initial viewport fit so reversing a
        // sidebar or window resize restores the previous overlay size.
        const double resize_scale = double(std::min(current[2], current[3])) /
                                    double(std::min(m_last_viewport[2], m_last_viewport[3]));
        const Vec2d  new_center(double(current[0]) + normalized_x * double(current[2]),
                                double(current[1]) + normalized_y * double(current[3]));
        m_base_overlay.width_px *= resize_scale;
        m_base_overlay.height_px *= resize_scale;
        m_base_overlay.left_px = new_center.x() - 0.5 * m_base_overlay.width_px;
        m_base_overlay.top_px  = new_center.y() - 0.5 * m_base_overlay.height_px;
    }
    m_last_viewport = current;
}

void GLGizmoImageProjection::reset_overlay()
{
    if (!m_session.has_value())
        return;

    // Scale 1.0 means "the image covers the target exactly", so the reset
    // placement is the fitted placement. The viewport placement stays only as
    // a fallback for a target that is not visible from the current view.
    m_initial_editor_state.reset();
    m_preview_opacity = DefaultPreviewOpacity;
    m_scale           = 1.0f;
    m_rotation_deg    = 0.0f;
    m_base_overlay.rotation_radians = 0.0;

    if (fit_to_object())
        m_notice.clear();
    else
        place_overlay_in_viewport();

    mark_dirty();
}

void GLGizmoImageProjection::place_overlay_in_viewport()
{
    if (!m_session.has_value())
        return;

    const std::array<int, 4> current = viewport();
    if (!valid_viewport(current))
        return;
    const double raster_width  = double(m_session->raster.width);
    const double raster_height = double(m_session->raster.height);
    if (raster_width <= 0.0 || raster_height <= 0.0)
        return;

    const double maximum_extent     = 0.48 * double(std::min(current[2], current[3]));
    const double scale              = maximum_extent / std::max(raster_width, raster_height);
    m_base_overlay.width_px         = raster_width * scale;
    m_base_overlay.height_px        = raster_height * scale;
    m_base_overlay.left_px          = double(current[0]) + 0.5 * (double(current[2]) - m_base_overlay.width_px);
    m_base_overlay.top_px           = double(current[1]) + 0.5 * (double(current[3]) - m_base_overlay.height_px);
    m_base_overlay.rotation_radians = 0.0;
    m_last_viewport                 = current;
    m_fit_pending                   = false;
}

void GLGizmoImageProjection::apply_editor_state(const EditorState& state)
{
    m_preview_opacity = std::isfinite(state.preview_opacity) ?
        std::clamp(state.preview_opacity, 0.0f, 1.0f) : DefaultPreviewOpacity;
    m_scale = std::isfinite(state.scale) ?
        std::clamp(state.scale, MinimumScale, MaximumScale) : 1.0f;
    m_rotation_deg = std::isfinite(state.rotation_deg) ?
        std::clamp(state.rotation_deg, -180.0f, 180.0f) : 0.0f;
    m_base_overlay.rotation_radians = double(m_rotation_deg) * DegreesToRadians;
}

bool GLGizmoImageProjection::fit_to_object()
{
    if (!m_session.has_value())
        return false;

    sync_viewport();
    const std::array<int, 4> current = viewport();
    if (!valid_viewport(current))
        return false;

    std::vector<ImageProjectionMeshTransform> targets;
    targets.reserve(m_session->targets.size());
    for (const MeshSnapshot& snapshot : m_session->targets)
        targets.push_back({&snapshot.mesh, snapshot.mesh_to_world});

    const bool restore_initial_state = m_fit_pending && m_initial_editor_state.has_value();
    const Camera&  camera                              = projection_camera(m_parent);
    const Matrix4d view_projection                     = camera.get_projection_matrix().matrix() * camera.get_view_matrix().matrix();
    const double   rotation                            = double(m_rotation_deg) * DegreesToRadians;
    const std::optional<ImageProjectionOverlay> fitted = fit_image_projection_overlay(m_session->raster, targets, view_projection, current,
                                                                                      0.0, rotation);
    m_fit_pending                                      = false;
    if (!fitted.has_value()) {
        m_notice = _L("The target is not visible from the current view.");
        mark_dirty();
        return false;
    }

    // The fit result is the scale 1.0 reference: the image covers the target
    // exactly. A restored editor state keeps its own zoom, which is a
    // multiplier of this reference, so the slider always shows the real size.
    m_base_overlay = *fitted;
    if (restore_initial_state) {
        apply_editor_state(*m_initial_editor_state);
        m_initial_editor_state.reset();
    } else {
        m_scale = 1.0f;
    }
    m_notice.clear();
    mark_dirty();
    return true;
}

bool GLGizmoImageProjection::ensure_overlay_texture()
{
    if (!m_session.has_value())
        return false;
    if (m_overlay_texture.valid() && !m_overlay_texture_dirty)
        return true;

    m_overlay_texture.reset();
    std::vector<unsigned char> pixels(m_session->raster.pixels_rgba.begin(), m_session->raster.pixels_rgba.end());
    if (m_session->raster.alpha_mode == RgbaRasterAlphaMode::Opaque) {
        for (size_t alpha = 3; alpha < pixels.size(); alpha += 4)
            pixels[alpha] = 255;
    }
    if (!m_overlay_texture.load_from_raw_data(
            std::move(pixels), m_session->raster.width,
            m_session->raster.height, false, false)) {
        m_notice = _L("Unable to display the selected image.");
        return false;
    }
    m_overlay_texture_dirty = false;
    return true;
}

void GLGizmoImageProjection::render_projection_overlay()
{
    if (!m_session.has_value() || !ensure_overlay_texture())
        return;

    const ImageProjectionOverlay overlay = current_overlay();
    if (!overlay.valid())
        return;

    const std::array<Vec2d, 4> framebuffer_corners = image_projection_overlay_corners(overlay);
    const Size                 canvas_size         = m_parent.get_canvas_size();
    if (canvas_size.get_width() <= 0 || canvas_size.get_height() <= 0)
        return;

    // C3D configures ImGui DisplaySize in framebuffer pixels. Keep the explicit
    // conversion so this remains correct if that backend convention changes.
    const ImGuiIO&        io            = ImGui::GetIO();
    const double          x_scale       = double(io.DisplaySize.x) / double(canvas_size.get_width());
    const double          y_scale       = double(io.DisplaySize.y) / double(canvas_size.get_height());
    const ImVec2          screen_origin = ImGui::GetMainViewport()->Pos;
    std::array<ImVec2, 4> corners;
    for (size_t idx = 0; idx < corners.size(); ++idx) {
        corners[idx] = ImVec2(screen_origin.x + float(framebuffer_corners[idx].x() * x_scale),
                              screen_origin.y + float(framebuffer_corners[idx].y() * y_scale));
    }

    ImDrawList* draw_list = ImGui::GetBackgroundDrawList();
    // The slider already expresses the full preview opacity. Do not scale it
    // again here, otherwise the displayed value and the rendered image differ.
    const ImU32 tint      = ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, std::clamp(m_preview_opacity, 0.0f, 1.0f)));
    draw_list->AddImageQuad(reinterpret_cast<void*>(static_cast<intptr_t>(m_overlay_texture.get_id())), corners[0], corners[1], corners[2],
                            corners[3], ImVec2(0.0f, 0.0f), ImVec2(1.0f, 0.0f), ImVec2(1.0f, 1.0f), ImVec2(0.0f, 1.0f), tint);
    draw_list->AddPolyline(corners.data(), int(corners.size()), ImGui::GetColorU32(ImVec4(0.15f, 0.85f, 0.48f, 0.95f)), ImDrawFlags_Closed,
                           std::max(1.0f, m_parent.get_scale()));
}

void GLGizmoImageProjection::mark_dirty()
{
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
}

void GLGizmoImageProjection::begin_projection()
{
    if (!m_session.has_value() || m_processing || m_cancel_requested)
        return;

    const ImageProjectionOverlay overlay = current_overlay();
    if (!overlay.valid())
        return;

    m_processing                                                 = true;
    m_processing_status                                          = _L("Preparing projection...");
    const EditorState editor_state {m_preview_opacity, m_scale, m_rotation_deg};
    const std::function<void(ImageProjectionOverlay, EditorState)> on_project = m_session->on_project;
    mark_dirty();
    if (on_project)
        on_project(overlay, editor_state);
}

void GLGizmoImageProjection::on_render()
{
    if (!m_session.has_value())
        return;

    sync_viewport();
    if (m_fit_pending && !fit_to_object() && !m_fit_pending) {
        // The target is not visible from the current view, so keep the
        // viewport placement and restore the remembered editor values.
        place_overlay_in_viewport();
        if (m_initial_editor_state.has_value()) {
            apply_editor_state(*m_initial_editor_state);
            m_initial_editor_state.reset();
        }
    }

    // The Easy-mode overlay path does not invoke
    // GLGizmosManager::render_overlay(). Render this programmatically opened
    // editor here so the image and its controls remain available there too.
    if (wxGetApp().easy_mode()) {
        const Size canvas_size = m_parent.get_canvas_size();
        render_input_window(m_parent.get_input_window_render_left_pos(),
                               m_parent.get_main_toolbar_height(),
                               float(canvas_size.get_height()) -
                                   m_parent.get_easy_mode_overlay_safe_bottom_px());
    }
}

void GLGizmoImageProjection::on_render_input_window(float x, float y, float bottom_limit, bool force_update_pos)
{
    if (!m_session.has_value())
        return;

    sync_viewport();
    const float ui_scale = m_parent.get_scale();
    const float window_width = 540.0f * ui_scale;
    const float window_height = 432.0f * ui_scale;
    y = std::min(y, bottom_limit - window_height);
    GizmoImguiSetNextWIndowPos(x, y, ImGuiCond_Always, 0.0f, 0.0f, force_update_pos);

    ImGuiWrapper::push_toolbar_style(m_parent.get_scale());
    const bool is_dark = wxGetApp().dark_mode();
    const ImVec4 panel_background = is_dark ?
        ImVec4(0x2B / 255.0f, 0x2B / 255.0f, 0x2B / 255.0f, 1.0f) :
        ImVec4(0xEF / 255.0f, 0xF0 / 255.0f, 0xF6 / 255.0f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, panel_background);
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding,
        ImVec2(16.0f * ui_scale, 10.0f * ui_scale));
    const float header_height = 34.0f * ui_scale;
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(window_width, window_height),
        ImVec2(window_width, window_height));
    // The window draws its own header at the very top of the window, so let
    // that header act as the drag handle instead of the missing native title
    // bar.
    GizmoImguiBegin(
        get_name(false),
        ImGuiWrapper::TOOLBAR_WINDOW_FLAGS | ImGuiWindowFlags_NoTitleBar |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse,
        header_height);

    {
        auto* window = ImGui::GetCurrentWindow();
        ImDrawList* draw = window->DrawList;
        draw->PushClipRect(window->OuterRectClipped.Min, window->OuterRectClipped.Max);
        const ImVec2 bottom_right(window->Pos.x + window->Size.x, window->Pos.y + header_height);
        ImGui::RenderToolPopupTitle(draw, ImRect(window->Pos, bottom_right), ui_scale);
        draw->PopClipRect();
    }
    ImGui::SetCursorPos(ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild(
        "##image_projection_header", ImVec2(window_width, header_height), false,
        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PushToolPopupTitleText();
    ImGui::SetCursorPosX(16.0f * ui_scale);
    ImGui::SetCursorPosY(
        0.5f * (header_height - ImGui::GetFontSize()));
    m_imgui->text(_L("Edit image"));
    ImGui::PopToolPopupTitleText();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMin().x);
    ImGui::SetCursorPosY(header_height + ImGui::GetStyle().ItemSpacing.y);

    if (m_processing) {
        m_imgui->text(m_processing_status.empty() ? _L("Projection in progress...") : m_processing_status);
        push_projection_cancel_button_style();
        m_imgui->disabled_begin(m_cancel_requested);
        if (m_imgui->button(m_cancel_requested ? _L("Canceling...") : _L("Cancel")))
            request_cancel();
        m_imgui->disabled_end();
        pop_projection_cancel_button_style();
        GizmoImguiEnd();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGuiWrapper::pop_toolbar_style();
        if (m_session.has_value())
            render_projection_overlay();
        return;
    }

    m_imgui->disabled_begin(m_cancel_requested);

    const float numeric_input_width  = 80.0f * ui_scale;
    const float numeric_input_height = 28.0f * ui_scale;
    const auto draw_numeric_input = [numeric_input_width,
                                     numeric_input_height](
        const char* id, float& value, const char* format,
        const char* unit) {
        const float input_padding_y = std::max(
            0.0f, (numeric_input_height - ImGui::GetFontSize()) * 0.5f);
        ImGui::PushStyleVar(
            ImGuiStyleVar_FramePadding,
            ImVec2(ImGui::GetStyle().FramePadding.x, input_padding_y));
        ImGui::PushItemWidth(numeric_input_width);
        const bool changed = ImGui::InputFloat(
            id, &value, 0.0f, 0.0f, format,
            ImGuiInputTextFlags_CharsDecimal);
        ImGui::PopItemWidth();

        const ImVec2 item_min = ImGui::GetItemRectMin();
        const ImVec2 item_max = ImGui::GetItemRectMax();
        const ImVec2 unit_size = ImGui::CalcTextSize(unit);
        const ImVec2 unit_position(
            item_max.x - ImGui::GetStyle().FramePadding.x - unit_size.x,
            item_min.y + (item_max.y - item_min.y - unit_size.y) * 0.5f);
        ImGui::GetWindowDrawList()->AddText(
            unit_position, ImGui::GetColorU32(ImGuiCol_TextDisabled), unit);
        ImGui::PopStyleVar();
        return changed;
    };
    const auto draw_value_slider = [this, ui_scale](
        const wxString& label, const char* id, float& value, float minimum,
        float maximum, ImGuiSliderFlags flags) {
        // Keep the thumb and its shadow inside the fixed-height parameter row.
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                            ImVec2(ImGui::GetStyle().ItemSpacing.x, 4.0f * ui_scale));
        m_imgui->text(label);
        ImGui::PopStyleVar();

        ImGui::PushItemWidth(-1.0f);
        const ImVec4 transparent(0.0f, 0.0f, 0.0f, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, transparent);
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, transparent);
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, transparent);
        ImGui::PushStyleColor(
            ImGuiCol_SliderGrab,
            ImGui::GetStyleColorVec4(ImGuiCol_Separator));
        ImGui::PushStyleColor(
            ImGuiCol_SliderGrabActive, ImGuiWrapper::COL_CREALITY);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        const bool changed = ImGui::BBLSliderScalar(
            id, ImGuiDataType_Float, &value, &minimum, &maximum, "%.3f",
            flags | ImGuiSliderFlags_NoInput | ImGuiSliderFlags_AlwaysClamp);
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(5);
        ImGui::PopItemWidth();
        return changed;
    };

    const float description_width  = 508.0f * ui_scale;
    const float description_height = 38.0f * ui_scale;
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMin().x);
    ImGui::SetCursorPosY(header_height + ImGui::GetStyle().ItemSpacing.y);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild(
        "##image_projection_description",
        ImVec2(description_width, description_height), false,
        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse);
    m_imgui->text_wrapped(
        _L("Drag the image to position it. Rotate the camera to change projection direction."),
        description_width);
    ImGui::EndChild();
    ImGui::PopStyleVar();

    const float controls_panel_width = 508.0f * ui_scale;
    const float controls_panel_height = 275.0f * ui_scale;
    const float controls_to_action_gap = 16.0f * ui_scale;
    const float action_bar_height = 48.0f * ui_scale;
    const ImVec4 controls_panel_background = is_dark ?
        ImVec4(0x31 / 255.0f, 0x31 / 255.0f, 0x31 / 255.0f, 1.0f) :
        ImVec4(0xFF / 255.0f, 0xFF / 255.0f, 0xFF / 255.0f, 1.0f);
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMin().x);
    ImGui::SetCursorPosY(
        window_height - action_bar_height - controls_to_action_gap -
        controls_panel_height);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, controls_panel_background);
    ImGui::PushStyleVar(
        ImGuiStyleVar_ChildRounding, 8.0f * ui_scale);
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding,
        ImVec2(16.0f * ui_scale, 16.0f * ui_scale));
    ImGui::BeginChild(
        "##image_projection_controls_panel",
        ImVec2(controls_panel_width, controls_panel_height), false,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
            ImGuiWindowFlags_AlwaysUseWindowPadding);

    float opacity_percent = 100.0f * m_preview_opacity;
    const float parameter_controls_width  = 376.0f * ui_scale;
    const float parameter_controls_height = 44.0f * ui_scale;
    const float opacity_row_top         = ImGui::GetCursorPosY();
    const float opacity_row_right =
        ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild(
        "##image_projection_preview_opacity_controls",
        ImVec2(parameter_controls_width, parameter_controls_height), false,
        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse);
    bool opacity_changed = draw_value_slider(
        _L("Preview Opacity"), "##image_projection_preview_opacity_slider", opacity_percent,
        0.0f, 100.0f, ImGuiSliderFlags_None);
    ImGui::EndChild();
    ImGui::PopStyleVar();

    ImGui::SameLine();
    ImGui::SetCursorPosX(opacity_row_right - numeric_input_width);
    ImGui::SetCursorPosY(
        opacity_row_top +
        (parameter_controls_height - numeric_input_height) * 0.5f);
    opacity_changed |= draw_numeric_input(
        "##image_projection_preview_opacity_input", opacity_percent,
        "%.0f", "%");
    if (opacity_changed) {
        m_preview_opacity = std::clamp(opacity_percent * 0.01f, 0.0f, 1.0f);
        mark_dirty();
    }

    float scale = std::clamp(m_scale, MinimumScale, MaximumScale);
    const float scale_row_top = ImGui::GetCursorPosY();
    const float scale_row_right =
        ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild(
        "##image_projection_scale_controls",
        ImVec2(parameter_controls_width, parameter_controls_height), false,
        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse);
    bool scale_changed = draw_value_slider(
        _L("Scale"), "##image_projection_scale_slider", scale,
        MinimumScale, MaximumScale, ImGuiSliderFlags_Logarithmic);
    ImGui::EndChild();
    ImGui::PopStyleVar();

    ImGui::SameLine();
    ImGui::SetCursorPosX(scale_row_right - numeric_input_width);
    ImGui::SetCursorPosY(
        scale_row_top +
        (parameter_controls_height - numeric_input_height) * 0.5f);
    scale_changed |= draw_numeric_input(
        "##image_projection_scale_input", scale, "%.2f", "x");
    if (scale_changed) {
        m_scale = std::clamp(scale, MinimumScale, MaximumScale);
        mark_dirty();
    }

    float rotation = m_rotation_deg;
    const float rotation_row_top = ImGui::GetCursorPosY();
    const float rotation_row_right =
        ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild(
        "##image_projection_rotation_controls",
        ImVec2(parameter_controls_width, parameter_controls_height), false,
        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse);
    bool rotation_changed = draw_value_slider(
        _L("Rotation"), "##image_projection_rotation_slider", rotation,
        -180.0f, 180.0f, ImGuiSliderFlags_None);
    ImGui::EndChild();
    ImGui::PopStyleVar();

    ImGui::SameLine();
    ImGui::SetCursorPosX(rotation_row_right - numeric_input_width);
    ImGui::SetCursorPosY(
        rotation_row_top +
        (parameter_controls_height - numeric_input_height) * 0.5f);
    rotation_changed |= draw_numeric_input(
        "##image_projection_rotation_input", rotation, "%.0f", "\xC2\xB0");
    if (rotation_changed) {
        m_rotation_deg                  = std::clamp(rotation, -180.0f, 180.0f);
        m_base_overlay.rotation_radians = double(m_rotation_deg) * DegreesToRadians;
        mark_dirty();
    }

    const float utility_button_width  = 166.0f * ui_scale;
    const float utility_button_height = 32.0f * ui_scale;
    const float utility_button_gap    = 16.0f * ui_scale;
    const float utility_buttons_width =
        2.0f * utility_button_width + utility_button_gap;
    ImGui::SetCursorPosX(
        0.5f * (controls_panel_width - utility_buttons_width));
    ImGui::SetCursorPosY(
        controls_panel_height - 16.0f * ui_scale - utility_button_height);

    const ImVec4 utility_button_border(
        0x6C / 255.0f, 0x6E / 255.0f, 0x71 / 255.0f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Button, controls_panel_background);
    ImGui::PushStyleColor(ImGuiCol_Border, utility_button_border);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f * ui_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f * ui_scale);
    if (m_imgui->button(
            _L("Fit to Model"), utility_button_width, utility_button_height))
        fit_to_object();
    ImGui::SameLine(0.0f, utility_button_gap);
    if (m_imgui->button(
            _L("Reset"), utility_button_width, utility_button_height)) {
        reset_overlay();
        m_notice.clear();
    }
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();

    if (!m_notice.empty())
        m_imgui->warning_text(m_notice);

    const float action_bar_border = ImGui::GetStyle().WindowBorderSize;
    const float action_bar_left   = action_bar_border;
    const float action_bar_width = std::max(
        0.0f, ImGui::GetWindowWidth() - 2.0f * action_bar_border);
    const float action_button_width  = 104.0f * ui_scale;
    const float action_button_height = 32.0f * ui_scale;
    const float action_button_gap    = 10.0f * ui_scale;
    const float action_buttons_width =
        2.0f * action_button_width + action_button_gap;
    const float action_bar_top =
        ImGui::GetWindowHeight() - action_bar_border - action_bar_height;
    const ImVec2 action_window_pos = ImGui::GetWindowPos();
    const ImVec2 action_window_size = ImGui::GetWindowSize();
    ImDrawList* action_draw_list = ImGui::GetWindowDrawList();
    action_draw_list->PushClipRect(
        action_window_pos,
        ImVec2(action_window_pos.x + action_window_size.x,
               action_window_pos.y + action_window_size.y),
        false);
    action_draw_list->AddRectFilled(
        ImVec2(action_window_pos.x + action_bar_left,
               action_window_pos.y + action_bar_top),
        ImVec2(action_window_pos.x + action_bar_left + action_bar_width,
               action_window_pos.y + action_bar_top + action_bar_height),
        ImGui::GetColorU32(controls_panel_background));
    action_draw_list->PopClipRect();
    ImGui::SetCursorPosX(action_bar_left);
    ImGui::SetCursorPosY(action_bar_top);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild(
        "##image_projection_action_bar",
        ImVec2(action_bar_width, action_bar_height), false,
        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::SetCursorPosX(0.5f * (action_bar_width - action_buttons_width));
    ImGui::SetCursorPosY(0.5f * (action_bar_height - action_button_height));
    push_projection_cancel_button_style();
    if (m_imgui->button(
            _L("Cancel"), action_button_width, action_button_height))
        request_cancel();
    pop_projection_cancel_button_style();
    ImGui::SameLine(0.0f, action_button_gap);
    m_imgui->push_confirm_button_style();
    if (m_imgui->button(
            _L("Apply to Model"), action_button_width, action_button_height))
        begin_projection();
    m_imgui->pop_confirm_button_style();
    ImGui::EndChild();
    ImGui::PopStyleVar();

    m_imgui->disabled_end();
    GizmoImguiEnd();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGuiWrapper::pop_toolbar_style();
    // Queue the background image only after buttons have run. Idle Cancel can
    // clear the session and delete its GL texture synchronously; queuing first
    // would leave this ImGui frame referring to that deleted texture name.
    if (m_session.has_value())
        render_projection_overlay();
}

} // namespace Slic3r::GUI
