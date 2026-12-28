#include "libslic3r/libslic3r.h"
#include "GLGizmosManager.hpp"
#include "imgui/imgui.h"
#include "imgui/imgui_internal.h"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityProjectCoordinator.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/MsgDialog.hpp"
#include "slic3r/GUI/DoubleWallSurfaceWarning.hpp"

#include "slic3r/GUI/Gizmos/GLGizmoMove.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoScale.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoRotate.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoFlatten.hpp"
//#include "slic3r/GUI/Gizmos/GLGizmoSlaSupports.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoFdmSupports.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoFuzzySkin.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoBrimEars.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoCut.hpp"
//#include "slic3r/GUI/Gizmos/GLGizmoFaceDetector.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoHollow.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoSeam.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoMmuSegmentation.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoTextureMapping.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoSimplify.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoEmboss.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoSVG.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoMeasure.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoAssembly.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoMeshBoolean.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoDrill.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoSimplePaint.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoClone.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoImageProjection.hpp"

#include "libslic3r/format.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <wx/glcanvas.h>
#include <utility>

namespace Slic3r {
namespace GUI {
//BBS: GUI refactor: to support top layout
#if BBS_TOOLBAR_ON_TOP
const float GLGizmosManager::Default_Icons_Size = 40;
#else
const float GLGizmosManager::Default_Icons_Size = 64;
#endif

namespace {
struct SurfaceEffectWarningState {
    bool shown{false};
    size_t generation{0};
};

std::map<const GLGizmosManager*, SurfaceEffectWarningState>& surface_effect_warning_states()
{
    static std::map<const GLGizmosManager*, SurfaceEffectWarningState> states;
    return states;
}

void reset_surface_effect_warning_state(const GLGizmosManager* manager, wxWindow* canvas)
{
    auto [it, inserted] = surface_effect_warning_states().try_emplace(manager);
    if (inserted) {
        canvas->Bind(wxEVT_DESTROY, [manager, canvas](wxWindowDestroyEvent& event) {
            if (event.GetEventObject() == canvas)
                surface_effect_warning_states().erase(manager);
            event.Skip();
        });
    }
    it->second.shown = false;
    ++it->second.generation;
}

bool is_gizmo_shortcut_available_in_easy_mode(GLGizmosManager::EType type)
{
    switch (type) {
    case GLGizmosManager::EType::Move:
    case GLGizmosManager::EType::Rotate:
    case GLGizmosManager::EType::Scale:
    case GLGizmosManager::EType::Cut:
    case GLGizmosManager::EType::MmuSegmentation:
        return true;
    default:
        return false;
    }
}
}

GLGizmosManager::GLGizmosManager(GLCanvas3D& parent)
    : m_parent(parent)
    , m_enabled(false)
    , m_icons_texture_dirty(true)
    , m_current(Undefined)
    , m_hover(Undefined)
    , m_tooltip("")
    , m_serializing(false)
    //BBS: GUI refactor: add object manipulation in gizmo
    , m_object_manipulation(parent)
{
    m_timer_set_color.Bind(wxEVT_TIMER, &GLGizmosManager::on_set_color_timer, this);
}

GLGizmosManager::~GLGizmosManager()
{
    // Cancel callbacks before gizmos/common data begin member destruction.
    m_lifetime.reset();
}

std::vector<size_t> GLGizmosManager::get_selectable_idxs() const
{
    std::vector<size_t> out;
    out.reserve(m_gizmos.size());
    if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
        // Keep the assembly canvas toolbar aligned with BambuStudio.
        for (size_t i = 0; i < m_gizmos.size(); ++i) {
            const unsigned int sprite_id = m_gizmos[i]->get_sprite_id();
            if (sprite_id == (unsigned int)Move ||
                sprite_id == (unsigned int)Rotate ||
                sprite_id == (unsigned int)Assembly ||
                sprite_id == (unsigned int)Measure ||
                sprite_id == (unsigned int)MmuSegmentation)
                out.push_back(i);
        }
    }
    else {
        for (size_t i = 0; i < m_gizmos.size(); ++i)
            if (m_gizmos[i]->is_selectable())
                out.push_back(i);
    }
    return out;
}

//BBS: GUI refactor: GLToolbar&&Gizmo adjust
GLGizmosManager::EType GLGizmosManager::get_gizmo_from_mouse(const Vec2d &mouse_pos) const
{
    if (! m_enabled)
        return Undefined;

    float icons_size = m_layout.scaled_icons_size();
    float border     = m_layout.scaled_border();

    //BBS: GUI refactor: GLToolbar&&Gizmo adjust
    //float space_width = GLGizmosManager::Default_Icons_Size * wxGetApp().toolbar_icon_scale();;
    float top_x;
    if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
        top_x = m_parent.get_assembly_toolbar_left();
    } else {
        const float separator_width = m_parent.get_separator_toolbar_width();

        top_x = m_parent.get_main_toolbar_offset();
        top_x += m_parent.get_main_toolbar_width() + separator_width / 2 + border;
    }
    float top_y = 0;
    float stride_x = m_layout.scaled_stride_x();

    // is mouse vertically in the area?
    //if ((border <= (float)mouse_pos(0) && ((float)mouse_pos(0) <= border + icons_size))) {
    auto tt  =(float)mouse_pos(1);
    if (((top_y + border) <= (float)mouse_pos(1)) && ((float)mouse_pos(1) <= (top_y + border + icons_size))) {
        // which icon is it on?
        int from_left = (float) mouse_pos(0) - top_x < 0 ? -1 : (int) ((float) mouse_pos(0) - top_x) / stride_x;
        if (from_left < 0)
            return Undefined;
        // is it really on the icon or already past the border?
        if ((float)mouse_pos(0) <= top_x + from_left * stride_x + icons_size) {
            std::vector<size_t> selectable = get_selectable_idxs();
            if (from_left < selectable.size())
                return static_cast<EType>(selectable[from_left]);
        }
    }
    return Undefined;
}

void GLGizmosManager::switch_gizmos_icon_filename()
{
    /*m_background_texture.metadata.filename = m_is_dark ? "toolbar_background_dark.png" : "toolbar_background.png";
    m_background_texture.metadata.left = 16;
    m_background_texture.metadata.top = 16;
    m_background_texture.metadata.right = 16;
    m_background_texture.metadata.bottom = 16;
    if (!m_background_texture.metadata.filename.empty())
        m_background_texture.texture.load_from_png_file(resources_dir() + "/images/" + m_background_texture.metadata.filename, false, GLTexture::SingleThreaded, false);*/

    for (auto& gizmo : m_gizmos) {
        gizmo->on_change_color_mode(m_is_dark);
        switch (gizmo->get_sprite_id())
        {
        case(EType::Move):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_move_dark.svg" : "toolbar_move.svg");
            break;
        case(EType::Rotate):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_rotate_dark.svg" : "toolbar_rotate.svg");
            break;
        case(EType::Scale):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_scale_dark.svg" : "toolbar_scale.svg");
            break;
        case(EType::Flatten):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_flatten_dark.svg" : "toolbar_flatten.svg");
            break;
        case(EType::Cut):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_cut_dark.svg" : "toolbar_cut.svg");
            break;
        case(EType::FdmSupports):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_support_dark.svg" : "toolbar_support.svg");
            break;
        case(EType::Seam):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_seam_dark.svg" : "toolbar_seam.svg");
            break;
        case(EType::Emboss):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_text_dark.svg" : "toolbar_text.svg");
            break;
        case(EType::MmuSegmentation):
            gizmo->set_icon_filename(m_is_dark ? "mmu_segmentation_dark.svg" : "mmu_segmentation.svg");
            break;
        case(EType::TextureMapping):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_texture_mapping_dark.svg" : "toolbar_texture_mapping.svg");
            break;
        case(EType::FuzzySkin):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_fuzzy_skin_paint_dark.svg" : "toolbar_fuzzy_skin_paint.svg");
            break;
        case(EType::MeshBoolean):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_meshboolean_dark.svg" : "toolbar_meshboolean.svg");
            break;
        case(EType::Measure):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_measure_dark.svg" : "toolbar_measure.svg");
            break;
        case(EType::Assembly):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_assembly_dark.svg" : "toolbar_assembly.svg");
            break;
        case (EType::Hollowing): 
            gizmo->set_icon_filename(m_is_dark ? "toolbar_hollow_dark.svg" : "toolbar_hollow.svg");
            break;
        case (EType::Drill):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_drill_dark.svg" : "toolbar_drill.svg"); 
            break;
        case (EType::BrimEars):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_brimears_dark.svg" : "toolbar_brimears.svg");
            break;
        case (EType::SimplePaint):
            gizmo->set_icon_filename(m_is_dark ? "mmu_segmentation_dark.svg" : "mmu_segmentation.svg"); 
            break;
        case (EType::Clone):
            gizmo->set_icon_filename(m_is_dark ? "toolbar_clone_dark.svg" : "toolbar_clone.svg");
            break;
        }

    }
}

bool GLGizmosManager::init()
{
    bool result = init_icon_textures();
    if (!result) {
        BOOST_LOG_TRIVIAL(error) << "GLGizmosManager::init: init_icon_textures failed - gizmo pool stays empty";
        return result;
    }

    /*m_background_texture.metadata.filename = m_is_dark ? "toolbar_background_dark.png" : "toolbar_background.png";
    m_background_texture.metadata.left = 16;
    m_background_texture.metadata.top = 16;
    m_background_texture.metadata.right = 16;
    m_background_texture.metadata.bottom = 16;

    if (!m_background_texture.metadata.filename.empty())
    {
        if (!m_background_texture.texture.load_from_png_file(resources_dir() + "/images/" + m_background_texture.metadata.filename, false, GLTexture::SingleThreaded, false))
            return false;
    }*/

    // Order of gizmos in the vector must match order in EType!
    //BBS: GUI refactor: add obj manipulation
    m_gizmos.clear();
    unsigned int sprite_id = 0;
    BOOST_LOG_TRIVIAL(info) << "GLGizmosManager::init: populating gizmo pool, dark=" << m_is_dark;
    m_gizmos.emplace_back(new GLGizmoMove3D(m_parent, m_is_dark ? "toolbar_move_dark.svg" : "toolbar_move.svg", EType::Move, &m_object_manipulation));
    m_gizmos.emplace_back(new GLGizmoRotate3D(m_parent, m_is_dark ? "toolbar_rotate_dark.svg" : "toolbar_rotate.svg", EType::Rotate, &m_object_manipulation));
    m_gizmos.emplace_back(new GLGizmoScale3D(m_parent, m_is_dark ? "toolbar_scale_dark.svg" : "toolbar_scale.svg", EType::Scale, &m_object_manipulation));
    m_gizmos.emplace_back(new GLGizmoFlatten(m_parent, m_is_dark ? "toolbar_flatten_dark.svg" : "toolbar_flatten.svg", EType::Flatten));
    m_gizmos.emplace_back(new GLGizmoCut3D(m_parent, m_is_dark ? "toolbar_cut_dark.svg" : "toolbar_cut.svg", EType::Cut));
    m_gizmos.emplace_back(new GLGizmoMeshBoolean(m_parent, m_is_dark ? "toolbar_meshboolean_dark.svg" : "toolbar_meshboolean.svg", EType::MeshBoolean));
    m_gizmos.emplace_back(new GLGizmoFdmSupports(m_parent, m_is_dark ? "toolbar_support_dark.svg" : "toolbar_support.svg", EType::FdmSupports));
    m_gizmos.emplace_back(new GLGizmoSeam(m_parent, m_is_dark ? "toolbar_seam_dark.svg" : "toolbar_seam.svg", EType::Seam));
    m_gizmos.emplace_back(new GLGizmoFuzzySkin(m_parent, m_is_dark ? "toolbar_fuzzy_skin_paint_dark.svg" : "toolbar_fuzzy_skin_paint.svg", EType::FuzzySkin));
    m_gizmos.emplace_back(new GLGizmoMmuSegmentation(m_parent, m_is_dark ? "mmu_segmentation_dark.svg" : "mmu_segmentation.svg", EType::MmuSegmentation));
    m_gizmos.emplace_back(new GLGizmoEmboss(m_parent, m_is_dark ? "toolbar_text_dark.svg" : "toolbar_text.svg", EType::Emboss));
    m_gizmos.emplace_back(new GLGizmoSVG(m_parent));
    m_gizmos.emplace_back(new GLGizmoMeasure(m_parent, m_is_dark ? "toolbar_measure_dark.svg" : "toolbar_measure.svg", EType::Measure));
    m_gizmos.emplace_back(new GLGizmoAssembly(m_parent, m_is_dark ? "toolbar_assembly_dark.svg" : "toolbar_assembly.svg", EType::Assembly));
    m_gizmos.emplace_back(new GLGizmoSimplify(m_parent, "reduce_triangles.svg", EType::Simplify));
    m_gizmos.emplace_back(new GLGizmoBrimEars(m_parent, m_is_dark ? "toolbar_brimears_dark.svg" : "toolbar_brimears.svg", EType::BrimEars));
    
    //m_gizmos.emplace_back(new GLGizmoSlaSupports(m_parent, "sla_supports.svg", sprite_id++));
    //m_gizmos.emplace_back(new GLGizmoFaceDetector(m_parent, "face recognition.svg", sprite_id++));
    m_gizmos.emplace_back(new GLGizmoHollow(m_parent, m_is_dark ? "toolbar_hollow_dark.svg" : "toolbar_hollow.svg", EType::Hollowing));
    m_gizmos.emplace_back(new GLGizmoDrill(m_parent, m_is_dark ? "toolbar_drill_dark.svg" : "toolbar_drill.svg", EType::Drill));

    {
        auto gizmo = std::make_unique<GLGizmoSimplePaint>(m_parent, m_is_dark ? "mmu_segmentation_dark.svg" : "mmu_segmentation.svg", EType::SimplePaint);
        gizmo->set_add_filament_handler([this]() {
            m_parent.open_filament_toolbar_popup();
        });
        m_gizmos.emplace_back(std::move(gizmo));
    }

    m_gizmos.emplace_back(new GLGizmoClone(m_parent, m_is_dark ? "toolbar_clone_dark.svg" : "toolbar_clone.svg", EType::Clone, &m_object_manipulation));
    m_gizmos.emplace_back(new GLGizmoImageProjection(m_parent,
                                                     m_is_dark ? "mmu_segmentation_dark.svg" : "mmu_segmentation.svg",
                                                     EType::ImageProjection));
    m_gizmos.emplace_back(new GLGizmoTextureMapping(m_parent,
                                                    m_is_dark ? "toolbar_texture_mapping_dark.svg" : "toolbar_texture_mapping.svg",
                                                    EType::TextureMapping));

    m_common_gizmos_data.reset(new CommonGizmosDataPool(&m_parent));
    if(!m_assemble_view_data)
        m_assemble_view_data.reset(new AssembleViewDataPool(&m_parent));

    for (auto& gizmo : m_gizmos) {
        if (! gizmo->init()) {
            // Log the failing gizmo so a persistent init failure (which leaves
            // the pool cleared and every gizmo-opening path crashing) can be
            // diagnosed from the log instead of crashing the whole app.
            BOOST_LOG_TRIVIAL(error) << "GLGizmosManager::init: gizmo init failed, sprite_id="
                << gizmo->get_sprite_id() << " - clearing the gizmo pool";
            m_gizmos.clear();
            return false;
        }
        gizmo->set_common_data_pool(m_common_gizmos_data.get());
        gizmo->on_change_color_mode(m_is_dark);
    }

    m_current = Undefined;
    m_hover = Undefined;
    m_highlight = std::pair<EType, bool>(Undefined, false);

    return true;
}

void GLGizmosManager::render_shortcut_help(const ShortcutHelpRows& rows) const
{
    const float scale = m_parent.get_scale();
    const int icon_height = std::max(1, int(std::lround(24.0f * scale)));
    if (m_shortcut_icon_height != icon_height)
    {
        const std::string path = resources_dir() + "/images/";
        m_shortcut_icon.load_from_svg_file(path + "toolbar_tooltip_6.svg", false, false, false, icon_height, icon_height);
        m_shortcut_hover_icon.load_from_svg_file(path + "toolbar_tooltip_hover_6.svg", false, false, false, icon_height, icon_height);
        m_shortcut_icon_height = icon_height;
    }

    ImTextureID normal = get_icon_texture_id(GLGizmosManager::IC_TOOLBAR_TOOLTIP);
    ImTextureID hover = get_icon_texture_id(GLGizmosManager::IC_TOOLBAR_TOOLTIP_HOVER);
    ImVec2 icon_size{float(icon_height), float(icon_height)};
    if (m_shortcut_icon.valid() && m_shortcut_hover_icon.valid())
    {
        normal = reinterpret_cast<ImTextureID>(intptr_t(m_shortcut_icon.get_id()));
        hover = reinterpret_cast<ImTextureID>(intptr_t(m_shortcut_hover_icon.get_id()));
        icon_size = ImVec2(float(m_shortcut_icon.get_width()), float(m_shortcut_icon.get_height()));
    }

    const ImVec2 icon_pos = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(std::round(icon_pos.x), std::round(icon_pos.y)));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::ImageButton3(normal, hover, icon_size, ImVec2(0, 0), ImVec2(1, 1), 0);
    ImGui::PopStyleVar();
    if (!ImGui::IsItemHovered())
        return;

    if (rows.empty())
        return;
    auto* imgui = wxGetApp().imgui();
    const ImGuiStyle& style = ImGui::GetStyle();
    float caption_width = 0.0f;
    float value_width = 0.0f;
    for (const auto& [caption, value] : rows)
    {
        caption_width = std::max(caption_width, imgui->calc_text_size(caption.EndsWith(":") ? caption : caption + ":").x);
        value_width = std::max(value_width, imgui->calc_text_size(value).x);
    }

    const float column_x = style.WindowPadding.x + caption_width + 12.0f * scale;
    const ImVec2 tooltip_size(column_x + value_width + style.WindowPadding.x,
                              float(rows.size()) * ImGui::GetTextLineHeightWithSpacing() - style.ItemSpacing.y + 2.0f * style.WindowPadding.y);
    ImGuiWindow* parent = ImGui::GetCurrentWindow();
    ImRect avoid = parent->Rect();
    avoid.Expand(6.0f * scale);
    const ImVec2 anchor(ImGui::GetItemRectMin().x, avoid.Max.y);
    ImGuiDir preferred_side = ImGuiDir_Down;
    ImGui::SetNextWindowPos(ImGui::FindBestWindowPosForPopupEx(anchor, tooltip_size, &preferred_side,
        ImGui::GetWindowAllowedExtentRect(parent), avoid, ImGuiPopupPositionPolicy_Default));

    ImGui::BeginTooltip();
    for (const auto& [caption, value] : rows)
    {
        imgui->text_colored(ImGuiWrapper::COL_ACTIVE, caption.EndsWith(":") ? caption : caption + ":");
        ImGui::SameLine(column_x);
        imgui->text_colored(ImGuiWrapper::COL_WINDOW_BG, value);
    }
    ImGui::EndTooltip();
}

bool GLGizmosManager::render_tool_reset_button(const char* id) const
{
    const float scale = m_parent.get_scale();
    const int height = std::max(1, int(std::lround(16.0f * scale)));
    if (height != m_process_reset_icon_height)
    {
        m_process_reset_icon.load_from_svg_file(resources_dir() + "/images/process_reset.svg", false, false, false, height, height);
        m_process_reset_icon_height = height;
    }

    ImGui::PushID(id);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4());
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, 1, 1, 0.06f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0, 0, 0, 0.06f));
    const auto texture = m_process_reset_icon.valid() ?
        reinterpret_cast<ImTextureID>(intptr_t(m_process_reset_icon.get_id())) : get_icon_texture_id(IC_TOOLBAR_RESET);
    const ImVec2 size = m_process_reset_icon.valid() ? ImVec2(float(m_process_reset_icon.get_width()), float(m_process_reset_icon.get_height())) :
        ImVec2(float(height), float(height));
    const bool pressed = ImGui::ImageButton(texture, size);
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar();
    ImGui::PopID();
    return pressed;
}

bool GLGizmosManager::init_icon_textures()
{
    ImTextureID texture_id;

    icon_list.clear();
    if (IMTexture::load_from_svg_file(Slic3r::resources_dir() + "/images/toolbar_reset.svg", 16, 16, texture_id))
        icon_list.insert(std::make_pair((int)IC_TOOLBAR_RESET, texture_id));
    else
        return false;

    if (IMTexture::load_from_svg_file(Slic3r::resources_dir() + "/images/toolbar_reset_hover.svg", 16, 16, texture_id))
        icon_list.insert(std::make_pair((int)IC_TOOLBAR_RESET_HOVER, texture_id));
    else
        return false;

    if (IMTexture::load_from_svg_file(Slic3r::resources_dir() + "/images/toolbar_tooltip_6.svg", 25, 25, texture_id)) // ORCA: Use same resolution with gizmos to prevent blur on icon
        icon_list.insert(std::make_pair((int)IC_TOOLBAR_TOOLTIP, texture_id));
    else
        return false;

    if (IMTexture::load_from_svg_file(Slic3r::resources_dir() + "/images/toolbar_tooltip_hover_6.svg", 25, 25, texture_id)) // ORCA: Use same resolution with gizmos to prevent blur on icon
        icon_list.insert(std::make_pair((int)IC_TOOLBAR_TOOLTIP_HOVER, texture_id));
    else
        return false;

    const std::pair<MENU_ICON_NAME, const char*> view_icons[] = {
        {IC_VIEW_BOTTOM,      "view_bottom.svg"},
        {IC_VIEW_TOP,         "view_top.svg"},
        {IC_VIEW_FRONT,       "view_front.svg"},
        {IC_VIEW_REAR,        "view_rear.svg"},
        {IC_VIEW_LEFT,        "view_left.svg"},
        {IC_VIEW_OK,          "view_ok.svg"},
        {IC_VIEW_RIGHT,       "view_right.svg"},
        {IC_VIEW_ISO,         "view_iso.svg"},
        {IC_VIEW_BOTTOM_DARK, "view_bottom_dark.svg"},
        {IC_VIEW_TOP_DARK,    "view_top_dark.svg"},
        {IC_VIEW_FRONT_DARK,  "view_front_dark.svg"},
        {IC_VIEW_REAR_DARK,   "view_rear_dark.svg"},
        {IC_VIEW_LEFT_DARK,   "view_left_dark.svg"},
        {IC_VIEW_RIGHT_DARK,  "view_right_dark.svg"},
        {IC_VIEW_ISO_DARK,    "view_iso_dark.svg"}
    };
    for (const auto& view_icon : view_icons) {
        if (IMTexture::load_from_svg_file(Slic3r::resources_dir() + "/images/" + view_icon.second, 64, 64, texture_id))
            icon_list.insert(std::make_pair((int)view_icon.first, texture_id));
        else {
            BOOST_LOG_TRIVIAL(error) << "init_icon_textures: failed to load " << view_icon.second;
            return false;
        }
    }

    return true;
}

float GLGizmosManager::get_layout_scale()
{
    return m_layout.scale;
}

bool GLGizmosManager::init_arrow(const std::string& filename)
{
    if (m_arrow_texture.get_id() != 0)
        return true;

    const std::string path = resources_dir() + "/images/";
    return (!filename.empty()) ? m_arrow_texture.load_from_svg_file(path + filename, false, false, false, 1000) : false;
}

void GLGizmosManager::set_overlay_icon_size(float size)
{
    if (m_layout.icons_size != size)
    {
        m_layout.icons_size = size;
        m_icons_texture_dirty = true;
        m_assembly_toolbar_icons_dirty = true;
    }
}

void GLGizmosManager::set_overlay_scale(float scale)
{
    if (m_layout.scale != scale)
    {
        m_layout.scale = scale;
        m_icons_texture_dirty = true;
        m_assembly_toolbar_icons_dirty = true;
    }
}

void GLGizmosManager::refresh_on_off_state()
{
    if (m_serializing || m_current == Undefined || m_gizmos.empty())
        return;

    // FS: Why update data after Undefined gizmo activation?
    if (!m_gizmos[m_current]->is_activable() && activate_gizmo(Undefined))
        update_data(); 
}

bool GLGizmosManager::release_current_gizmo_after_failed_deactivation(EType expected)
{
    if (m_serializing || expected == Undefined || m_current != expected ||
        m_gizmos.empty() || static_cast<size_t>(m_current) >= m_gizmos.size())
        return false;
    GLGizmoBase& gizmo = *m_gizmos[m_current];
    if (gizmo.get_state() != GLGizmoBase::Off)
        return false;
    gizmo.unregister_raycasters_for_picking();
    m_current = Undefined;
    m_hover = Undefined;
    m_tooltip.clear();
    if (m_common_gizmos_data)
        m_common_gizmos_data->update(CommonGizmosDataID(0));
    m_pending_update = true;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_scene_visibility result=failed_publication_gizmo_released"
            << " previous_type=" << static_cast<int>(expected)
            << " logical_exit_retained=0 page_authority_retained=1";
    });
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
    return true;
}


bool GLGizmosManager::defer_current_action(std::function<void()> continuation, std::function<void()> on_cancel)
{
    if (!continuation || !m_enabled || m_serializing)
        return false;
    auto* gizmo = get_current();
    if (gizmo == nullptr || !gizmo->is_activable())
        return false;
    const EType expected = m_current;
    // The painter cancels its callback on destruction, history/selection change
    // or conversion failure. Never resume another gizmo's request.
    return gizmo->defer_deactivation(
        [this, lifetime = std::weak_ptr<uint8_t>(m_lifetime), expected, continuation = std::move(continuation)] {
            if (!lifetime.expired() && !m_serializing && m_current == expected)
                continuation();
        },
        [this, lifetime = std::weak_ptr<uint8_t>(m_lifetime), expected, on_cancel = std::move(on_cancel)] {
            if (!lifetime.expired() && !m_serializing && m_current == expected) {
                release_current_gizmo_after_failed_deactivation(expected);
                if (on_cancel) on_cancel();
            }
        });
}

void GLGizmosManager::reset_all_states(bool allow_deferred_deactivation)
{
    if (! m_enabled || m_serializing)
        return;

    const EType current = get_current_type();
    if (current != Undefined) {
        // A pending UI close retains the current gizmo until its callback runs.
        // Do not turn that accepted asynchronous request into a forced reset.
        open_gizmo(current, allow_deferred_deactivation);
        if (allow_deferred_deactivation && m_current != Undefined)
            return;
    }

    activate_gizmo(Undefined, allow_deferred_deactivation);
    // Orca: do not clear hover state, as Emboss gizmo can be used without selection
    //m_hover = Undefined;
}

bool GLGizmosManager::open_gizmo(EType type, bool allow_deferred_deactivation)
{
    int idx = static_cast<int>(type);

    // A failed init() clears the pool while the manager stays alive; indexing
    // it here would crash (AV at m_gizmos[idx]) on every gizmo-opening click.
    if (idx < 0 || idx >= static_cast<int>(m_gizmos.size())) {
        BOOST_LOG_TRIVIAL(error) << "GLGizmosManager::open_gizmo: gizmo pool unavailable, ignoring open request";
        return false;
    }

    if (m_current == type)
        type = Undefined;

    if (m_gizmos[idx]->is_activable() && activate_gizmo(type, allow_deferred_deactivation)) {
        update_data();
        m_pending_update = true;
#if 1
        if (type == Move) {
            m_object_manipulation.reset_move_analytics_state();
        } else if (type == Rotate) {
            m_object_manipulation.reset_rotate_analytics_state();
        }
#endif
#ifdef __WXOSX__
        m_parent.post_event(SimpleEvent(wxEVT_PAINT));
#endif
        return true;
    }
    return false;
}


bool GLGizmosManager::check_gizmos_closed_except(EType type) const
{
    if (get_current_type() != type && get_current_type() != Undefined) {
        wxGetApp().plater()->get_notification_manager()->push_notification(
                    NotificationType::CustomSupportsAndSeamRemovedAfterRepair,
                    NotificationManager::NotificationLevel::PrintInfoNotificationLevel,
                    _u8L("Error: Please close all toolbar menus first"));
        return false;
    }
    return true;
}

void GLGizmosManager::set_hover_id(int id)
{
    if (!m_enabled || m_current == Undefined)
        return;

    m_gizmos[m_current]->set_hover_id(id);
}

void GLGizmosManager::update_assemble_view_data()
{
    if (m_assemble_view_data) {
        if (!wxGetApp().plater()->get_assmeble_canvas3D()->get_wxglcanvas()->IsShown())
            m_assemble_view_data->update(AssembleViewDataID(0));
        else
            m_assemble_view_data->update(AssembleViewDataID((int)AssembleViewDataID::ModelObjectsInfo | (int)AssembleViewDataID::ModelObjectsClipper));
    }
}

void GLGizmosManager::update_data()
{
    if (!m_enabled) return;

    if (m_pending_update) {
        m_pending_update = false;
        // return; // 如果还是经常崩溃，这里增加一个return，等待下次update再更新数据。
    }

    auto* current = get_current();
    const bool active = current && current->get_state() == GLGizmoBase::On;
    // An Off painter may retain its logical identity until legacy publication
    // completes. Its scene-hiding and clipping data must stay released.
    if (m_common_gizmos_data)
        m_common_gizmos_data->update(active ? current->get_requirements() : CommonGizmosDataID(0));
    if (active) current->data_changed(m_serializing);

    //BBS: GUI refactor: add object manipulation in gizmo
    m_object_manipulation.update_ui_from_settings();
    m_object_manipulation.UpdateAndShow(true);
    warn_double_wall_surface_effect();
}

void GLGizmosManager::warn_double_wall_surface_effect()
{
    if (m_current != Emboss && m_current != Svg && m_current != FuzzySkin)
        return;

    auto state = surface_effect_warning_states().find(this);
    const auto* bundle = wxGetApp().preset_bundle;
    if (state == surface_effect_warning_states().end() || state->second.shown || bundle == nullptr ||
        !has_listed_double_wall_filament(bundle->mixed_filaments))
        return;

    // Warn once per tool activation, including when the listed material has
    // not been assigned to a model. Undo restoration must remain silent.
    state->second.shown = true;
    if (m_serializing)
        return;

    const EType type = m_current;
    const size_t generation = state->second.generation;
    m_parent.get_wxglcanvas()->CallAfter([this, type, generation]() {
        auto state = surface_effect_warning_states().find(this);
        if (state == surface_effect_warning_states().end() || generation != state->second.generation ||
            m_serializing || m_current != type)
            return;
        const auto* bundle = wxGetApp().preset_bundle;
        if (bundle == nullptr || !has_listed_double_wall_filament(bundle->mixed_filaments)) {
            state->second.shown = false;
            return;
        }
        MessageDialog dialog(wxGetApp().plater(),
            _L("Embossing or applying fuzzy skin to a double-wall mixed-color region may change wall thickness and the color blending effect. The printed color and surface appearance may be unpredictable. Please check the sliced preview and make a test print."),
            _L("Warning"), wxOK | wxICON_WARNING);
        dialog.ShowModal();
    });
}

bool GLGizmosManager::is_running() const
{
    if (!m_enabled)
        return false;

    //GLGizmoBase* curr = get_current();
    //return (curr != nullptr) ? (curr->get_state() == GLGizmoBase::On) : false;
    return m_current != Undefined;
}

bool GLGizmosManager::handle_shortcut(int key)
{
    if (!m_enabled || m_gizmos.empty())
        return false;

    const bool is_easy_mode = wxGetApp().easy_mode();
    auto matches_shortcut_key = [pressed_key = key](int gizmo_key) { return (gizmo_key == pressed_key - 64) || (gizmo_key == pressed_key - 96); };

    // Emboss/Text is intentionally available without selection in advanced mode only.
    if (GLGizmoBase* emboss_gizmo = m_gizmos[Emboss].get();
        !is_easy_mode && matches_shortcut_key(emboss_gizmo->get_shortcut_key())) {
        dynamic_cast<GLGizmoEmboss *>(emboss_gizmo)->on_shortcut_key();
        return true;
    }

    if (m_parent.get_selection().is_empty())
        return false;

    auto can_activate_gizmo_by_shortcut = [matches_shortcut_key, is_easy_mode](const std::unique_ptr<GLGizmoBase> &gizmo, EType type) {
        return (!is_easy_mode || is_gizmo_shortcut_available_in_easy_mode(type)) &&
               gizmo->is_activable() && matches_shortcut_key(gizmo->get_shortcut_key());
    };

    for (size_t i = 0; i < m_gizmos.size(); ++i) {
        EType gizmo_type = EType(i);
        if (can_activate_gizmo_by_shortcut(m_gizmos[i], gizmo_type))
            return open_gizmo(gizmo_type);
    }

    return false;
}

bool GLGizmosManager::is_dragging() const
{
    if (! m_enabled || m_current == Undefined)
        return false;

    return m_gizmos[m_current]->is_dragging();
}

// Returns true if the gizmo used the event to do something, false otherwise.
bool GLGizmosManager::gizmo_event(SLAGizmoEventType action, const Vec2d& mouse_position, bool shift_down, bool alt_down, bool control_down)
{
    if (!m_enabled || m_gizmos.empty() || m_current == Undefined ||
        m_gizmos[m_current]->get_state() != GLGizmoBase::On)
        return false;

    /*if (m_current == SlaSupports)
        return dynamic_cast<GLGizmoSlaSupports*>(m_gizmos[SlaSupports].get())->gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    else if (m_current == Hollow)
        return dynamic_cast<GLGizmoHollow*>(m_gizmos[Hollow].get())->gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    else*/ if (m_current == FdmSupports)
        return dynamic_cast<GLGizmoFdmSupports*>(m_gizmos[FdmSupports].get())->gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    else if (m_current == Seam)
        return dynamic_cast<GLGizmoSeam*>(m_gizmos[Seam].get())->gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    else if (m_current == MmuSegmentation)
        return dynamic_cast<GLGizmoMmuSegmentation*>(m_gizmos[MmuSegmentation].get())->gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    else if (m_current == Measure)
        return dynamic_cast<GLGizmoMeasure*>(m_gizmos[Measure].get())->gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    else if (m_current == Assembly)
        return dynamic_cast<GLGizmoMeasure*>(m_gizmos[Assembly].get())->gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    else if (m_current == Cut)
        return dynamic_cast<GLGizmoCut3D*>(m_gizmos[Cut].get())->gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    else if (m_current == FuzzySkin)
        return dynamic_cast<GLGizmoFuzzySkin*>(m_gizmos[FuzzySkin].get())->gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    else if (m_current == MeshBoolean)
        return dynamic_cast<GLGizmoMeshBoolean*>(m_gizmos[MeshBoolean].get())->gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    else if (m_current == BrimEars)
        return dynamic_cast<GLGizmoBrimEars*>(m_gizmos[BrimEars].get())->gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    else
        return false;
}

bool GLGizmosManager::is_paint_gizmo()
{
    return m_current == EType::FdmSupports || 
           m_current == EType::MmuSegmentation ||
           m_current == EType::FuzzySkin ||
           m_current == EType::Seam;
}

ClippingPlane GLGizmosManager::get_clipping_plane() const
{
    if (! m_common_gizmos_data
     || ! m_common_gizmos_data->object_clipper()
     || m_common_gizmos_data->object_clipper()->get_position() == 0.)
        return ClippingPlane::ClipsNothing();
    else {
        const ClippingPlane& clp = *m_common_gizmos_data->object_clipper()->get_clipping_plane();
        return ClippingPlane(-clp.get_normal(), clp.get_data()[3]);
    }
}


int GLGizmosManager::get_state_index(GLGizmosManager::EType type) const
{
    if (type == Undefined)
        return -1;

    int idx = type;
    
    GLGizmoBase* gizmo = m_gizmos[idx].get();

    int state = (m_highlight.first == idx ? (m_highlight.second ? 4 : 5) :
                    (m_current == idx) ? 1 :
                                ((m_hover == idx) ? 3 : (gizmo->is_activable() ? 0 : 2)));

    return state;
}

ClippingPlane GLGizmosManager::get_assemble_view_clipping_plane() const
{
    if (!m_assemble_view_data
        || !m_assemble_view_data->model_objects_clipper()
        || m_assemble_view_data->model_objects_clipper()->get_position() == 0.)
        return ClippingPlane::ClipsNothing();
    else {
        const ClippingPlane& clp = *m_assemble_view_data->model_objects_clipper()->get_clipping_plane();
        return ClippingPlane(-clp.get_normal(), clp.get_data()[3]);
    }
}

bool GLGizmosManager::wants_reslice_supports_on_undo() const
{
    return false;
    // return (m_current == SlaSupports
    //     && dynamic_cast<const GLGizmoSlaSupports*>(m_gizmos.at(SlaSupports).get())->has_backend_supports());
}

void GLGizmosManager::on_change_color_mode(bool is_dark) {
    m_is_dark = is_dark;

    // Notify all gizmos about theme change
    for (auto& gizmo : m_gizmos) {
        if (gizmo) {
            gizmo->on_change_color_mode(is_dark);
        }
    }
}

void GLGizmosManager::render_current_gizmo() const
{
    if (!m_enabled || m_current == Undefined || m_gizmos[m_current]->get_state() != GLGizmoBase::On)
        return;

    m_gizmos[m_current]->render();
}

void GLGizmosManager::render_painter_gizmo()
{
    // This function shall only be called when current gizmo is
    // derived from GLGizmoPainterBase.

    if (!m_enabled || m_serializing || m_current == Undefined ||
        m_gizmos[m_current]->get_state() != GLGizmoBase::On)
        return;

    auto *gizmo = dynamic_cast<GLGizmoPainterBase*>(get_current());
    assert(gizmo); // check the precondition
    gizmo->render_painter_gizmo();
}

void GLGizmosManager::render_painter_assemble_view() const
{
    if (m_assemble_view_data && m_assemble_view_data->model_objects_clipper()) {
        // Cut caps are two-sided screen-space surfaces. Their winding may differ
        // between mirrored or independently transformed assembly parts, so the
        // model renderer's culling state must not hide part of the section.
        const GLboolean cull_face_enabled = ::glIsEnabled(GL_CULL_FACE);
        glsafe(::glDisable(GL_CULL_FACE));
        m_assemble_view_data->model_objects_clipper()->render_cut();
        if (cull_face_enabled)
            glsafe(::glEnable(GL_CULL_FACE));
    }
}

void GLGizmosManager::render_overlay()
{
    if (!m_enabled)
        return;

    /*if (m_icons_texture_dirty)
        generate_icons_texture();*/

    do_render_overlay();
}

void GLGizmosManager::render_assembly_toolbar_icons(float toolbar_left, float toolbar_top,
                                                     float border, float gap, float icon_size,
                                                     bool transform_selection_enabled)
{
    if (!m_enabled || m_parent.get_canvas_type() != GLCanvas3D::CanvasAssembleView ||
        m_gizmos.size() <= static_cast<size_t>(Rotate))
        return;

    const bool move_texture_invalid = m_assembly_move_texture.get_id() == 0 ||
                                      ::glIsTexture(m_assembly_move_texture.get_id()) == GL_FALSE;
    const bool rotate_texture_invalid = m_assembly_rotate_texture.get_id() == 0 ||
                                        ::glIsTexture(m_assembly_rotate_texture.get_id()) == GL_FALSE;
    if (m_assembly_toolbar_icons_dirty || move_texture_invalid || rotate_texture_invalid) {
        const std::string path = resources_dir() + "/images/";
        const unsigned int texture_size = std::max(1u, static_cast<unsigned int>(std::round(icon_size)));
        // Keep complete Normal, Selected and Disabled tiles. The selected tile
        // uses the pressed background and forces every icon stroke to white,
        // matching the Prepare-page Move/Rotate appearance.
        const std::vector<std::pair<int, bool>> states = {
            { 1, false }, // Normal
            { 0, true  }, // Selected
            { 2, false }  // Disabled
        };
        const std::vector<std::string> borders = {
            path + (m_is_dark ? "toolbar_border_disable_dark.svg" : "toolbar_border_disable.svg"),
            path + "toolbar_border_hover.svg",
            path + "toolbar_border_press.svg",
            path + (m_is_dark ? "toolbar_border_normal_dark.svg" : "toolbar_border_normal.svg")
        };
        const bool move_loaded = m_assembly_move_texture.load_from_svg_files_as_sprites_array(
            { path + m_gizmos[static_cast<size_t>(Move)]->get_icon_filename() }, borders, states, texture_size, false);
        const bool rotate_loaded = m_assembly_rotate_texture.load_from_svg_files_as_sprites_array(
            { path + m_gizmos[static_cast<size_t>(Rotate)]->get_icon_filename() }, borders, states, texture_size, false);
        m_assembly_toolbar_icons_dirty = false;

        if (!move_loaded || !rotate_loaded)
            return;
    }

    const Size cnv_size = m_parent.get_canvas_size();
    const float cnv_w = static_cast<float>(cnv_size.get_width());
    const float cnv_h = static_cast<float>(cnv_size.get_height());
    if (cnv_w <= 0.0f || cnv_h <= 0.0f)
        return;

    // This function is called after ImGui::render(), immediately before buffer
    // swap, so no deferred ImGui window can cover these two glyphs.
    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDisable(GL_SCISSOR_TEST));

    const float inv_cnv_w = 1.0f / cnv_w;
    const float inv_cnv_h = 1.0f / cnv_h;
    float left = 2.0f * (toolbar_left + border) * inv_cnv_w;
    const float top = 2.0f * (toolbar_top - border) * inv_cnv_h;
    const float icon_w = 2.0f * icon_size * inv_cnv_w;
    const float icon_h = 2.0f * icon_size * inv_cnv_h;
    const float stride = 2.0f * (icon_size + gap) * inv_cnv_w;

    const auto render_icon = [](const GLTexture &texture, int state_index,
                                float icon_left, float icon_right, float icon_bottom, float icon_top) {
        const float tex_w = static_cast<float>(texture.get_width());
        const float tex_h = static_cast<float>(texture.get_height());
        if (texture.get_id() == 0 || tex_w <= 1.0f || tex_h <= 1.0f)
            return;

        const float u_offset = 1.0f / tex_w;
        const float v_offset = 1.0f / tex_h;
        constexpr float state_count = 3.0f;
        const float du = (tex_w - 1.0f) / (state_count * tex_w);
        const float dv = (tex_h - 1.0f) / tex_h;
        const float u_left = u_offset + static_cast<float>(state_index) * du;
        const float u_right = u_left + du - u_offset;
        const float v_top = v_offset;
        const float v_bottom = v_top + dv - v_offset;
        GLTexture::render_sub_texture(texture.get_id(), icon_left, icon_right, icon_bottom, icon_top,
                                      { { u_left, v_bottom }, { u_right, v_bottom },
                                        { u_right, v_top }, { u_left, v_top } });
    };

    const bool move_enabled = transform_selection_enabled &&
                              m_gizmos[static_cast<size_t>(Move)]->is_activable();
    const int move_state = !move_enabled ? 2 : (m_current == Move ? 1 : 0);
    render_icon(m_assembly_move_texture, move_state, left, left + icon_w, top - icon_h, top);
    left += stride;

    const bool rotate_enabled = transform_selection_enabled &&
                                m_gizmos[static_cast<size_t>(Rotate)]->is_activable();
    const int rotate_state = !rotate_enabled ? 2 : (m_current == Rotate ? 1 : 0);
    render_icon(m_assembly_rotate_texture, rotate_state, left, left + icon_w, top - icon_h, top);
}

std::string GLGizmosManager::get_tooltip() const
{
    if (!m_tooltip.empty())
        return m_tooltip;

    const GLGizmoBase* curr = get_current();
    return (curr != nullptr) ? curr->get_tooltip() : "";
}

bool GLGizmosManager::on_mouse_wheel(const wxMouseEvent &evt)
{
    bool processed = false;

    if (is_paint_gizmo() || m_current == BrimEars) {
        float rot = (float)evt.GetWheelRotation() / (float)evt.GetWheelDelta();
        if (gizmo_event((rot > 0.f ? SLAGizmoEventType::MouseWheelUp : SLAGizmoEventType::MouseWheelDown), Vec2d::Zero(), evt.ShiftDown(), evt.AltDown()
            // BBS
#ifdef __WXOSX_MAC__
            , evt.RawControlDown()
#else
            , evt.ControlDown()
#endif
            ))
            processed = true;
    }

    return processed;
}

bool GLGizmosManager::gizmos_toolbar_on_mouse(const wxMouseEvent &mouse_event) {
    assert(m_enabled);
    // keep information about events to process
    struct MouseCapture
    {
        bool left = false;
        bool middle = false;
        bool right  = false;
        bool exist_tooltip = false;
        MouseCapture() = default;
        bool any() const { return left || middle || right; }
        void reset() {
            left   = false;
            middle = false;
            right  = false;
        }
    };
    static MouseCapture mc;

    // wxCoord == int --> wx/types.h
    Vec2i32 mouse_coord(mouse_event.GetX(), mouse_event.GetY());
    Vec2d mouse_pos = mouse_coord.cast<double>();

    EType gizmo = get_gizmo_from_mouse(mouse_pos);
    bool  selected_gizmo = gizmo != Undefined;

    // fast reaction on move mouse
    if (mouse_event.Moving()) {
        assert(!mc.any());
        if (selected_gizmo) {
            mc.exist_tooltip = true;
            update_hover_state(gizmo);
            // at this moment is enebled to process mouse move under gizmo
            // tools bar e.g. Do not interupt dragging. 
            return false;
        } else if (mc.exist_tooltip) {
            // first move out of gizmo tool bar - unselect tooltip
            mc.exist_tooltip = false;
            update_hover_state(Undefined);
            return false;
        }
        return false;
    }

    if (selected_gizmo) {
        // mouse is above toolbar
        if (mouse_event.LeftDown() || mouse_event.LeftDClick()) {
            mc.left = true;
            if (gizmo == Emboss) {
                GLGizmoBase *gizmo_emboss = m_gizmos[Emboss].get();
                dynamic_cast<GLGizmoEmboss *>(gizmo_emboss)->on_shortcut_key();
            } else {
                open_gizmo(gizmo);
            }
            return true;
        }
        else if (mouse_event.RightDown()) {
            mc.right  = true;
            return true;
        }
        else if (mouse_event.MiddleDown()) {
            mc.middle = true;
            return true;
        }
    }

    if (mc.any()) {
        // Check if exist release of event started above toolbar?
        if (mouse_event.Dragging()) {
            if (!selected_gizmo && mc.exist_tooltip) {
                // dragging out of gizmo let tooltip disapear
                mc.exist_tooltip = false;
                update_hover_state(Undefined);
            }
            // draging start on toolbar so no propagation into scene
            return true;
        }
        else if (mc.left && mouse_event.LeftUp()) {
            mc.left = false;
            return true;
        }
        else if (mc.right && mouse_event.RightUp()) {
            mc.right = false;
            return true;
        }
        else if (mc.middle && mouse_event.MiddleUp()) {
            mc.middle = false;
            return true;
        }
    
        // event out of window is not porocessed
        // left down on gizmo -> keep down -> move out of window -> release left
        if (mouse_event.Leaving()) mc.reset();
    }
    return false;
}

bool GLGizmosManager::on_mouse(const wxMouseEvent &mouse_event)
{
    if (!m_enabled) return false;

#if 0
    // tool bar wants to use event?
    if (gizmos_toolbar_on_mouse(mouse_event)) return true;
#endif // 0    

    // current gizmo wants to use event?
    if (m_current != Undefined && m_gizmos[m_current]->get_state() == GLGizmoBase::On &&
        // check if gizmo override method could be slower than simple call virtual function
        // &m_gizmos[m_current]->on_mouse != &GLGizmoBase::on_mouse &&
        m_gizmos[m_current]->on_mouse(mouse_event))
        return true;

    // MeshBoolean relies on gizmo_event() (not on_mouse()) for click selection.
    if (m_current == MeshBoolean) {
        const Vec2d mouse_pos((double)mouse_event.GetX(), (double)mouse_event.GetY());
        const bool  control_down = mouse_event.CmdDown();

        if (mouse_event.LeftDown()) {
            if (gizmo_event(SLAGizmoEventType::LeftDown, mouse_pos, mouse_event.ShiftDown(), mouse_event.AltDown(), control_down))
                return true;
        }

        if (mouse_event.RightUp() && !m_parent.is_mouse_dragging()) {
            gizmo_event(SLAGizmoEventType::RightUp, mouse_pos, mouse_event.ShiftDown(), mouse_event.AltDown(), control_down);
            return true;
        }
    }
         
    return false;
}

bool GLGizmosManager::on_char(wxKeyEvent& evt)
{
    // see include/wx/defs.h enum wxKeyCode
    int keyCode = evt.GetKeyCode();
    int ctrlMask = wxMOD_CONTROL;

    bool processed = false;

    if ((evt.GetModifiers() & ctrlMask) != 0) {
        switch (keyCode)
        {
#ifdef __APPLE__
        case 'a':
        case 'A':
#else /* __APPLE__ */
        case WXK_CONTROL_A:
#endif /* __APPLE__ */
        {
            //// Sla gizmo selects all support points
            //if ((m_current == SlaSupports || m_current == Hollow) && gizmo_event(SLAGizmoEventType::SelectAll))
            //    processed = true;

            break;
        }
        }
    }
    else if (!evt.HasModifiers()) {
        switch (keyCode)
        {
        // key ESC
        case WXK_ESCAPE:
        {
            if (m_current != Undefined) {
                if ((m_current == Measure || m_current == Assembly) && gizmo_event(SLAGizmoEventType::Escape)) {
                    // do nothing
                } else
                //if ((m_current != SlaSupports) || !gizmo_event(SLAGizmoEventType::DiscardChanges))
                    reset_all_states(true);

                processed = true;
            }
            break;
        }
        case WXK_BACK:
        case WXK_DELETE:
        {
            if ((m_current == Cut || m_current == Measure || m_current == Assembly) && gizmo_event(SLAGizmoEventType::Delete))
                processed = true;

            break;
        }
        case 'A':
        case 'a':
        {
            if (is_running()) {
                processed = true;
            }
            break;
        }
        //case WXK_RETURN:
        //{
        //    if ((m_current == SlaSupports) && gizmo_event(SLAGizmoEventType::ApplyChanges))
        //        processed = true;

        //    break;
        //}

        //case 'r' :
        //case 'R' :
        //{
            //if ((m_current == SlaSupports || m_current == Hollow || m_current == FdmSupports || m_current == Seam || m_current == MmuSegmentation) && gizmo_event(SLAGizmoEventType::ResetClippingPlane))
            //    processed = true;

            //break;
        //}


        //case WXK_BACK:
        //case WXK_DELETE:
        //{
        //    if ((m_current == SlaSupports || m_current == Hollow) && gizmo_event(SLAGizmoEventType::Delete))
        //        processed = true;

        //    break;
        //}
        //case 'A':
        //case 'a':
        //{
        //    if (m_current == SlaSupports)
        //    {
        //        gizmo_event(SLAGizmoEventType::AutomaticGeneration);
        //        // set as processed no matter what's returned by gizmo_event() to avoid the calling canvas to process 'A' as arrange
        //        processed = true;
        //    }
        //    break;
        //}
        //case 'M':
        //case 'm':
        //{
        //    if ((m_current == SlaSupports) && gizmo_event(SLAGizmoEventType::ManualEditing))
        //        processed = true;

        //    break;
        //}
        //case 'F':
        //case 'f':
        //{
           /* if (m_current == Scale)
            {
                if (!is_dragging())
                    wxGetApp().plater()->scale_selection_to_fit_print_volume();

                processed = true;
            }*/

            //break;
        //}
        // BBS: Skip all keys when in gizmo. This is necessary for 3D text tool.
        default:
        {
            //if (is_running() && m_current == EType::Text) {
            //    processed = true;
            //}
            break;
        }
        }
    }

    if (!processed && !evt.HasModifiers()) {
        if (handle_shortcut(keyCode))
            processed = true;
    }

    if (processed)
        m_parent.set_as_dirty();

    return processed;
}

bool GLGizmosManager::on_key(wxKeyEvent& evt)
{
    int keyCode = evt.GetKeyCode();
    bool processed = false;

    if (evt.GetEventType() == wxEVT_KEY_UP) {
        if (/*m_current == SlaSupports || m_current == Hollow ||*/ m_current == BrimEars)
        {
            bool is_editing = true;
            bool is_rectangle_dragging = false;

            /*if (m_current == SlaSupports) {
                GLGizmoSlaSupports* gizmo = dynamic_cast<GLGizmoSlaSupports*>(get_current());
                is_editing = gizmo->is_in_editing_mode();
                is_rectangle_dragging = gizmo->is_selection_rectangle_dragging();
            } else*/ if (m_current == BrimEars) {
                GLGizmoBrimEars* gizmo = dynamic_cast<GLGizmoBrimEars*>(get_current());
                is_rectangle_dragging = gizmo->is_selection_rectangle_dragging();
            }
            /*else {
                GLGizmoHollow* gizmo = dynamic_cast<GLGizmoHollow*>(get_current());
                is_rectangle_dragging = gizmo->is_selection_rectangle_dragging();
            }*/

            if (keyCode == WXK_SHIFT)
            {
                // shift has been just released - SLA gizmo might want to close rectangular selection.
                if (gizmo_event(SLAGizmoEventType::ShiftUp) || (is_editing && is_rectangle_dragging))
                    processed = true;
            }
            else if (keyCode == WXK_ALT)
            {
                // alt has been just released - SLA gizmo might want to close rectangular selection.
                if (gizmo_event(SLAGizmoEventType::AltUp) || (is_editing && is_rectangle_dragging))
                    processed = true;
            } else if (keyCode == WXK_CONTROL) {
                gizmo_event(SLAGizmoEventType::CtrlUp);
            }
        }
        // BBS
        if (m_current == MmuSegmentation && keyCode > '0' && keyCode <= '9') {
            // capture number key
            processed = true;
        }

        if (m_current == MeshBoolean) {
            switch (keyCode) {
            case WXK_NUMPAD_LEFT:
            case WXK_LEFT:
            case WXK_NUMPAD_RIGHT:
            case WXK_RIGHT:
            case WXK_NUMPAD_UP:
            case WXK_UP:
            case WXK_NUMPAD_DOWN:
            case WXK_DOWN:
                // MeshBoolean: disable arrow-key model translation.
                processed = true;
                break;
            default:
                break;
            }
        }
        if (!processed && (m_current == Measure || m_current == Assembly)) {
            if (keyCode == WXK_CONTROL)
                gizmo_event(SLAGizmoEventType::CtrlUp, Vec2d::Zero(), evt.ShiftDown(), evt.AltDown(), evt.CmdDown());
            else if (keyCode == WXK_SHIFT)
                gizmo_event(SLAGizmoEventType::ShiftUp, Vec2d::Zero(), evt.ShiftDown(), evt.AltDown(), evt.CmdDown());
        }

//        if (processed)
//            m_parent.set_cursor(GLCanvas3D::Standard);
    }
    else if (evt.GetEventType() == wxEVT_KEY_DOWN)
    {
        /*if ((m_current == SlaSupports) && ((keyCode == WXK_SHIFT) || (keyCode == WXK_ALT))
          && dynamic_cast<GLGizmoSlaSupports*>(get_current())->is_in_editing_mode())
        {
//            m_parent.set_cursor(GLCanvas3D::Cross);
            processed = true;
        }
        else*/  if  ((m_current == BrimEars) && ((keyCode == WXK_SHIFT) || (keyCode == WXK_ALT)))
        {
            processed = true;
        }
        else if (m_current == Cut) {
            auto do_move = [this, &processed](double delta_z) {
                GLGizmoCut3D* cut = dynamic_cast<GLGizmoCut3D*>(get_current());
                cut->shift_cut(delta_z);
                processed = true;
            };

            switch (keyCode)
            {
            case WXK_NUMPAD_UP:   case WXK_UP:   { do_move(1.0); break; }
            case WXK_NUMPAD_DOWN: case WXK_DOWN: { do_move(-1.0); break; }
            case WXK_SHIFT :      case WXK_ALT: {
                processed = get_current()->is_in_editing_mode();
            }
            default: { break; }
            }
        }
        else if (m_current == MeshBoolean) {
            switch (keyCode) {
            case WXK_NUMPAD_LEFT:
            case WXK_LEFT:
            case WXK_NUMPAD_RIGHT:
            case WXK_RIGHT:
            case WXK_NUMPAD_UP:
            case WXK_UP:
            case WXK_NUMPAD_DOWN:
            case WXK_DOWN:
                // MeshBoolean: disable arrow-key model translation.
                processed = true;
                break;
            default:
                break;
            }
        }
        else if (m_current == Simplify && keyCode == WXK_ESCAPE) {
            GLGizmoSimplify *simplify = dynamic_cast<GLGizmoSimplify *>(get_current());
            if (simplify != nullptr)
                processed = simplify->on_esc_key_down();
        }
        // BBS
        else if (m_current == MmuSegmentation) {
            GLGizmoMmuSegmentation* mmu_seg = dynamic_cast<GLGizmoMmuSegmentation*>(get_current());
            if (mmu_seg != nullptr) {
                if (keyCode >= WXK_NUMPAD0 && keyCode <= WXK_NUMPAD9) {
                    keyCode = keyCode- WXK_NUMPAD0+'0';
                }
                if (keyCode >= '0' && keyCode <= '9') {
                    if (keyCode == '1' && !m_timer_set_color.IsRunning()) {
                        m_timer_set_color.StartOnce(500);
                        processed = true;
                    }
                    else if (keyCode < '7' && m_timer_set_color.IsRunning()) {
                        processed = mmu_seg->on_number_key_down(keyCode - '0'+10);
                        m_timer_set_color.Stop();
                    }
                    else {
                        processed = mmu_seg->on_number_key_down(keyCode - '0');
                    }
                }
                else if (keyCode == 'F' || keyCode == 'T' || keyCode == 'S' || keyCode == 'C' || keyCode == 'H' || keyCode == 'G') {
                    processed = mmu_seg->on_key_down_select_tool_type(keyCode);
                    if (processed) {
                        // force extra frame to automatically update window size
                        wxGetApp().imgui()->set_requires_extra_frame();
                    }
                }
            }
        }
        else if (m_current == FdmSupports) {
            GLGizmoFdmSupports* fdm_support = dynamic_cast<GLGizmoFdmSupports*>(get_current());
            if (fdm_support != nullptr && keyCode == 'F' || keyCode == 'S' || keyCode == 'C' || keyCode == 'G') {
                processed = fdm_support->on_key_down_select_tool_type(keyCode);
            }
            if (processed) {
                // force extra frame to automatically update window size
                wxGetApp().imgui()->set_requires_extra_frame();
            }
        }
        else if (m_current == Seam) {
            GLGizmoSeam* seam = dynamic_cast<GLGizmoSeam*>(get_current());
            if (seam != nullptr && keyCode == 'S' || keyCode == 'C') {
                processed = seam->on_key_down_select_tool_type(keyCode);
            }
            if (processed) {
                // force extra frame to automatically update window size
                wxGetApp().imgui()->set_requires_extra_frame();
            }
        }
        else if (m_current == Measure || m_current == Assembly) {
            if (keyCode == WXK_CONTROL)
                gizmo_event(SLAGizmoEventType::CtrlDown, Vec2d::Zero(), evt.ShiftDown(), evt.AltDown(), evt.CmdDown());
            else if (keyCode == WXK_SHIFT)
                gizmo_event(SLAGizmoEventType::ShiftDown, Vec2d::Zero(), evt.ShiftDown(), evt.AltDown(), evt.CmdDown());
        }
    }

    if (processed)
        m_parent.set_as_dirty();

    return processed;
}

void GLGizmosManager::on_set_color_timer(wxTimerEvent& evt)
{
    if (m_current == MmuSegmentation) {
        GLGizmoMmuSegmentation* mmu_seg = dynamic_cast<GLGizmoMmuSegmentation*>(get_current());
        mmu_seg->on_number_key_down(1);
        m_parent.set_as_dirty();
    }
}

void GLGizmosManager::update_after_undo_redo(const UndoRedo::Snapshot& snapshot)
{
    update_data();
    m_serializing = false;
    m_parent.set_as_dirty();
    // if (m_current == SlaSupports
    //  && snapshot.snapshot_data.flags & UndoRedo::SnapshotData::RECALCULATE_SLA_SUPPORTS)
    //     dynamic_cast<GLGizmoSlaSupports*>(m_gizmos[SlaSupports].get())->reslice_SLA_supports(true);
}

void GLGizmosManager::render_background(float left, float top, float right, float bottom, float border_w, float border_h) const
{
    const unsigned int tex_id = m_background_texture.texture.get_id();
    const float tex_width = float(m_background_texture.texture.get_width());
    const float tex_height = float(m_background_texture.texture.get_height());
    if (tex_id != 0 && tex_width > 0 && tex_height > 0) {
        //BBS: GUI refactor: remove the corners of gizmo
        const float inv_tex_width  = 1.0f / tex_width;
        const float inv_tex_height = 1.0f / tex_height;

        const float internal_left_uv   = float(m_background_texture.metadata.left) * inv_tex_width;
        const float internal_right_uv  = 1.0f - float(m_background_texture.metadata.right) * inv_tex_width;
        const float internal_top_uv    = 1.0f - float(m_background_texture.metadata.top) * inv_tex_height;
        const float internal_bottom_uv = float(m_background_texture.metadata.bottom) * inv_tex_height;

        GLTexture::render_sub_texture(tex_id, left, right, bottom, top, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });

        /*
        const float internal_left   = left + border_w;
        const float internal_right  = right - border_w;
        const float internal_top    = top - border_h;
        const float internal_bottom = bottom + border_h;

        // float left_uv = 0.0f;
        const float right_uv = 1.0f;
        const float top_uv = 1.0f;
        const float bottom_uv = 0.0f;

        const float internal_left_uv   = float(m_background_texture.metadata.left) * inv_tex_width;
        const float internal_right_uv  = 1.0f - float(m_background_texture.metadata.right) * inv_tex_width;
        const float internal_top_uv    = 1.0f - float(m_background_texture.metadata.top) * inv_tex_height;
        const float internal_bottom_uv = float(m_background_texture.metadata.bottom) * inv_tex_height;

        // top-left corner
        GLTexture::render_sub_texture(tex_id, left, internal_left, internal_top, top, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });

        // top edge
        GLTexture::render_sub_texture(tex_id, internal_left, internal_right, internal_top, top, { { internal_left_uv, internal_top_uv }, { internal_right_uv, internal_top_uv }, { internal_right_uv, top_uv }, { internal_left_uv, top_uv } });

        // top-right corner
        GLTexture::render_sub_texture(tex_id, internal_right, right, internal_top, top, { { internal_right_uv, internal_top_uv }, { right_uv, internal_top_uv }, { right_uv, top_uv }, { internal_right_uv, top_uv } });

        // center-left edge
        GLTexture::render_sub_texture(tex_id, left, internal_left, internal_bottom, internal_top, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });

        // center
        GLTexture::render_sub_texture(tex_id, internal_left, internal_right, internal_bottom, internal_top, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });

        // center-right edge
        GLTexture::render_sub_texture(tex_id, internal_right, right, internal_bottom, internal_top, { { internal_right_uv, internal_bottom_uv }, { right_uv, internal_bottom_uv }, { right_uv, internal_top_uv }, { internal_right_uv, internal_top_uv } });

        // bottom-left corner
        GLTexture::render_sub_texture(tex_id, left, internal_left, bottom, internal_bottom, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });

        // bottom edge
        GLTexture::render_sub_texture(tex_id, internal_left, internal_right, bottom, internal_bottom, { { internal_left_uv, bottom_uv }, { internal_right_uv, bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_left_uv, internal_bottom_uv } });

        // bottom-right corner
        GLTexture::render_sub_texture(tex_id, internal_right, right, bottom, internal_bottom, { { internal_right_uv, bottom_uv }, { right_uv, bottom_uv }, { right_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv } });
        */
    }
}

void GLGizmosManager::render_arrow(const GLCanvas3D& parent, EType highlighted_type) const
{
    const std::vector<size_t> selectable_idxs = get_selectable_idxs();
    if (selectable_idxs.empty())
        return;
    float cnv_w = (float)m_parent.get_canvas_size().get_width();
    float inv_zoom = (float)wxGetApp().plater()->get_camera().get_inv_zoom();
    float height = get_scaled_total_height();
    float zoomed_border = m_layout.scaled_border() * inv_zoom;
    float zoomed_top_x = (-0.5f * cnv_w) * inv_zoom;
    float zoomed_top_y = (0.5f * height) * inv_zoom;
    zoomed_top_x += zoomed_border;
    zoomed_top_y -= zoomed_border;
    float icons_size = m_layout.scaled_icons_size();
    float zoomed_icons_size = icons_size * inv_zoom;
    float zoomed_stride_y = m_layout.scaled_stride_y() * inv_zoom;
    for (size_t idx : selectable_idxs)
    {
        if (idx == highlighted_type) {
            int tex_width = m_icons_texture.get_width();
            int tex_height = m_icons_texture.get_height();
            unsigned int tex_id = m_arrow_texture.get_id();
            float inv_tex_width = (tex_width != 0.0f) ? 1.0f / tex_width : 0.0f;
            float inv_tex_height = (tex_height != 0.0f) ? 1.0f / tex_height : 0.0f;

            const float left_uv   = 0.0f;
            const float right_uv  = 1.0f;
            const float top_uv    = 1.0f;
            const float bottom_uv = 0.0f;

            float arrow_sides_ratio = (float)m_arrow_texture.get_height() / (float)m_arrow_texture.get_width();

            GLTexture::render_sub_texture(tex_id, zoomed_top_x + zoomed_icons_size * 1.2f, zoomed_top_x + zoomed_icons_size * 1.2f + zoomed_icons_size * 2.2f * arrow_sides_ratio, zoomed_top_y - zoomed_icons_size * 1.6f , zoomed_top_y + zoomed_icons_size * 0.6f, { { left_uv, bottom_uv }, { left_uv, top_uv }, { right_uv, top_uv }, { right_uv, bottom_uv } });
            break;
        }
        zoomed_top_y -= zoomed_stride_y;
    }
}

//BBS: GUI refactor: GLToolbar&&Gizmo adjust
//when rendering, {0, 0} is at the center, {-0.5, 0.5} at the left-top
void GLGizmosManager::do_render_overlay() const
{
#if 0
    const std::vector<size_t> selectable_idxs = get_selectable_idxs();
    if (selectable_idxs.empty())
        return;

    const Size cnv_size = m_parent.get_canvas_size();
    const float cnv_w = (float)cnv_size.get_width();
    const float cnv_h = (float)cnv_size.get_height();

    if (cnv_w == 0 || cnv_h == 0)
        return;

    const float inv_cnv_w = 1.0f / cnv_w;
    const float inv_cnv_h = 1.0f / cnv_h;

    const float height = 2.0f * get_scaled_total_height() * inv_cnv_h;
    const float width  = 2.0f * get_scaled_total_width() * inv_cnv_w;
    const float border_h = 2.0f * m_layout.scaled_border() * inv_cnv_h;
    const float border_w = 2.0f * m_layout.scaled_border() * inv_cnv_w;

    float top_x;
    if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
        top_x = 2.0f * m_parent.get_assembly_toolbar_left() * inv_cnv_w - 1.0f;
    }
    else {
        //BBS: GUI refactor: GLToolbar&&Gizmo adjust
        float main_toolbar_width = (float) m_parent.get_main_toolbar_width() * 2;
        float separator_width = (float)m_parent.get_separator_toolbar_width();
        //float space_width = GLGizmosManager::Default_Icons_Size * wxGetApp().toolbar_icon_scale();
        //float zoomed_top_x = 0.5f *(cnv_w + main_toolbar_width - 2 * space_width - width) * inv_zoom;

        int main_toolbar_left = -cnv_w + m_parent.get_main_toolbar_offset() * 2;
        //float zoomed_top_x = 0.5f *(main_toolbar_width + collapse_width - width - assemble_view_width) * inv_zoom;
//         top_x = main_toolbar_left + main_toolbar_width * 2 + separator_width;
//         top_x = top_x * inv_cnv_w;
        top_x = -cnv_w + main_toolbar_width + separator_width;
        top_x = top_x * inv_cnv_w;
    }
    float top_y = 1.0f;

    render_background(top_x, top_y, top_x + width, top_y - height, border_w, border_h);

    top_x += border_w;
    top_y -= border_h;

    const float icons_size_x = 2.0f * m_layout.scaled_icons_size() * inv_cnv_w;
    const float icons_size_y = 2.0f * m_layout.scaled_icons_size() * inv_cnv_h;
    //BBS: GUI refactor: GLToolbar&&Gizmo adjust
    const float stride_x = 2.0f * m_layout.scaled_stride_x() * inv_cnv_w;

    const unsigned int icons_texture_id = m_icons_texture.get_id();
    const int tex_width = m_icons_texture.get_width();
    const int tex_height = m_icons_texture.get_height();

    if (icons_texture_id == 0 || tex_width <= 1 || tex_height <= 1)
        return;

    const float du = (float)(tex_width - 1) / (6.0f * (float)tex_width); // 6 is the number of possible states if the icons
    const float dv = (float)(tex_height - 1) / (float)(m_gizmos.size() * tex_height);

    // tiles in the texture are spaced by 1 pixel
    const float u_offset = 1.0f / (float)tex_width;
    const float v_offset = 1.0f / (float)tex_height;

    bool is_render_current = false;

    for (size_t idx : selectable_idxs) {
        GLGizmoBase* gizmo = m_gizmos[idx].get();
        const unsigned int sprite_id = gizmo->get_sprite_id();
        // higlighted state needs to be decided first so its highlighting in every other state
        //const int icon_idx = (m_highlight.first == idx ? (m_highlight.second ? 4 : 5) : (m_current == idx) ? 1 : ((m_hover == idx) ? 3 : (gizmo->is_activable()? 0 : 2)));
        const int   icon_idx = get_state_index((EType)idx);

        const float u_left   = u_offset + icon_idx * du;
        const float u_right  = u_left + du - u_offset;
        const float v_top    = v_offset + sprite_id * dv;
        const float v_bottom = v_top + dv - v_offset;

        GLTexture::render_sub_texture(icons_texture_id, top_x, top_x + icons_size_x, top_y - icons_size_y, top_y, { { u_left, v_bottom }, { u_right, v_bottom }, { u_right, v_top }, { u_left, v_top } });
        if (idx == m_current
            // Orca: Show Svg dialog at the same place as emboss gizmo
            || (m_current == Svg && idx == Emboss)) {
            //BBS: GUI refactor: GLToolbar&&Gizmo adjust
            //render_input_window uses a different coordination(imgui)
            //1. no need to scale by camera zoom, set {0,0} at left-up corner for imgui
            //gizmo->render_input_window(width, 0.5f * cnv_h - zoomed_top_y * zoom, toolbar_top);
            m_gizmos[m_current]->render_input_window(0.5 * cnv_w + 0.5f * top_x * cnv_w, get_scaled_total_height(), cnv_h);

            is_render_current = true;
        }
        top_x += stride_x;
    }

    // BBS simplify gizmo is not a selected gizmo and need to render input window
    if (!is_render_current && m_current != Undefined) {
        m_gizmos[m_current]->render_input_window(0.5 * cnv_w + 0.5f * top_x * cnv_w, get_scaled_total_height(), cnv_h);
    }

 #endif // 0

    const Size  cnv_size = m_parent.get_canvas_size();
    const float cnv_w = (float) cnv_size.get_width();
    const float cnv_h = (float) cnv_size.get_height();
    
    if (m_current != Undefined && m_gizmos[m_current]->get_state() == GLGizmoBase::On) {
        auto type = m_parent.get_canvas_type();
        if (type == GLCanvas3D::ECanvasType::CanvasView3D) {
            const ImVec2 pos = m_parent.get_toolbar_popup_position();
            m_gizmos[m_current]->render_input_window(pos.x, pos.y, cnv_h);
        } else if (type == GLCanvas3D::ECanvasType::CanvasAssembleView) {
            m_gizmos[m_current]->render_input_window(m_parent.get_input_window_render_left_pos(), m_parent.get_main_toolbar_height() + 5, cnv_h);
        }
    }
}

float GLGizmosManager::get_scaled_total_height() const
{
//BBS: GUI refactor: to support top layout
#if BBS_TOOLBAR_ON_TOP
    return 2.0f * m_layout.scaled_border() + m_layout.scaled_icons_size();
#else
    return m_layout.scale * (2.0f * m_layout.border + (float)get_selectable_idxs().size() * m_layout.stride_y() - m_layout.gap_y);
#endif
}

float GLGizmosManager::get_scaled_total_width() const
{
//BBS: GUI refactor: to support top layout
#if BBS_TOOLBAR_ON_TOP
    return m_layout.scale * (2.0f * m_layout.border + (float)get_selectable_idxs().size() * m_layout.stride_x() - m_layout.gap_x);
#else
    return 2.0f * m_layout.scaled_border() + m_layout.scaled_icons_size();
#endif
}

GLGizmoBase* GLGizmosManager::get_current() const
{
    return ((m_current == Undefined) || m_gizmos.empty()) ? nullptr : m_gizmos[m_current].get();
}

GLGizmoBase* GLGizmosManager::get_gizmo(GLGizmosManager::EType type) const
{
    return ((type == Undefined) || m_gizmos.empty()) ? nullptr : m_gizmos[type].get();
}

GLGizmosManager::EType GLGizmosManager::get_gizmo_from_name(const std::string& gizmo_name) const
{
    std::vector<size_t> selectable_idxs = get_selectable_idxs();
    for (size_t idx = 0; idx < selectable_idxs.size(); ++idx)
    {
        std::string filename = m_gizmos[selectable_idxs[idx]]->get_icon_filename();
        filename = filename.substr(0, filename.find_first_of('.'));
        if (filename == gizmo_name)
            return (GLGizmosManager::EType)selectable_idxs[idx];
    }
    return GLGizmosManager::EType::Undefined;
}

bool GLGizmosManager::generate_icons_texture()
{
    std::string path = resources_dir() + "/images/";
    std::vector<std::string> filenames;
    for (size_t idx=0; idx<m_gizmos.size(); ++idx)
    {
        auto &gizmo = m_gizmos[idx];
        if (gizmo != nullptr)
        {
            const std::string& icon_filename = gizmo->get_icon_filename();
            if (!icon_filename.empty())
                filenames.push_back(path + icon_filename);
        }
    }

    std::vector<std::pair<int, bool>> states;
    states.push_back(std::make_pair(1, false)); // Activable
    states.push_back(std::make_pair(0, true));  // Selected
    states.push_back(std::make_pair(2, false)); // Disabled
    states.push_back(std::make_pair(0, false)); // Hovered
    states.push_back(std::make_pair(0, false)); // HighlightedShown
    states.push_back(std::make_pair(2, false)); // HighlightedHidden

    unsigned int sprite_size_px = (unsigned int)m_layout.scaled_icons_size();
//    // force even size
//    if (sprite_size_px % 2 != 0)
//        sprite_size_px += 1;

    std::vector<std::string> borders;
    borders.push_back(path + "toolbar_border_disable.svg");
    borders.push_back(path + "toolbar_border_hover.svg");
    borders.push_back(path + "toolbar_border_press.svg");

    bool res = m_icons_texture.load_from_svg_files_as_sprites_array(filenames, borders, states, sprite_size_px, false);
    if (res)
        m_icons_texture_dirty = false;

    return res;
}

void GLGizmosManager::update_hover_state(const EType &type)
{
    assert(m_enabled);
    if (type == Undefined) { 
        m_hover = Undefined;
        m_tooltip.clear();
        return;
    }

    const GLGizmoBase &hovered_gizmo = *m_gizmos[type];
    m_hover = hovered_gizmo.is_activable() ? type : Undefined;    
    m_tooltip = hovered_gizmo.get_name();
}

bool GLGizmosManager::activate_gizmo(EType type, bool allow_deferred_deactivation)
{
    // On Wayland, GL init may be deferred and gizmos may not be populated yet.
    if (m_gizmos.empty())
        return type == Undefined;

    // already activated
    if (m_current == type) return true;

    if (m_current != Undefined) {
        // clean up previous gizmo
        GLGizmoBase &old_gizmo = *m_gizmos[m_current];
        const EType previous_type = m_current;
        if (allow_deferred_deactivation && !m_serializing && old_gizmo.is_activable() &&
            old_gizmo.defer_deactivation(
                [this, lifetime = std::weak_ptr<uint8_t>(m_lifetime), previous_type, type]() {
                    // The painter owns/cancels this continuation and invokes it only
                    // after publication, while its manager/canvas are still alive.
                    if (lifetime.expired() || m_serializing || m_current != previous_type)
                        return;
                    if (activate_gizmo(type)) {
                        update_data();
                        m_pending_update = true;
                        m_parent.set_as_dirty();
                        m_parent.request_extra_frame();
                    } else {
                        release_current_gizmo_after_failed_deactivation(previous_type);
                    }
                },
                [this, lifetime = std::weak_ptr<uint8_t>(m_lifetime), previous_type] {
                    if (!lifetime.expired())
                        release_current_gizmo_after_failed_deactivation(previous_type);
                }))
            return false;
        if (old_gizmo.get_state() != GLGizmoBase::Off)
            old_gizmo.set_state(GLGizmoBase::Off);
        if (old_gizmo.get_state() != GLGizmoBase::Off)
            return false; // gizmo refused to be turned off, do nothing.

        old_gizmo.unregister_raycasters_for_picking();
        // The Scene may display Page authority before legacy annotation is
        // published. Keep this logical boundary open (with the painter Off),
        // so neither LeavingGizmo nor the next EnteringGizmo captures old data.
        auto* plater = wxGetApp().plater();
        if (!m_serializing && allow_deferred_deactivation &&
            old_gizmo.wants_enter_leave_snapshots() && plater &&
            gpu_paint_defer_project_page_action(plater->model().id().id,
                [this, lifetime = std::weak_ptr<uint8_t>(m_lifetime), previous_type, type] {
                    if (lifetime.expired()) return;
                    auto* current_plater = wxGetApp().plater();
                    const bool scope_valid = current_plater != nullptr &&
                        current_plater->get_current_canvas3D() == &m_parent &&
                        &m_parent.get_gizmos_manager() == this;
                    if (!scope_valid || m_serializing || m_current != previous_type) {
                        if (!m_serializing)
                            release_current_gizmo_after_failed_deactivation(previous_type);
                        return;
                    }
                    if (activate_gizmo(type)) {
                        update_data();
                        m_pending_update = true;
                        m_parent.set_as_dirty();
                        m_parent.request_extra_frame();
                    } else {
                        release_current_gizmo_after_failed_deactivation(previous_type);
                    }
                }, [this, lifetime = std::weak_ptr<uint8_t>(m_lifetime), previous_type] {
                    if (lifetime.expired()) return;
                    // Cancellation can arrive after a project/canvas switch.
                    // The captured manager is still the only authority needed:
                    // release_current_gizmo_after_failed_deactivation() also
                    // verifies that the retained slot is this exact, already
                    // Off gizmo before changing logical state.
                    // Page failure must release only the already-Off logical
                    // painter. It must not replay a toolbar action or snapshot
                    // an annotation that never crossed the Page barrier.
                    release_current_gizmo_after_failed_deactivation(previous_type);
                })) {
            // The old gizmo is Off but retains its logical identity until
            // publication. Release scene-hiding and clipping data now rather
            // than leaving it armed throughout this deferred boundary.
            if (m_common_gizmos_data)
                m_common_gizmos_data->update(CommonGizmosDataID(0));
            size_t active_volumes = 0u, inactive_volumes = 0u;
            for (const GLVolume* volume : m_parent.get_volumes().volumes) {
                if (!volume) continue;
                if (volume->is_active) ++active_volumes;
                else ++inactive_volumes;
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_scene_visibility result=gizmo_off_released"
                    << " current_type=" << static_cast<int>(previous_type)
                    << " active_volumes=" << active_volumes
                    << " inactive_volumes=" << inactive_volumes
                    << " common_data_requirements=0 publication_pending=1"
                    << " logical_exit_retained=1";
            });
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
            return false;
        }
        if (!m_serializing && old_gizmo.wants_enter_leave_snapshots())
            Plater::TakeSnapshot
                snapshot(wxGetApp().plater(),
                         old_gizmo.get_gizmo_leaving_text(),
                         UndoRedo::SnapshotType::LeavingGizmoWithAction);
    }

    if (type == Undefined) { 
        // it is deactivation of gizmo
        m_current = Undefined;
        return true;
    }

    // set up new gizmo
    GLGizmoBase& new_gizmo = *m_gizmos[type];
    if (!new_gizmo.is_activable()) return false;

    if (!m_serializing)
        if (auto* painter = dynamic_cast<GLGizmoPainterBase*>(&new_gizmo))
            if (!painter->prepare_gpu_paint_entry_snapshot()) return false;
    if (!m_serializing && new_gizmo.wants_enter_leave_snapshots())
        Plater::TakeSnapshot snapshot(wxGetApp().plater(),
                                      new_gizmo.get_gizmo_entering_text(),
                                      UndoRedo::SnapshotType::EnteringGizmo);

    m_current = type;
    reset_surface_effect_warning_state(this, m_parent.get_wxglcanvas());
    new_gizmo.set_state(GLGizmoBase::On);
    if (new_gizmo.get_state() != GLGizmoBase::On) {
        m_current = Undefined;
        return false; // gizmo refused to be turned on.
    }

    new_gizmo.register_raycasters_for_picking();

    // sucessful activation of gizmo
    return true;
}


bool GLGizmosManager::grabber_contains_mouse() const
{
    if (!m_enabled)
        return false;

    GLGizmoBase* curr = get_current();
    return (curr != nullptr) ? (curr->get_hover_id() != -1) : false;
}


bool GLGizmosManager::is_in_editing_mode(bool error_notification) const
{
    //if (m_current != SlaSupports || ! dynamic_cast<GLGizmoSlaSupports*>(get_current())->is_in_editing_mode())
        return false;

    // BBS: remove SLA editing notification
    //return true;
}


bool GLGizmosManager::is_hiding_instances() const
{
    return (m_common_gizmos_data
         && m_common_gizmos_data->instances_hider()
         && m_common_gizmos_data->instances_hider()->is_valid());
}

std::string get_name_from_gizmo_etype(GLGizmosManager::EType type)
{
    switch (type) {
    case GLGizmosManager::EType::Move:
        return "Move";
    case GLGizmosManager::EType::Rotate:
        return "Rotate";
    case GLGizmosManager::EType::Scale:
        return "Scale";
    case GLGizmosManager::EType::Flatten:
        return "Flatten";
    case GLGizmosManager::EType::Cut:
        return "Cut";
    case GLGizmosManager::EType::MeshBoolean:
        return "MeshBoolean";
    case GLGizmosManager::EType::FdmSupports:
        return "FdmSupports";
    case GLGizmosManager::EType::Seam:
        return "Seam";
    case GLGizmosManager::EType::Emboss:
        return "Text";
    case GLGizmosManager::EType::MmuSegmentation:
        return "Color Painting";
    case GLGizmosManager::EType::FuzzySkin:
        return "Fuzzy Skin Painting";
    case GLGizmosManager::EType::SimplePaint:
        return "Simple Color Painting";
    case GLGizmosManager::EType::Hollowing: 
        return "Hollow";
    case GLGizmosManager::EType::Clone:
        return "Clone";
    case GLGizmosManager::EType::ImageProjection:
        return "Image Projection";
    case GLGizmosManager::EType::TextureMapping:
        return "Texture Mapping";
    default:
        return "";
    }
    return "";
}

} // namespace GUI
} // namespace Slic3r
