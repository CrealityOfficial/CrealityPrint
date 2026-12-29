#include "libslic3r/Point.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/Utils.hpp"

#include "GLToolbar.hpp"
#include "PrepareToolbarLayout.hpp"
#include "3DScene.hpp"
#include <glad/gl.h>
#include "ImGuiWrapper.hpp"
#include <imgui/imgui_internal.h>
#include "GUI_Colors.hpp"

#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"

#include <wx/event.h>
#include <wx/bitmap.h>
#include <wx/dcmemory.h>
#include <wx/settings.h>
#include <wx/glcanvas.h>

#include <cmath>
#include <float.h>
#include <utility>

namespace Slic3r {
namespace GUI {

//BBS: GUI refactor: GLToolbar
wxDEFINE_EVENT(EVT_GLTOOLBAR_OPEN_PROJECT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_SLICE_ALL, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_SLICE_PLATE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_PRINT_ALL, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_PRINT_PLATE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_EXPORT_GCODE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_SEND_GCODE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_UPLOAD_GCODE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_EXPORT_SLICED_FILE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_EXPORT_ALL_SLICED_FILE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_PRINT_SELECT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_SEND_TO_PRINTER, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_SEND_TO_PRINTER_ALL, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_PRINT_MULTI_MACHINE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_FLUIDD_PRINT_MACHINE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_SEND_TO_LOCAL_NET_PRINTER, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_UPLOAD_3MF, SimpleEvent);


wxDEFINE_EVENT(EVT_GLTOOLBAR_PRINTER, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_ADD, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_DELETE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_DELETE_ALL, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_ADD_PLATE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_DEL_PLATE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_ORIENT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_ARRANGE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_CUT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_COPY, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_PASTE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_LAYERSEDITING, SimpleEvent);
//BBS: add clone event
wxDEFINE_EVENT(EVT_GLTOOLBAR_CLONE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_MORE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_FEWER, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_SPLIT_OBJECTS, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_SPLIT_VOLUMES, SimpleEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_FILLCOLOR, IntEvent);
wxDEFINE_EVENT(EVT_GLTOOLBAR_SELECT_SLICED_PLATE, wxCommandEvent);

wxDEFINE_EVENT(EVT_GLVIEWTOOLBAR_3D, SimpleEvent);
wxDEFINE_EVENT(EVT_GLVIEWTOOLBAR_PREVIEW, SimpleEvent);
wxDEFINE_EVENT(EVT_GLVIEWTOOLBAR_BRIM_EARS, SimpleEvent);
wxDEFINE_EVENT(EVT_GLVIEWTOOLBAR_ASSEMBLE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLVIEWTOOLBAR_AI_CLOUD_SERVICE, SimpleEvent);

const GLToolbarItem::ActionCallback GLToolbarItem::Default_Action_Callback = [](){};
const GLToolbarItem::VisibilityCallback GLToolbarItem::Default_Visibility_Callback = []()->bool { return true; };
const GLToolbarItem::EnablingCallback GLToolbarItem::Default_Enabling_Callback = []()->bool { return true; };
const GLToolbarItem::RenderCallback GLToolbarItem::Default_Render_Callback = [](float, float, float, float){};

GLToolbarItem::Data::Option::Option()
    : toggable(false)
    , action_callback(Default_Action_Callback)
    , render_callback(nullptr)
{
}

GLToolbarItem::Data::Data()
    : name("")
    , icon_filename("")
    , tooltip("")
    , additional_tooltip("")
    , sprite_id(-1)
    , visible(true)
    , visibility_callback(Default_Visibility_Callback)
    , enabling_callback(Default_Enabling_Callback)
    //BBS: GUI refactor
    , extra_size_ratio(0.0)
    , button_text("")
    //BBS gei a default value
    , image_width(40)
    , image_height(40)
{
}

GLToolbarItem::GLToolbarItem(GLToolbarItem::EType type, const GLToolbarItem::Data& data)
    : m_type(type)
    , m_state(Normal)
    , m_data(data)
    , m_last_action_type(Undefined)
    , m_highlight_state(NotHighlighted)
{
    render_left_pos = 0.0f;
}


bool GLToolbarItem::update_visibility()
{
    bool visible = m_data.visibility_callback();
    bool ret = (m_data.visible != visible);
    if (ret)
        m_data.visible = visible;
    // Return false for separator as it would always return true.
    return is_separator() ? false : ret;
}

bool GLToolbarItem::update_enabled_state()
{
    bool enabled = m_data.enabling_callback();
    bool ret = (is_enabled() != enabled);
    if (ret)
        m_state = enabled ? GLToolbarItem::Normal : GLToolbarItem::Disabled;

    return ret;
}

//BBS: GUI refactor: GLToolbar
void GLToolbarItem::render_text(float left, float right, float bottom, float top) const
{
    float tex_width = (float)m_data.text_texture.get_width();
    float tex_height = (float)m_data.text_texture.get_height();
    //float inv_tex_width = (tex_width != 0.0f) ? 1.0f / tex_width : 0.0f;
    //float inv_tex_height = (tex_height != 0.0f) ? 1.0f / tex_height : 0.0f;

    float internal_left_uv = 0.0f;
    float internal_right_uv = (float)m_data.text_texture.m_original_width / tex_width;
    float internal_top_uv = 0.0f;
    float internal_bottom_uv = (float)m_data.text_texture.m_original_height / tex_height;

    GLTexture::render_sub_texture(m_data.text_texture.get_id(), left, right, bottom, top, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });
}

//BBS: GUI refactor: GLToolbar
int GLToolbarItem::generate_texture(wxFont& font)
{
    int ret = 0;
    bool result;

    if (m_type != ActionWithText && m_type != ActionWithTextImage)
        return -1;

    result = m_data.text_texture.generate_from_text_string(m_data.button_text, font);
    if (!result)
        ret = -1;

    return ret;
}


int GLToolbarItem::generate_image_texture()
{
    int ret = 0;
    bool result = false;
    if (m_type != ActionWithTextImage)
        return -1;

    /* load default texture when image is empty */
    if (m_data.image_data.empty()) {
        std::string default_image = resources_dir() + "/images/default_thumbnail.svg";
        result = m_data.image_texture.load_from_svg_file(default_image, true, false, false, m_data.image_width);
    }  else {
        result = m_data.image_texture.load_from_raw_data(m_data.image_data, m_data.image_width, m_data.image_height);
    }
    if (!result)
        ret = -1;

    return ret;
}


void GLToolbarItem::render(unsigned int tex_id,
                           float        left,
                           float        right,
                           float        bottom,
                           float        top,
                           int render_state,
                           unsigned int tex_width,
                           unsigned int tex_height,
                           unsigned int icon_size) const
{
    auto uv  = get_uvs_with_render_state(render_state, tex_width, tex_height, icon_size);
    GLTexture::render_sub_texture(tex_id, left, right, bottom, top, uv);

    if (is_pressed()) {
        if ((m_last_action_type == Left) && m_data.left.can_render())
            m_data.left.render_callback(left, right, bottom, top);
        else if ((m_last_action_type == Right) && m_data.right.can_render())
            m_data.right.render_callback(left, right, bottom, top);
    }
}


void GLToolbarItem::render(unsigned int tex_id, float left, float right, float bottom, float top, GLTexture::Quad_UVs uv) const
{
    GLTexture::render_sub_texture(tex_id, left, right, bottom, top, uv);

    if (is_pressed()) {
        if ((m_last_action_type == Left) && m_data.left.can_render())
            m_data.left.render_callback(left, right, bottom, top);
        else if ((m_last_action_type == Right) && m_data.right.can_render())
            m_data.right.render_callback(left, right, bottom, top);
    }
}

void GLToolbarItem::render(unsigned int tex_id, float left, float right, float bottom, float top, unsigned int tex_width, unsigned int tex_height, unsigned int icon_size) const
{
    auto uv = get_uvs(tex_width, tex_height, icon_size);
    GLTexture::render_sub_texture(tex_id, left, right, bottom, top, uv);

    if (is_pressed())
    {
        if ((m_last_action_type == Left) && m_data.left.can_render())
            m_data.left.render_callback(left, right, bottom, top);
        else if ((m_last_action_type == Right) && m_data.right.can_render())
            m_data.right.render_callback(left, right, bottom, top);
    }
}

void GLToolbarItem::render_image(unsigned int tex_id, float left, float right, float bottom, float top, unsigned int tex_width, unsigned int tex_height, unsigned int icon_size) const
{
    GLTexture::Quad_UVs image_uvs = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
    //GLTexture::Quad_UVs image_uvs = { { 0.0f, 1.0f }, { 1.0f, 1.0f }, { 1.0f, 0.0f }, { 0.0f, 0.0f } };

    GLTexture::render_sub_texture(tex_id, left, right, bottom, top, image_uvs);

    if (is_pressed()) {
        if ((m_last_action_type == Left) && m_data.left.can_render())
            m_data.left.render_callback(left, right, bottom, top);
        else if ((m_last_action_type == Right) && m_data.right.can_render())
            m_data.right.render_callback(left, right, bottom, top);
    }
}

GLTexture::Quad_UVs GLToolbarItem::get_uvs(unsigned int tex_width, unsigned int tex_height, unsigned int icon_size) const
{
    assert((tex_width != 0) && (tex_height != 0));
    GLTexture::Quad_UVs ret;
    // tiles in the texture are spaced by 1 pixel
    float icon_size_px   = (float) (tex_width - 1) / ((float) Num_States + (float) Num_Rendered_Highlight_States);
    char  render_state   = (m_highlight_state == NotHighlighted ? m_state : Num_States + m_highlight_state);
    float inv_tex_width  = 1.0f / (float) tex_width;
    float inv_tex_height = 1.0f / (float) tex_height;
    // tiles in the texture are spaced by 1 pixel
    float u_offset   = 1.0f * inv_tex_width;
    float v_offset   = 1.0f * inv_tex_height;
    float du         = icon_size_px * inv_tex_width;
    float dv         = icon_size_px * inv_tex_height;
    float left       = u_offset + (float) render_state * du;
    float right      = left + du - u_offset;
    float top        = v_offset + (float) m_data.sprite_id * dv;
    float bottom     = top + dv - v_offset;
    ret.left_top     = {left, top};
    ret.left_bottom  = {left, bottom};
    ret.right_bottom = {right, bottom};
    ret.right_top    = {right, top};
    return ret;
}

GLTexture::Quad_UVs GLToolbarItem::get_uvs_with_render_state(int          render_state,
                                                             unsigned int tex_width,
                                                             unsigned int tex_height,
                                                             unsigned int icon_size) const
{
    assert((tex_width != 0) && (tex_height != 0));
    GLTexture::Quad_UVs ret;
    // tiles in the texture are spaced by 1 pixel
    float icon_size_px = (float) (tex_width - 1) / ((float) Num_States + (float) Num_Rendered_Highlight_States);
    // char  render_state   = (m_highlight_state == NotHighlighted ? m_state : Num_States + m_highlight_state);
    float inv_tex_width  = 1.0f / (float) tex_width;
    float inv_tex_height = 1.0f / (float) tex_height;
    // tiles in the texture are spaced by 1 pixel
    float u_offset   = 1.0f * inv_tex_width;
    float v_offset   = 1.0f * inv_tex_height;
    float du         = icon_size_px * inv_tex_width;
    float dv         = icon_size_px * inv_tex_height;
    float left       = u_offset + (float) render_state * du;
    float right      = left + du - u_offset;
    float top        = v_offset + (float) m_data.sprite_id * dv;
    float bottom     = top + dv - v_offset;
    ret.left_top     = {left, top};
    ret.left_bottom  = {left, bottom};
    ret.right_bottom = {right, bottom};
    ret.right_top    = {right, top};
    return ret;
}

BackgroundTexture::Metadata::Metadata()
    : filename("")
    , left(0)
    , right(0)
    , top(0)
    , bottom(0)
{
}

const float GLToolbar::Default_Icons_Size = 40.0f;

GLToolbar::Layout::Layout()
    : type(Horizontal)
    , horizontal_orientation(HO_Center)
    , vertical_orientation(VO_Center)
    , top(0.0f)
    , left(0.0f)
    , border(0.0f)
    , separator_size(0.0f)
    , gap_size(0.0f)
    , icons_size(Default_Icons_Size)
    , scale(1.0f)
    , width(0.0f)
    , height(0.0f)
    , dirty(true)
    , scroll(0.0f)
{
}

GLToolbar::GLToolbar(GLToolbar::EType type, const std::string& name)
    : m_type(type)
    , m_name(name)
    , m_enabled(false)
    , m_icons_texture_dirty(true)
    , m_pressed_toggable_id(-1)
{
}

GLToolbar::~GLToolbar()
{
    for (GLToolbarItem* item : m_items)
    {
        delete item;
    }
}

bool GLToolbar::init(const BackgroundTexture::Metadata& background_texture)
{
    std::string path = resources_dir() + "/images/";
    bool res = false;

    if (m_name == "Main" && !wxGetApp().dark_mode()) {
        // An empty filename requests a transparent Assembly-view toolbar so the
        // parent canvas surface remains visible behind Move/Rotate.
        // Retain a 64px texture so existing nine-slice metadata stays valid.
        const wxColour surface = background_texture.filename.empty()
            ? wxColour(0, 0, 0, 0)
            : LightTheme::color(LightTheme::Role::ToolbarBackground);
        std::vector<unsigned char> pixels(64 * 64 * 4);
        for (size_t i = 0; i < pixels.size(); i += 4) {
            pixels[i] = surface.Red();
            pixels[i + 1] = surface.Green();
            pixels[i + 2] = surface.Blue();
            pixels[i + 3] = surface.Alpha();
        }
        m_background_texture.texture.reset();
        res = m_background_texture.texture.load_from_raw_data(std::move(pixels), 64, 64);
    } else if (!background_texture.filename.empty())
        res = m_background_texture.texture.load_from_png_file(path + background_texture.filename, false, GLTexture::SingleThreaded, false);

    if (res)
        m_background_texture.metadata = background_texture;

    return res;
}

bool GLToolbar::init_arrow(const std::string& filename)
{
    if (m_arrow_texture.get_id() != 0)
        return true;

    const std::string path = resources_dir() + "/images/";
    return (!filename.empty()) ? m_arrow_texture.load_from_svg_file(path + filename, false, false, false, 1000) : false;
}

GLToolbar::Layout::EType GLToolbar::get_layout_type() const
{
    return m_layout.type;
}

void GLToolbar::set_layout_type(GLToolbar::Layout::EType type)
{
    m_layout.type = type;
    m_layout.dirty = true;
}

void GLToolbar::set_position(float top, float left)
{
    m_layout.top = top;
    m_layout.left = left;
}

void GLToolbar::set_border(float border)
{
    m_layout.border = border;
    m_layout.dirty = true;
}

void GLToolbar::set_separator_size(float size)
{
    m_layout.separator_size = size;
    m_layout.dirty = true;
}

void GLToolbar::set_gap_size(float size)
{
    m_layout.gap_size = size;
    m_layout.dirty = true;
}

void GLToolbar::set_icons_size(float size)
{
    if (m_layout.icons_size != size)
    {
        m_layout.icons_size = size;
        m_layout.dirty = true;
        m_icons_texture_dirty = true;
    }
}

void GLToolbar::set_text_size(float size)
{
    if (m_layout.text_size != size)
    {
        m_layout.text_size = size;
        m_layout.dirty = true;
    }
}

void GLToolbar::set_scale(float scale)
{
    if (m_layout.scale != scale) {
        m_layout.scale = scale;
        m_layout.dirty = true;
        m_icons_texture_dirty = true;
    }
}

//BBS: GUI refactor: GLToolbar
bool GLToolbar::add_item(const GLToolbarItem::Data& data, GLToolbarItem::EType type)
{
    GLToolbarItem* item = new GLToolbarItem(type, data);
    if (item == nullptr)
        return false;

    m_items.push_back(item);
    m_layout.dirty = true;
    m_icons_texture_dirty = true;
    return true;
}

bool GLToolbar::del_all_item()
{
    m_layout.scroll = 0.0f;
    m_page_index = 0;
    m_page_count = 1;
    for (int i = 0; i < m_items.size(); i++) {
        delete m_items[i];
        m_items[i] = nullptr;
    }
    m_items.clear();
    m_layout.dirty = true;
    m_icons_texture_dirty = true;
    return true;
}

bool GLToolbar::add_separator()
{
    GLToolbarItem::Data data;
    GLToolbarItem* item = new GLToolbarItem(GLToolbarItem::Separator, data);
    if (item == nullptr)
        return false;

    m_items.push_back(item);
    m_layout.dirty = true;
    return true;
}

float GLToolbar::get_width()
{
    if (m_layout.dirty)
        calc_layout();

    return m_layout.width;
}

float GLToolbar::get_height()
{
    if (m_layout.dirty)
        calc_layout();

    return m_layout.height;
}

void GLToolbar::select_item(const std::string& name)
{
    if (is_item_disabled(name))
        return;

    for (GLToolbarItem* item : m_items)
    {
        if (!item->is_disabled())
        {
            bool hover = item->is_hovered();
            item->set_state((item->get_name() == name) ? (hover ? GLToolbarItem::HoverPressed : GLToolbarItem::Pressed) : (hover ? GLToolbarItem::Hover : GLToolbarItem::Normal));
        }
    }
}

bool GLToolbar::is_item_pressed(const std::string& name) const
{
    for (const GLToolbarItem* item : m_items)
    {
        if (item->get_name() == name)
            return item->is_pressed();
    }

    return false;
}

bool GLToolbar::is_item_disabled(const std::string& name) const
{
    for (const GLToolbarItem* item : m_items)
    {
        if (item->get_name() == name)
            return item->is_disabled();
    }

    return false;
}

bool GLToolbar::is_item_visible(const std::string& name) const
{
    for (const GLToolbarItem* item : m_items)
    {
        if (item->get_name() == name)
            return item->is_visible();
    }

    return false;
}

bool GLToolbar::is_any_item_pressed() const
{
    for (const GLToolbarItem* item : m_items)
    {
        if (item->is_pressed())
            return true;
    }

    return false;
}

int GLToolbar::get_item_id(const std::string& name) const
{
    for (int i = 0; i < (int)m_items.size(); ++i)
    {
        if (m_items[i]->get_name() == name)
            return i;
    }

    return -1;
}

std::string GLToolbar::get_tooltip() const
{
    std::string tooltip;

    for (GLToolbarItem* item : m_items)
    {
        if (item->is_hovered())
        {
            tooltip = item->get_tooltip();
            if (!item->is_pressed())
            {
                const std::string& additional_tooltip = item->get_additional_tooltip();
                if (!additional_tooltip.empty())
                    tooltip += "\n" + additional_tooltip;

                break;
            }
        }
    }

    return tooltip;
}

void GLToolbar::get_additional_tooltip(int item_id, std::string& text)
{
    if (0 <= item_id && item_id < (int)m_items.size())
    {
        text = m_items[item_id]->get_additional_tooltip();
        return;
    }

    text.clear();
}

void GLToolbar::set_additional_tooltip(int item_id, const std::string& text)
{
    if (0 <= item_id && item_id < (int)m_items.size())
        m_items[item_id]->set_additional_tooltip(text);
}

void GLToolbar::set_tooltip(int item_id, const std::string& text)
{
    if (0 <= item_id && item_id < (int)m_items.size())
        m_items[item_id]->set_tooltip(text);
}

bool GLToolbar::update_items_state()
{
    bool ret = false;
    ret |= update_items_visibility();
    ret |= update_items_enabled_state();
    if (!is_any_item_pressed())
        m_pressed_toggable_id = -1;

    return ret;
}

void GLToolbar::render(const GLCanvas3D& parent,GLToolbarItem::EType type)
{
    if (!m_enabled || m_items.empty())
        return;

    if (m_icons_texture_dirty)
        generate_icons_texture();

    switch (m_layout.type)
    {
    default:
    case Layout::Horizontal: { render_horizontal(parent,type); break; }
    case Layout::Vertical:   { render_vertical(parent); break; }
    }
}

void GLToolbar::render(const GLCanvas3D& parent, float scroll, GLToolbarItem::EType type)
{
    if (!m_enabled || m_items.empty())
        return;

    if (m_icons_texture_dirty)
        generate_icons_texture();

    switch (m_layout.type) {
    default:
    case Layout::Horizontal: {

        if(wxGetApp().easy_mode())
            render_horizontal_simple(parent, type, scroll);
        else
            render_horizontal(parent, type, scroll);

        break;
    }
    case Layout::Vertical: {
//        assert(0, "to be continue");
        render_vertical(parent);
        break;
    }
    }
}

bool GLToolbar::on_mouse(wxMouseEvent& evt, GLCanvas3D& parent)
{
    if (!m_enabled)
        return false;

    const Vec2d mouse_pos((double)evt.GetX(), (double)evt.GetY());
    bool processed = false;

    // mouse anywhere
    if (!evt.Dragging() && !evt.Leaving() && !evt.Entering() && m_mouse_capture.parent != nullptr) {
        if (m_mouse_capture.any() && (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())) {
            // prevents loosing selection into the scene if mouse down was done inside the toolbar and mouse up was down outside it,
            // as when switching between views
            m_mouse_capture.reset();
            if (m_name == "Main")
                parent.set_as_dirty();
            return true;
        }
        m_mouse_capture.reset();
    }

    if (evt.Moving() || (m_layout.limit_width >= 0.0f && (evt.LeftDown() || evt.RightDown() || evt.LeftDClick())))
        update_hover_state(mouse_pos, parent);
    else if (evt.LeftUp()) {
        if (m_mouse_capture.left) {
            processed = true;
            m_mouse_capture.left = false;
        }
        else
            return false;
    }
    else if (evt.MiddleUp()) {
        if (m_mouse_capture.middle) {
            processed = true;
            m_mouse_capture.middle = false;
        }
        else
            return false;
    }
    else if (evt.RightUp()) {
        if (m_mouse_capture.right) {
            processed = true;
            m_mouse_capture.right = false;
        }
        else
            return false;
    }
    else if (evt.Dragging()) {
        if (m_mouse_capture.any())
            // if the button down was done on this toolbar, prevent from dragging into the scene
            processed = true;
        else
            return false;
    }

    const int item_id = contains_mouse(mouse_pos, parent);
    if (item_id != -1) {
        // mouse inside toolbar
        if (evt.LeftDown() || evt.LeftDClick()) {
            m_mouse_capture.left = true;
            m_mouse_capture.parent = &parent;
            processed = true;

            if (item_id != -2 && !m_items[item_id]->is_separator() && !m_items[item_id]->is_disabled() &&
                (m_pressed_toggable_id == -1 || m_items[item_id]->get_last_action_type() == GLToolbarItem::Left)) {

                //if (item_id != get_item_id("arrange")) {
                //    // try to close arrange menu first
                //    GLToolbarItem* arrange_item = get_item("arrange");
                //    arrange_item->set_visible(false);
                //    force_right_action(get_item_id("arrange"), parent);
                //}

                // mouse is inside an icon
                do_action(GLToolbarItem::Left, item_id, parent, true);
                parent.set_as_dirty();
            }
        }
        else if (evt.MiddleDown()) {
            m_mouse_capture.middle = true;
            m_mouse_capture.parent = &parent;
        }
        else if (evt.RightDown()) {
            m_mouse_capture.right = true;
            m_mouse_capture.parent = &parent;
            processed = true;
            if (item_id != -2 && !m_items[item_id]->is_separator() && !m_items[item_id]->is_disabled() &&
                (m_pressed_toggable_id == -1 || m_items[item_id]->get_last_action_type() == GLToolbarItem::Right)) {
                // mouse is inside an icon
                do_action(GLToolbarItem::Right, item_id, parent, true);
                parent.set_as_dirty();
            }
        }
    }

    return processed;
}

void GLToolbar::calc_layout()
{
    switch (m_layout.type)
    {
    default:
    case Layout::Horizontal:
    {
        if(wxGetApp().easy_mode()) {
            m_layout.width = get_width_horizontal_simple();
        }
        else
        {
            m_layout.width = get_width_horizontal();
        }
        
        m_layout.height = get_height_horizontal();
        break;
    }
    case Layout::Vertical:
    {
        m_layout.width = get_width_vertical();
        m_layout.height = get_height_vertical();
        break;
    }
    }

    m_layout.dirty = false;
}

//BBS: GUI refactor: GLToolbar
float GLToolbar::get_width_horizontal() const
{
    int nVisCnt = 0;
    float size = 2.0f * m_layout.border;
    for (unsigned int i = 0; i < (unsigned int)m_items.size(); ++i)
    {
        if (!m_items[i]->is_visible())
            continue;
        
        nVisCnt++;

        if (m_items[i]->is_separator())
            size += m_layout.separator_size;
        else
        {
            size += (float)m_layout.icons_size;
            if (m_items[i]->is_action_with_text())
                size += m_items[i]->get_extra_size_ratio() * m_layout.icons_size;
            if (m_items[i]->is_action_with_text_image())
                size += m_layout.text_size;
        }
    }

    if (m_items.size() > 1)
        size += ((float)nVisCnt - 1.0f) * m_layout.gap_size;

    return size * m_layout.scale;
}

//BBS: GUI refactor: GLToolbar
float GLToolbar::get_width_vertical() const
{
    float max_extra_text_size = 0.0;
    for (unsigned int i = 0; i < (unsigned int)m_items.size(); ++i)
    {
        if (m_items[i]->is_action_with_text())
        {
            float temp_size = m_items[i]->get_extra_size_ratio() * m_layout.icons_size;

            max_extra_text_size = (temp_size > max_extra_text_size) ? temp_size : max_extra_text_size;
        }

        if (m_items[i]->is_action_with_text_image())
        {
            max_extra_text_size = m_layout.text_size;
        }
    }

    return (2.0f * m_layout.border + m_layout.icons_size + max_extra_text_size) * m_layout.scale;
}

float GLToolbar::get_height_horizontal() const
{
    return (get_top_border() + m_layout.border + m_layout.icons_size) * m_layout.scale;
}

float GLToolbar::get_height_vertical() const
{
    return get_main_size();
}

float GLToolbar::get_main_size() const
{
    float size = 2.0f * m_layout.border;
    for (unsigned int i = 0; i < (unsigned int)m_items.size(); ++i)
    {
        if (!m_items[i]->is_visible())
            continue;

        if (m_items[i]->is_separator())
            size += m_layout.separator_size;
        else
            size += (float)m_layout.icons_size;
    }

    if (m_items.size() > 1)
        size += ((float)m_items.size() - 1.0f) * m_layout.gap_size;

    return size * m_layout.scale;
}

int GLToolbar::get_visible_items_cnt() const
{
    int cnt = 0;
    for (unsigned int i = 0; i < (unsigned int)m_items.size(); ++i)
        if (m_items[i]->is_visible() && !m_items[i]->is_separator())
            cnt++;

    return cnt;
}

void GLToolbar::do_action(GLToolbarItem::EActionType type, int item_id, GLCanvas3D& parent, bool check_hover)
{
    if (m_pressed_toggable_id == -1 || m_pressed_toggable_id == item_id) {
        if (0 <= item_id && item_id < (int)m_items.size()) {
            GLToolbarItem* item = m_items[item_id];
            if (item != nullptr && !item->is_separator() && !item->is_disabled() && (!check_hover || item->is_hovered())) {
                auto& gizmos = parent.get_gizmos_manager();
                auto* current = gizmos.get_current();
                // Preserve the whole click until the old tool is closed and its
                // paint is published. A false painter defer may already have moved
                // its display buffers to Scene, so even the toolbar's pre-action
                // render must stay behind this boundary.
                // Clicking the current painter remains a close, not a reopen.
                if ((m_name == "Main" || m_name == "object_manipulate" || m_name == "easymode_Main") &&
                    current != nullptr && item->get_name() != current->get_name(false)) {
                    const auto resume = [this, &parent, type, name = item->get_name()] {
                        if (parent.get_gizmos_manager().get_current_type() != GLGizmosManager::Undefined)
                            return;
                        // Closing can rebuild the toolbar even on the synchronous
                        // path. Resolve the stable name instead of retaining item.
                        update_items_state();
                        const int resumed_id = get_item_id(name);
                        if (m_enabled && resumed_id >= 0 && m_items[resumed_id]->is_visible())
                            do_action(type, resumed_id, parent, false);
                    };
                    auto* plater = wxGetApp().plater();
                    if (plater != nullptr && plater->get_view3D_canvas3D() == &parent) {
                        if (!plater->defer_gizmo_action(resume, true))
                            resume();
                        return;
                    }
                    // Other canvases must never close the primary View3D tool.
                    if (gizmos.defer_current_action([&parent, resume] {
                        parent.exit_gizmo();
                        resume();
                    }))
                        return;
                }
                if ((type == GLToolbarItem::Right && item->is_right_toggable()) ||
                    (type == GLToolbarItem::Left && item->is_left_toggable())) {
                    GLToolbarItem::EState state = item->get_state();
                    if (state == GLToolbarItem::Hover)
                        item->set_state(GLToolbarItem::HoverPressed);
                    else if (state == GLToolbarItem::HoverPressed)
                        item->set_state(GLToolbarItem::Hover);
                    else if (state == GLToolbarItem::Pressed)
                        item->set_state(GLToolbarItem::Normal);
                    else if (state == GLToolbarItem::Normal)
                        item->set_state(GLToolbarItem::Pressed);

                    m_pressed_toggable_id = item->is_pressed() ? item_id : -1;
                    item->reset_last_action_type();

                    parent.render();
                    switch (type)
                    {
                    default:
                    case GLToolbarItem::Left:  { item->do_left_action(); break; }
                    case GLToolbarItem::Right: { item->do_right_action(); break; }
                    }
                }
                else {
                    if (m_type == Radio)
                        select_item(item->get_name());
                    else
                        item->set_state(item->is_hovered() ? GLToolbarItem::HoverPressed : GLToolbarItem::Pressed);

                    item->reset_last_action_type();
                    parent.render();
                    switch (type)
                    {
                    default:
                    case GLToolbarItem::Left: { item->do_left_action(); break; }
                    case GLToolbarItem::Right: { item->do_right_action(); break; }
                    }

                    if (m_type == Normal && item->get_state() != GLToolbarItem::Disabled) {
                        // the item may get disabled during the action, if not, set it back to normal state
                        // When the user clicks on the control and completes the action, the control state should be set to Hover
                        item->set_state(GLToolbarItem::Hover);
                        parent.render();
                    }
                }
            }
        }
    }
}

void GLToolbar::update_hover_state(const Vec2d& mouse_pos, GLCanvas3D& parent)
{
    if (!m_enabled)
        return;

    switch (m_layout.type)
    {
    default:
    case Layout::Horizontal: 
    { 
        if(wxGetApp().easy_mode()) {
            update_hover_state_horizontal_simple(mouse_pos, parent); 
        }
        else
        {
            update_hover_state_horizontal(mouse_pos, parent);
        }
        
        break; 
    }
    case Layout::Vertical:   { update_hover_state_vertical(mouse_pos, parent); break; }
    }
}

void GLToolbar::update_hover_state_horizontal(const Vec2d& mouse_pos, GLCanvas3D& parent)
{
    const int hovered = contains_mouse_horizontal(mouse_pos, parent);
    for (size_t id = 0; id < m_items.size(); ++id) {
        GLToolbarItem* item = m_items[id];
        if (!item->is_visible() || item->is_separator())
            continue;

        const GLToolbarItem::EState state = item->get_state();
        const bool inside = int(id) == hovered;
        switch (state)
        {
        case GLToolbarItem::Normal:
        {
            if (inside) {
                item->set_state(GLToolbarItem::Hover);
                parent.set_as_dirty();
            }

            break;
        }
        case GLToolbarItem::Hover:
        {
            if (!inside) {
                item->set_state(GLToolbarItem::Normal);
                parent.set_as_dirty();
            }

            break;
        }
        case GLToolbarItem::Pressed:
        {
            if (inside) {
                item->set_state(GLToolbarItem::HoverPressed);
                parent.set_as_dirty();
            }

            break;
        }
        case GLToolbarItem::HoverPressed:
        {
            if (!inside) {
                item->set_state(GLToolbarItem::Pressed);
                parent.set_as_dirty();
            }

            break;
        }
        case GLToolbarItem::Disabled:
        {
            if (inside) {
                item->set_state(GLToolbarItem::HoverDisabled);
                parent.set_as_dirty();
            }

            break;
        }
        case GLToolbarItem::HoverDisabled:
        {
            if (!inside) {
                item->set_state(GLToolbarItem::Disabled);
                parent.set_as_dirty();
            }

            break;
        }
        default:
        {
            break;
        }
        }
    }
}

void GLToolbar::update_hover_state_vertical(const Vec2d& mouse_pos, GLCanvas3D& parent)
{
    const Size cnv_size = parent.get_canvas_size();
    const Vec2d scaled_mouse_pos((mouse_pos.x() - 0.5 * (double)cnv_size.get_width()), (0.5 * (double)cnv_size.get_height() - mouse_pos.y()));

    const float icons_size = m_layout.icons_size * m_layout.scale;
    const float separator_size = m_layout.separator_size * m_layout.scale;
    const float gap_size = m_layout.gap_size * m_layout.scale;
    const float border = m_layout.border * m_layout.scale;

    const float separator_stride = separator_size + gap_size;
    const float icon_stride = icons_size + gap_size;

    float left = m_layout.left + border;
    float top  = m_layout.top - border;

    for (GLToolbarItem* item : m_items) {
        if (!item->is_visible())
            continue;

        if (item->is_separator())
            top -= separator_stride;
        else {
            float right  = left + icons_size;
            const float bottom = top - icons_size;

            if (item->is_action_with_text_image())
                right += m_layout.text_size * m_layout.scale;

            //BBS: GUI refactor: GLToolbar
            if (item->is_action_with_text())
                right += icons_size * item->get_extra_size_ratio();

            GLToolbarItem::EState state = item->get_state();
            const bool inside = (left <= (float)scaled_mouse_pos.x()) &&
                                ((float)scaled_mouse_pos.x() <= right) &&
                                (bottom <= (float)scaled_mouse_pos.y()) &&
                                ((float)scaled_mouse_pos.y() <= top);

            switch (state)
            {
            case GLToolbarItem::Normal:
            {
                if (inside) {
                    item->set_state(GLToolbarItem::Hover);
                    parent.set_as_dirty();
                }

                break;
            }
            case GLToolbarItem::Hover:
            {
                if (!inside) {
                    item->set_state(GLToolbarItem::Normal);
                    parent.set_as_dirty();
                }

                break;
            }
            case GLToolbarItem::Pressed:
            {
                if (inside) {
                    item->set_state(GLToolbarItem::HoverPressed);
                    parent.set_as_dirty();
                }

                break;
            }
            case GLToolbarItem::HoverPressed:
            {
                if (!inside) {
                    item->set_state(GLToolbarItem::Pressed);
                    parent.set_as_dirty();
                }

                break;
            }
            case GLToolbarItem::Disabled:
            {
                if (inside) {
                    item->set_state(GLToolbarItem::HoverDisabled);
                    parent.set_as_dirty();
                }

                break;
            }
            case GLToolbarItem::HoverDisabled:
            {
                if (!inside) {
                    item->set_state(GLToolbarItem::Disabled);
                    parent.set_as_dirty();
                }

                break;
            }
            default:
            {
                break;
            }
            }

            top -= icon_stride;
        }
    }
}

GLToolbarItem* GLToolbar::get_item(const std::string& item_name)
{
    if (!m_enabled)
        return nullptr;

    for (GLToolbarItem* item : m_items)
    {
        if (item->get_name() == item_name)
        {
            return item;
        }
    }
    return nullptr;
}

int GLToolbar::contains_mouse(const Vec2d& mouse_pos, const GLCanvas3D& parent) const
{
    if (!m_enabled)
        return -1;

    switch (m_layout.type)
    {
    default:
    case Layout::Horizontal: 
    { 
        if(wxGetApp().easy_mode())
            return contains_mouse_horizontal_simple(mouse_pos, parent);
        else
            return contains_mouse_horizontal(mouse_pos, parent);

    }
    case Layout::Vertical:   { return contains_mouse_vertical(mouse_pos, parent); }
    }
}

int GLToolbar::contains_mouse_horizontal(const Vec2d& mouse_pos, const GLCanvas3D& parent) const
{
    const Size cnv_size = parent.get_canvas_size();
    const Vec2d scaled_mouse_pos((mouse_pos.x() - 0.5 * (double)cnv_size.get_width()), (0.5 * (double)cnv_size.get_height() - mouse_pos.y()));
    if (!contains_horizontal_viewport(scaled_mouse_pos.x()))
        return -1;

    const float icons_size = m_layout.icons_size * m_layout.scale;
    const float separator_size = m_layout.separator_size * m_layout.scale;
    const float gap_size = m_layout.gap_size * m_layout.scale;
    const float border = m_layout.border * m_layout.scale;

    const float top = m_layout.top - get_top_border() * m_layout.scale;
    if (scaled_mouse_pos.y() > top || scaled_mouse_pos.y() <= top - icons_size)
        return -1;

    // Each icon owns its first pixel. A gap (including one just off the
    // previous page) must never take the left edge of the following icon.
    float left = m_layout.left + border + m_layout.scroll;
    for (size_t id = 0; id < m_items.size(); ++id) {
        const GLToolbarItem* item = m_items[id];
        if (!item->is_visible())
            continue;

        float right = left + (item->is_separator() ? separator_size : icons_size);
        if (item->is_action_with_text())
            right += icons_size * item->get_extra_size_ratio();

        const double x = scaled_mouse_pos.x();
        if (left <= x && x < right)
            return int(id);
        left = right + gap_size;
        if (id + 1 < m_items.size() && right <= x && x < left)
            return -2;
    }

    return -1;
}

int GLToolbar::contains_mouse_vertical(const Vec2d& mouse_pos, const GLCanvas3D& parent) const
{
    const Size cnv_size = parent.get_canvas_size();
    const Vec2d scaled_mouse_pos((mouse_pos.x() - 0.5 * (double)cnv_size.get_width()), (0.5 * (double)cnv_size.get_height() - mouse_pos.y()));

    const float icons_size = m_layout.icons_size * m_layout.scale;
    const float separator_size = m_layout.separator_size * m_layout.scale;
    const float gap_size = m_layout.gap_size * m_layout.scale;
    const float border = m_layout.border * m_layout.scale;

    const float left = m_layout.left + border;
    float top = m_layout.top - border;

    for (size_t id = 0; id < m_items.size(); ++id) {
        GLToolbarItem* item = m_items[id];

        if (!item->is_visible())
            continue;

        if (item->is_separator()) {
            const float right = left + icons_size;
            float bottom = top - separator_size;

            // mouse inside the separator
            if (left <= (float)scaled_mouse_pos.x() &&
                (float)scaled_mouse_pos.x() <= right &&
                bottom <= (float)scaled_mouse_pos.y() &&
                (float)scaled_mouse_pos.y() <= top)
                return id;

            top = bottom;
            bottom -= gap_size;

            if (id < m_items.size() - 1) {
                // mouse inside the gap
                if (left <= (float)scaled_mouse_pos.x() &&
                    (float)scaled_mouse_pos.x() <= right &&
                    bottom <= (float)scaled_mouse_pos.y() &&
                    (float)scaled_mouse_pos.y() <= top)
                    return -2;
            }

            top = bottom;
        }
        else {
            float right = left + icons_size;
            float bottom = top - icons_size;

            if (item->is_action_with_text_image())
                right += m_layout.text_size * m_layout.scale;

            //BBS: GUI refactor: GLToolbar
            if (item->is_action_with_text())
                right += icons_size * item->get_extra_size_ratio();

            // mouse inside the icon
            if (left <= (float)scaled_mouse_pos.x() &&
                (float)scaled_mouse_pos.x() <= right &&
                bottom <= (float)scaled_mouse_pos.y() &&
                (float)scaled_mouse_pos.y() <= top)
                return id;

            top = bottom;
            bottom -= gap_size;

            if (id < m_items.size() - 1) {
                // mouse inside the gap
                if (left <= (float)scaled_mouse_pos.x() &&
                    (float)scaled_mouse_pos.x() <= right &&
                    bottom <= (float)scaled_mouse_pos.y() &&
                    (float)scaled_mouse_pos.y() <= top)
                    return -2;
            }

            top = bottom;
        }
    }

    return -1;
}

void GLToolbar::render_background(float left, float top, float right, float bottom, float border_w, float border_h) const
{
    const unsigned int tex_id = m_background_texture.texture.get_id();
    const float tex_width = (float)m_background_texture.texture.get_width();
    const float tex_height = (float)m_background_texture.texture.get_height();
    if (tex_id != 0 && tex_width > 0.0f && tex_height > 0.0f) {
        const float inv_tex_width  = 1.0f / tex_width;
        const float inv_tex_height = 1.0f / tex_height;

        const float internal_left   = left + border_w;
        const float internal_right  = right - border_w;
        const float internal_top    = top - border_h;
        const float internal_bottom = bottom + border_w;

        const float left_uv   = 0.0f;
        const float right_uv  = 1.0f;
        const float top_uv    = 1.0f;
        const float bottom_uv = 0.0f;

        const float internal_left_uv = (float)m_background_texture.metadata.left * inv_tex_width;
        const float internal_right_uv = 1.0f - (float)m_background_texture.metadata.right * inv_tex_width;
        const float internal_top_uv = 1.0f - (float)m_background_texture.metadata.top * inv_tex_height;
        const float internal_bottom_uv = (float)m_background_texture.metadata.bottom * inv_tex_height;

        // top-left corner
        if (m_layout.horizontal_orientation == Layout::HO_Left || m_layout.vertical_orientation == Layout::VO_Top)
            GLTexture::render_sub_texture(tex_id, left, internal_left, internal_top, top, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });
        else
            GLTexture::render_sub_texture(tex_id, left, internal_left, internal_top, top, { { left_uv, internal_top_uv }, { internal_left_uv, internal_top_uv }, { internal_left_uv, top_uv }, { left_uv, top_uv } });

        // top edge
        if (m_layout.vertical_orientation == Layout::VO_Top)
            GLTexture::render_sub_texture(tex_id, internal_left, internal_right, internal_top, top, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });
        else
            GLTexture::render_sub_texture(tex_id, internal_left, internal_right, internal_top, top, { { internal_left_uv, internal_top_uv }, { internal_right_uv, internal_top_uv }, { internal_right_uv, top_uv }, { internal_left_uv, top_uv } });

        // top-right corner
        if (m_layout.horizontal_orientation == Layout::HO_Right || m_layout.vertical_orientation == Layout::VO_Top)
            GLTexture::render_sub_texture(tex_id, internal_right, right, internal_top, top, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });
        else
            GLTexture::render_sub_texture(tex_id, internal_right, right, internal_top, top, { { internal_right_uv, internal_top_uv }, { right_uv, internal_top_uv }, { right_uv, top_uv }, { internal_right_uv, top_uv } });

        // center-left edge
        if (m_layout.horizontal_orientation == Layout::HO_Left)
            GLTexture::render_sub_texture(tex_id, left, internal_left, internal_bottom, internal_top, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });
        else
            GLTexture::render_sub_texture(tex_id, left, internal_left, internal_bottom, internal_top, { { left_uv, internal_bottom_uv }, { internal_left_uv, internal_bottom_uv }, { internal_left_uv, internal_top_uv }, { left_uv, internal_top_uv } });

        // center
        GLTexture::render_sub_texture(tex_id, internal_left, internal_right, internal_bottom, internal_top, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });

        // center-right edge
        if (m_layout.horizontal_orientation == Layout::HO_Right)
            GLTexture::render_sub_texture(tex_id, internal_right, right, internal_bottom, internal_top, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });
        else
            GLTexture::render_sub_texture(tex_id, internal_right, right, internal_bottom, internal_top, { { internal_right_uv, internal_bottom_uv }, { right_uv, internal_bottom_uv }, { right_uv, internal_top_uv }, { internal_right_uv, internal_top_uv } });

        // bottom-left corner
        if (m_layout.horizontal_orientation == Layout::HO_Left || m_layout.vertical_orientation == Layout::VO_Bottom)
            GLTexture::render_sub_texture(tex_id, left, internal_left, bottom, internal_bottom, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });
        else
            GLTexture::render_sub_texture(tex_id, left, internal_left, bottom, internal_bottom, { { left_uv, bottom_uv }, { internal_left_uv, bottom_uv }, { internal_left_uv, internal_bottom_uv }, { left_uv, internal_bottom_uv } });

        // bottom edge
        if (m_layout.vertical_orientation == Layout::VO_Bottom)
            GLTexture::render_sub_texture(tex_id, internal_left, internal_right, bottom, internal_bottom, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });
        else
            GLTexture::render_sub_texture(tex_id, internal_left, internal_right, bottom, internal_bottom, { { internal_left_uv, bottom_uv }, { internal_right_uv, bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_left_uv, internal_bottom_uv } });

        // bottom-right corner
        if (m_layout.horizontal_orientation == Layout::HO_Right || m_layout.vertical_orientation == Layout::VO_Bottom)
            GLTexture::render_sub_texture(tex_id, internal_right, right, bottom, internal_bottom, { { internal_left_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });
        else
            GLTexture::render_sub_texture(tex_id, internal_right, right, bottom, internal_bottom, { { internal_right_uv, bottom_uv }, { right_uv, bottom_uv }, { right_uv, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv } });
    }
}

void GLToolbar::render_arrow(const GLCanvas3D& parent, GLToolbarItem* highlighted_item)
{
    if (!highlighted_item)
        return;
    const float canvas_width = parent.get_canvas_size().get_width();
    const double item_center = highlighted_item->render_left_pos * 0.5 * canvas_width +
        0.5 * m_layout.icons_size * m_layout.scale;
    if (!contains_horizontal_viewport(item_center))
        return;
    // arrow texture not initialized
    if (m_arrow_texture.get_id() == 0)
        return;

    float inv_zoom = (float)wxGetApp().plater()->get_camera().get_inv_zoom();
    float factor = inv_zoom * m_layout.scale;

    float scaled_icons_size = m_layout.icons_size * factor;
    float scaled_separator_size = m_layout.separator_size * factor;
    float scaled_gap_size = m_layout.gap_size * factor;
    float border = m_layout.border * factor;

    float separator_stride = scaled_separator_size + scaled_gap_size;
    float icon_stride = scaled_icons_size + scaled_gap_size;

    float left = m_layout.left + m_layout.scroll;
    float top = m_layout.top - icon_stride;

    bool found = false;
    for (const GLToolbarItem* item : m_items) {
        if (!item->is_visible())
            continue;

        if (item->is_separator())
            left += separator_stride;
        else {
            if (item->get_name() == highlighted_item->get_name()) {
                found = true;
                break;
            }
            left += icon_stride;
        }
    }
    if (!found)
        return;

    left += border;
    top -= separator_stride;
    float right = left + scaled_icons_size;

    const unsigned int tex_id = m_arrow_texture.get_id();
    // arrow width and height
    const float arr_tex_width = (float)m_arrow_texture.get_width();
    const float arr_tex_height = (float)m_arrow_texture.get_height();
    if (tex_id != 0 && arr_tex_width > 0.0f && arr_tex_height > 0.0f) {
        float internal_left = left + border - scaled_icons_size * 1.5f; // add scaled_icons_size for huge arrow
        float internal_right = right - border + scaled_icons_size * 1.5f;
        float internal_top = top - border;
        // bottom is not moving and should be calculated from arrow texture sides ratio
        float arrow_sides_ratio = (float)m_arrow_texture.get_height() / (float)m_arrow_texture.get_width();
        float internal_bottom = internal_top - (internal_right - internal_left) * arrow_sides_ratio ;

        const float left_uv   = 0.0f;
        const float right_uv  = 1.0f;
        const float top_uv    = 1.0f;
        const float bottom_uv = 0.0f;

        GLTexture::render_sub_texture(tex_id, internal_left, internal_right, internal_bottom, internal_top, { { left_uv, top_uv }, { right_uv, top_uv }, { right_uv, bottom_uv }, { left_uv, bottom_uv } });
    }
}

bool GLToolbar::render_prepare_glass(const GLCanvas3D& parent)
{
    const int h = parent.get_canvas_size().get_height();
    const float scale = parent.get_scale();
    const auto [left, width] = parent.get_prepare_toolbar_bounds();
    const float height = Prepare_Height * scale;
    const float bottom = h - parent.get_prepare_toolbar_inset() - height;
    const ImVec2& options = parent.get_prepare_printer_options_size();
    return render_glass(parent, left, bottom, width, height, Vec4f::Zero(), nullptr, true,
                        Vec2f(std::min(options.x, width), options.y));
}

bool GLToolbar::render_glass(const GLCanvas3D& parent, float left, float bottom, float width, float height,
                             const Vec4f& tint, const ImRect* clip, bool prepare_toolbar, const Vec2f& printer_options_size)
{
    GLShaderProgram* shader = wxGetApp().get_shader("prepare_glass");
    if (!shader) return false;
    const Size canvas = parent.get_canvas_size();
    const int w = canvas.get_width(), h = canvas.get_height();
    const float scale = parent.get_scale();
    if (width <= 0 || height <= 0 || (clip && (clip->GetWidth() <= 0.0f || clip->GetHeight() <= 0.0f)))
        return false;
    // Include the surrounding pixels sampled by the edge reflections.
    const int pad = int(std::ceil(16.0f * scale));
    const float visible_left = clip ? clip->Min.x : left;
    const float visible_bottom = clip ? h - clip->Max.y : bottom - printer_options_size.y();
    const float visible_right = clip ? clip->Max.x : left + width;
    const float visible_top = clip ? h - clip->Min.y : bottom + height;
    const int x = std::max(0, int(std::floor(visible_left)) - pad);
    const int y = std::max(0, int(std::floor(visible_bottom)) - pad);
    const int cw = std::min(w, int(std::ceil(visible_right)) + pad) - x;
    const int ch = std::min(h, int(std::ceil(visible_top)) + pad) - y;
    if (cw <= 0 || ch <= 0)
        return false;

    if (!m_glass_quad.is_initialized()) {
        GLModel::Geometry quad;
        quad.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P2T2 };
        for (const Vec2f& p : { Vec2f(0, 0), Vec2f(1, 0), Vec2f(1, 1), Vec2f(0, 1) })
            quad.add_vertex(p, p);
        quad.add_triangle(0, 1, 2);
        quad.add_triangle(0, 2, 3);
        m_glass_quad.init_from(std::move(quad));
    }

    m_glass_backdrop.copy_framebuffer_region(x, y, cw, ch);
    Transform3d transform = Transform3d::Identity();
    transform.translate(Vec3d(2.0 * x / w - 1.0, 2.0 * y / h - 1.0, 0));
    transform.scale(Vec3d(2.0 * cw / w, 2.0 * ch / h, 1));
    shader->start_using();
    shader->set_uniform("view_model_matrix", transform);
    shader->set_uniform("projection_matrix", Transform3d::Identity());
    shader->set_uniform("capture_size", Vec2f(cw, ch));
    shader->set_uniform("card_center", Vec2f(left + width * 0.5f - x, bottom + height * 0.5f - y));
    shader->set_uniform("card_size", Vec2f(width / scale, height / scale));
    const Vec2f options_size = printer_options_size / scale;
    shader->set_uniform("printer_options_size", options_size);
    shader->set_uniform("pixel_scale", scale);
    shader->set_uniform("dark", wxGetApp().dark_mode());
    shader->set_uniform("surface_tint", tint);
    shader->set_uniform("prepare_toolbar", prepare_toolbar);
    Vec4f visible_rect(0.0f, 0.0f, float(cw), float(ch));
    if (clip)
        visible_rect = Vec4f(visible_left - x, visible_bottom - y, visible_right - x, visible_top - y);
    shader->set_uniform("visible_rect", visible_rect);
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_glass_backdrop.get_id()));
    m_glass_quad.render();
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    shader->stop_using();
    return true;
}

void GLToolbar::render_horizontal(const GLCanvas3D& parent,GLToolbarItem::EType type)
{
    const GLGizmosManager& gizmos = parent.get_gizmos_manager();

    const Size cnv_size = parent.get_canvas_size();
    const float cnv_w = (float)cnv_size.get_width();
    const float cnv_h = (float)cnv_size.get_height();

    if (cnv_w == 0 || cnv_h == 0)
        return;

    const float inv_cnv_w = 1.0f / cnv_w;
    const float inv_cnv_h = 1.0f / cnv_h;

    const float icons_size_x = 2.0f * m_layout.icons_size * m_layout.scale * inv_cnv_w;
    const float icons_size_y = 2.0f * m_layout.icons_size * m_layout.scale * inv_cnv_h;
    const float separator_size = 2.0f * m_layout.separator_size * m_layout.scale * inv_cnv_w;
    const float gap_size = 2.0f * m_layout.gap_size * m_layout.scale * inv_cnv_w;
    const float border_w = 2.0f * m_layout.border * m_layout.scale * inv_cnv_w;
    const float border_h = 2.0f * m_layout.border * m_layout.scale * inv_cnv_h;
    const float width = 2.0f * get_width() * inv_cnv_w;
    const float height = 2.0f * get_height() * inv_cnv_h;

    const float separator_stride = separator_size + gap_size;
    const float icon_stride = icons_size_x + gap_size;

    float left   = 2.0f * m_layout.left * inv_cnv_w;
    float top    = 2.0f * m_layout.top * inv_cnv_h;
    float right = left + width;
    if (type == GLToolbarItem::SeparatorLine)
        right = left + width * 0.5;
    const float bottom = top - height;

    render_background(left, top, m_horizontal_expand?1.0:right, bottom, border_w, border_h);

    left += border_w;
    top -= 2.0f * get_top_border() * m_layout.scale * inv_cnv_h;

    // renders icons
    for (const GLToolbarItem* item : m_items) {
        if (!item->is_visible())
            continue;

        if (item->is_separator())
            left += separator_stride;
        else {
            //BBS GUI refactor
            item->render_left_pos = left;
            if (!item->is_action_with_text_image()) {
                unsigned int tex_id = m_icons_texture.get_id();
                int tex_width = m_icons_texture.get_width();
                int tex_height = m_icons_texture.get_height();
                if ((tex_id == 0) || (tex_width <= 0) || (tex_height <= 0))
                    return;

                std::string filename        = item->get_icon_filename();
                filename                    = filename.substr(0, filename.find_first_of('.'));
                GLGizmosManager::EType type = gizmos.get_gizmo_from_name(filename); 
                GLGizmoBase* base = gizmos.get_gizmo(type);
                GLToolbarItem::EState idx  = (GLToolbarItem::EState) gizmos.get_state_index(type);
                if (base && idx == GLToolbarItem::EState::Pressed) {                
                    item->render(tex_id, left, left + icons_size_x, top - icons_size_y, top, idx, (unsigned int) tex_width,
                                 (unsigned int) tex_height, (unsigned int) (m_layout.icons_size * m_layout.scale));
                } else {
                    item->render(tex_id, left, left + icons_size_x, top - icons_size_y, top, (unsigned int) tex_width,
                                 (unsigned int) tex_height, (unsigned int) (m_layout.icons_size * m_layout.scale));
                }
            }
            //BBS: GUI refactor: GLToolbar
            if (item->is_action_with_text())
            {
                float scaled_text_size = item->get_extra_size_ratio() * icons_size_x;
                item->render_text(left + icons_size_x, left + icons_size_x + scaled_text_size, top - icons_size_y, top);
                left += scaled_text_size;
            }
            left += icon_stride;
        }
    }
}

void GLToolbar::render_horizontal(const GLCanvas3D& parent, GLToolbarItem::EType type, float scroll) 
{
    const GLGizmosManager& gizmos = parent.get_gizmos_manager();

    const Size  cnv_size = parent.get_canvas_size();
    const float cnv_w    = (float) cnv_size.get_width();
    const float cnv_h    = (float) cnv_size.get_height();

    if (cnv_w == 0 || cnv_h == 0)
        return;

    const float inv_cnv_w = 1.0f / cnv_w;
    const float inv_cnv_h = 1.0f / cnv_h;

    const float icons_size_x   = 2.0f * m_layout.icons_size * m_layout.scale * inv_cnv_w;
    const float icons_size_y   = 2.0f * m_layout.icons_size * m_layout.scale * inv_cnv_h;
    const float separator_size = 2.0f * m_layout.separator_size * m_layout.scale * inv_cnv_w;
    const float gap_size       = 2.0f * m_layout.gap_size * m_layout.scale * inv_cnv_w;
    const float border_w       = 2.0f * m_layout.border * m_layout.scale * inv_cnv_w;
    const float border_h       = 2.0f * m_layout.border * m_layout.scale * inv_cnv_h;
    const float width          = 2.0f * get_width() * inv_cnv_w;
    const float height         = 2.0f * get_height() * inv_cnv_h;

    const float separator_stride = separator_size + gap_size;
    const float icon_stride      = icons_size_x + gap_size;

    const float bg_left = 2.0f * (m_layout.left) * inv_cnv_w;
    float top   = 2.0f * m_layout.top * inv_cnv_h;
    float right = bg_left + width;
    if (type == GLToolbarItem::SeparatorLine)
        right = bg_left + width * 0.5;
    if (m_layout.limit_width >= 0.0f) {
        right = bg_left + 2.0f * m_layout.limit_width * inv_cnv_w;
    }
    // The printer summary and tools share one glass surface. Keep the fallback
    // height exact even when the top and bottom padding round differently.
    const bool prepare_toolbar = m_name == "Main" && parent.get_prepare_toolbar_inset() > 0.0f;
    const float bottom = top - (prepare_toolbar ? 2.0f * Prepare_Height * parent.get_scale() * inv_cnv_h : height);
    const float background_top = top + (m_name == "Main" && !prepare_toolbar
        ? 2.0f * Group_Heading_Height * parent.get_scale() * inv_cnv_h : 0.0f);
    const float prepare_width = prepare_toolbar ? parent.get_prepare_toolbar_width() : 0.0f;
    const float background_left = prepare_toolbar ? 2.0f * parent.get_prepare_toolbar_left() * inv_cnv_w - 1.0f :
        (m_name == "Main" ? -1.0f : bg_left);
    const float background_right = prepare_toolbar ? background_left + 2.0f * prepare_width * inv_cnv_w :
        (m_horizontal_expand ? 1.0f : right);
    if (!prepare_toolbar || !render_prepare_glass(parent))
        render_background(background_left, background_top, background_right, bottom, border_w, border_h);

    // Clip every icon and text primitive to the same edges used for picking.
    ScopeGuard restore_scissor;
    if (prepare_toolbar && m_layout.limit_width >= 0.0f) {
        GLint previous_box[4];
        glsafe(::glGetIntegerv(GL_SCISSOR_BOX, previous_box));
        const GLboolean was_enabled = ::glIsEnabled(GL_SCISSOR_TEST);
        restore_scissor = ScopeGuard([previous_box, was_enabled] {
            glsafe(::glScissor(previous_box[0], previous_box[1], previous_box[2], previous_box[3]));
            if (!was_enabled)
                glsafe(::glDisable(GL_SCISSOR_TEST));
        });
        int clip_left = std::clamp(int(std::ceil(cnv_w * 0.5f + m_layout.left)), 0, int(cnv_w));
        int clip_right = std::clamp(int(std::floor(cnv_w * 0.5f + m_layout.left + m_layout.limit_width)),
                                    clip_left, int(cnv_w));
        int clip_bottom = 0, clip_top = int(cnv_h);
        if (was_enabled) {
            clip_left = std::max(clip_left, previous_box[0]);
            clip_right = std::min(clip_right, previous_box[0] + previous_box[2]);
            clip_bottom = std::max(clip_bottom, previous_box[1]);
            clip_top = std::min(clip_top, previous_box[1] + previous_box[3]);
        }
        glsafe(::glEnable(GL_SCISSOR_TEST));
        glsafe(::glScissor(clip_left, clip_bottom, std::max(0, clip_right - clip_left),
                          std::max(0, clip_top - clip_bottom)));
    }

    float left = 2.0f * (m_layout.left + scroll) * inv_cnv_w;
    left += border_w;
    top -= 2.0f * get_top_border() * m_layout.scale * inv_cnv_h;

    // renders icons
    for (const GLToolbarItem* item : m_items) {
        if (!item->is_visible())
            continue;

        if (item->is_separator())
            left += separator_stride;
        else {
            // BBS GUI refactor
            item->render_left_pos = left;
            if (!item->is_action_with_text_image() && !item->is_action_with_text()) {
                unsigned int tex_id     = m_icons_texture.get_id();
                int          tex_width  = m_icons_texture.get_width();
                int          tex_height = m_icons_texture.get_height();
                if ((tex_id == 0) || (tex_width <= 0) || (tex_height <= 0))
                    return;

                // Half a pixel of tolerance keeps accumulated NDC rounding from
                // treating a fully visible icon as a clipped one.
                const float icon_right = left + icons_size_x;
                if (icon_right > bg_left + inv_cnv_w && left < right - inv_cnv_w) {
                    std::string filename        = item->get_icon_filename();
                    filename                    = filename.substr(0, filename.find_first_of('.'));
                    GLGizmosManager::EType type = gizmos.get_gizmo_from_name(filename);
                    GLGizmoBase*           base = gizmos.get_gizmo(type);
                    GLToolbarItem::EState  idx  = (GLToolbarItem::EState) gizmos.get_state_index(type);

                    bool override_state = base && idx == GLToolbarItem::Pressed;
                    if (prepare_toolbar && item->is_hovered() && !item->is_disabled()) {
                        if (m_mouse_capture.left) {
                            idx = GLToolbarItem::HoverPressed;
                            override_state = true;
                        } else if (item->is_pressed()) {
                            idx = GLToolbarItem::Pressed;
                            override_state = true;
                        }
                    }

                    const auto icon_size = static_cast<unsigned int>(m_layout.icons_size * m_layout.scale);
                    auto uv = override_state ? item->get_uvs_with_render_state(idx, tex_width, tex_height, icon_size)
                                             : item->get_uvs(tex_width, tex_height, icon_size);
                    const float visible_left = std::max(left, bg_left);
                    const float visible_right = std::min(icon_right, right);
                    const bool cut_left = visible_left - left > inv_cnv_w;
                    const bool cut_right = icon_right - visible_right > inv_cnv_w;
                    if (cut_left || cut_right) {
                        const float u = uv.left_bottom.u;
                        const float du = (uv.right_bottom.u - u) / icons_size_x;
                        uv.left_bottom.u = uv.left_top.u = u + (visible_left - left) * du;
                        uv.right_bottom.u = uv.right_top.u = u + (visible_right - left) * du;
                    }

                    // The shader is shared with other controls. Fade only the
                    // clipped icon, keeping complete tools and arrows fully opaque.
                    ScopeGuard clear_fade;
                    if (prepare_toolbar && (cut_left || cut_right)) {
                        if (auto* shader = wxGetApp().get_shader("flat_texture")) {
                            const float edge = cnv_w * 0.5f + m_layout.left;
                            const float fade = std::min(22.0f * parent.get_scale(), (visible_right - visible_left) * cnv_w * 0.5f);
                            shader->start_using();
                            shader->set_uniform("horizontal_edge_fade", Vec4f(edge, edge + m_layout.limit_width,
                                cut_left ? fade : 0.0f, cut_right ? fade : 0.0f));
                            shader->stop_using();
                            clear_fade = ScopeGuard([shader] {
                                shader->start_using();
                                shader->set_uniform("horizontal_edge_fade", Vec4f(0.0f, 0.0f, 0.0f, 0.0f));
                                shader->stop_using();
                            });
                        }
                    }
                    item->render(tex_id, visible_left, visible_right, top - icons_size_y, top, uv);
                }
                
            }
            // BBS: GUI refactor: GLToolbar
            if (item->is_action_with_text()) {
                //float scaled_text_size = item->get_extra_size_ratio() * icons_size_x;

                // 等高于图标（可稍微缩 90% 避免裁边）
                constexpr float kTextHeightScale = 0.7f;
                const float text_h = kTextHeightScale * icons_size_y;
                // extra_size_ratio = original_w / original_h，之前在 generate_button_text_textures 里已回填
                const float text_w = item->get_extra_size_ratio() * 0.03;

                const float text_left   = left + icons_size_x;
                const float text_right  = text_left + text_w;
                const float text_bottom = top - text_h;

                float scaled_text_size = item->get_extra_size_ratio() * icons_size_y; // 用高度换算
                //item->render_text(left + icons_size_x, left + icons_size_x + scaled_text_size, top - icons_size_y, top);

                item->render_text(text_left, text_right, text_bottom, top);

                //left += scaled_text_size;

                left += text_w;
            }
            left += icon_stride;
        }
    }
}

void GLToolbar::render_vertical(const GLCanvas3D& parent)
{
    const Size cnv_size = parent.get_canvas_size();
    const float cnv_w = (float)cnv_size.get_width();
    const float cnv_h = (float)cnv_size.get_height();

    if (cnv_w == 0 || cnv_h == 0)
        return;

    const float inv_cnv_w = 1.0f / cnv_w;
    const float inv_cnv_h = 1.0f / cnv_h;

    const float icons_size_x = 2.0f * m_layout.icons_size * m_layout.scale * inv_cnv_w;
    const float icons_size_y = 2.0f * m_layout.icons_size * m_layout.scale * inv_cnv_h;
    const float separator_size = 2.0f * m_layout.separator_size * m_layout.scale * inv_cnv_h;
    const float gap_size = 2.0f * m_layout.gap_size * m_layout.scale * inv_cnv_h;
    const float border_w = 2.0f * m_layout.border * m_layout.scale * inv_cnv_w;
    const float border_h = 2.0f * m_layout.border * m_layout.scale * inv_cnv_h;
    const float width = 2.0f * get_width() * inv_cnv_w;
    const float height = 2.0f * get_height() * inv_cnv_h;

    const float separator_stride = separator_size + gap_size;
    const float icon_stride = icons_size_y + gap_size;

    float left         = 2.0f * m_layout.left * inv_cnv_w;
    float top          = 2.0f * m_layout.top * inv_cnv_h;
    const float right  = left + width;
    const float bottom = top - height;

    render_background(left, top, right, bottom, border_w, border_h);

    left += border_w;
    top  -= border_h;

    // renders icons
    for (const GLToolbarItem* item : m_items) {
        if (!item->is_visible())
            continue;

        if (item->is_separator())
            top -= separator_stride;
        else {
            unsigned int tex_id;
            int tex_width, tex_height;
            if (item->is_action_with_text_image()) {
                float scaled_text_size = m_layout.text_size * m_layout.scale * inv_cnv_w;
                float scaled_text_width = item->get_extra_size_ratio() * icons_size_x;
                float scaled_text_border = 2.5 * m_layout.scale * inv_cnv_h;
                float scaled_text_height = icons_size_y / 2.0f;
                item->render_text(left, left + scaled_text_size, top - scaled_text_border - scaled_text_height, top - scaled_text_border);

                float image_left = left + scaled_text_size;
                tex_id = item->m_data.image_texture.get_id();
                tex_width = item->m_data.image_texture.get_width();
                tex_height = item->m_data.image_texture.get_height();
                if ((tex_id == 0) || (tex_width <= 0) || (tex_height <= 0))
                    return;
                item->render_image(tex_id, image_left, image_left + icons_size_x, top - icons_size_y, top, (unsigned int)tex_width, (unsigned int)tex_height, (unsigned int)(m_layout.icons_size * m_layout.scale));
            }
            else {
                tex_id = m_icons_texture.get_id();
                tex_width = m_icons_texture.get_width();
                tex_height = m_icons_texture.get_height();
                if ((tex_id == 0) || (tex_width <= 0) || (tex_height <= 0))
                    return;
                item->render(tex_id, left, left + icons_size_x, top - icons_size_y, top, (unsigned int)tex_width, (unsigned int)tex_height, (unsigned int)(m_layout.icons_size * m_layout.scale));
                //BBS: GUI refactor: GLToolbar
            }
            if (item->is_action_with_text())
            {
                float scaled_text_width = item->get_extra_size_ratio() * icons_size_x;
                float scaled_text_height = icons_size_y;
                item->render_text(left + icons_size_x, left + icons_size_x + scaled_text_width, top - scaled_text_height, top);
            }
            top -= icon_stride;
        }
    }
}

bool GLToolbar::generate_icons_texture()
{
    std::string path = resources_dir() + "/images/";
    std::vector<std::string> filenames;
    for (GLToolbarItem* item : m_items) {
        const std::string& icon_filename = item->get_icon_filename();
        if (!icon_filename.empty())
            filenames.push_back(path + icon_filename);
    }

    const std::vector<std::string>& icon_borders = m_background_texture.metadata.icon_borders;
    std::vector<std::string> borders;
    for (size_t i = 0; i < icon_borders.size(); i++) {
        
        const std::string& icon_border = icon_borders.at(i);
        if (!icon_border.empty())
            borders.push_back(path + icon_border);
    }


    std::vector<std::pair<int, bool>> states;
    //1: white only, 2: gray only, 0 : normal
    //true/false: apply background or not
    if (m_type == Normal) {
        states.push_back({ 1, false }); // Normal
        states.push_back({ 0, true }); // Pressed
        states.push_back({ 2, false }); // Disabled
        states.push_back({ 0, false }); // Hover
        states.push_back({ 0, true });    // HoverPressed
        states.push_back({ 2, false }); // HoverDisabled
        states.push_back({ 0, true });    // HighlightedShown
        states.push_back({ 2, false }); // HighlightedHidden
    }
    else {
        states.push_back({ 1, false }); // Normal
        states.push_back({ 0, true });  // Pressed
        states.push_back({ 2, false }); // Disabled
        states.push_back({ 0, false }); // Hover
        states.push_back({ 1, true });  // HoverPressed
        states.push_back({ 2, false }); // HoverDisabled
        states.push_back({ 0, false }); // HighlightedShown
        states.push_back({ 1, false }); // HighlightedHidden
    }

    unsigned int sprite_size_px = (unsigned int)(m_layout.icons_size * m_layout.scale);
//    // force even size
//    if (sprite_size_px % 2 != 0)
//        sprite_size_px += 1;


    bool res;
    if (!borders.empty() || m_name == "Main") {
        // Toolbar feedback uses the original colored glyph over a rounded surface.
        if (m_name == "Main") {
            states[GLToolbarItem::Hover] = {3, false};
            states[GLToolbarItem::Pressed] = {4, false};
            states[GLToolbarItem::HoverPressed] = {5, false};
        }
        // The Prepare SVGs have a 40px artboard. Trim their transparent
        // margins so the glyphs keep their size inside the new 32px buttons.
        const float viewport = m_name == "Main" && m_layout.limit_width >= 0.0f ? Main_Icons_Size : 0.0f;
        const wxColour disabled = m_name == "Main"
            ? (wxGetApp().dark_mode() ? wxColour(124, 135, 148) : wxColour(145, 153, 166)) : wxColour();
        res = m_icons_texture.load_from_svg_files_as_sprites_array(
            filenames, borders, states, sprite_size_px, false, wxColour(), disabled, viewport);
    } else {
        res = m_icons_texture.load_from_svg_files_as_sprites_array(filenames, states, sprite_size_px, false);
    }

    if (res)
        m_icons_texture_dirty = false;

    return res;
}

bool GLToolbar::update_items_visibility()
{
    bool ret = false;

    for (GLToolbarItem* item : m_items) {
        ret |= item->update_visibility();
    }

    if (ret)
        m_layout.dirty = true;

    // updates separators visibility to avoid having two of them consecutive
    bool any_item_visible = false;
    for (GLToolbarItem* item : m_items) {
        if (!item->is_separator())
            any_item_visible |= item->is_visible();
        else {
            item->set_visible(any_item_visible);
            any_item_visible = false;
        }
    }

    return ret;
}

bool GLToolbar::update_items_enabled_state()
{
    bool ret = false;

    for (int i = 0; i < (int)m_items.size(); ++i)
    {
        GLToolbarItem* item = m_items[i];
        ret |= item->update_enabled_state();
        if (item->is_enabled() && (m_pressed_toggable_id != -1) && (m_pressed_toggable_id != i))
        {
            if(wxGetApp().easy_mode()) {
                if(!item->is_always_enable()) {
                    ret = true;
                    item->set_state(GLToolbarItem::Disabled);
                }
            }
            else
            {
                ret = true;
                item->set_state(GLToolbarItem::Disabled);
            }

        }
    }

    if (ret)
        m_layout.dirty = true;

    return ret;
}

//BBS: GUI refactor: GLToolbar
int GLToolbar::generate_button_text_textures(wxFont& font)
{
    int ret = 0;

    for (int i = 0; i < (int)m_items.size(); ++i)
    {
        GLToolbarItem* item = m_items[i];

        if (item->is_action_with_text())
        {
            ret |= item->generate_texture(font);

            // 回填宽高比（很关键！否则 scaled_text_size = 0）
            const int w = item->m_data.text_texture.m_original_width;
            const int h = item->m_data.text_texture.m_original_height;
            if (w > 0 && h > 0) {
                item->m_data.extra_size_ratio = float(w) / float(h);
            } else {
                // 兜底，给个可见的缺省值（比如 3:1）
                item->m_data.extra_size_ratio = 3.0f;
            }
        }

        if (item->is_action_with_text_image())
        {
            ret |= item->generate_texture(font);
        }
    }

    return ret;
}

int GLToolbar::generate_image_textures()
{
    int ret = 0;
    for (int i = 0; i < (int)m_items.size(); ++i)
    {
        GLToolbarItem* item = m_items[i];
        if (item->is_action_with_text_image()) {
            ret |= item->generate_image_texture();
        }
    }
    return ret;
}

//BBS: GUI refactor: GLToolbar
float GLToolbar::get_scaled_icon_size()
{
    return m_layout.icons_size * m_layout.scale; }

void GLToolbar::layout_prepare_page(float available, float arrow_lane)
{
    const float border = m_layout.border * m_layout.scale;
    const float content = get_width() - 2.0f * border;
    PrepareToolbarPage page;
    if (content <= available) {
        page.width = std::max(0.0f, content);
    } else {
        // The Prepare tools are square. Include visible dividers in their offsets
        // without treating a divider as a tool at the beginning or end of a page.
        const float icon = get_scaled_icon_size();
        const float gap = m_layout.gap_size * m_layout.scale;
        const float separator = m_layout.separator_size * m_layout.scale;
        std::vector<float> starts;
        starts.reserve(m_items.size());
        float x = 0.0f;
        for (const auto* item : m_items) {
            if (!item->is_visible())
                continue;
            if (!item->is_separator())
                starts.push_back(x);
            x += (item->is_separator() ? separator : icon) + gap;
        }
        page = prepare_toolbar_page(starts, icon, available, arrow_lane, m_page_index);
    }
    m_page_index = page.index;
    m_page_count = page.count;
    // The canvas already supplies the horizontal padding. Use exactly the same
    // bounds for rendering, hover and mouse actions on the current page.
    set_scroll(-border - page.offset);
    set_limit_width(page.width);
}

void GLToolbar::change_page(int delta)
{
    m_page_index = std::clamp(m_page_index + delta, 0, m_page_count - 1);
}

bool GLToolbar::contains_horizontal_viewport(double x) const
{
    return m_layout.limit_width < 0.0f ||
        (x >= m_layout.left && x < m_layout.left + m_layout.limit_width);
}

void GLToolbar::refresh_horizontal_hover(GLCanvas3D& parent)
{
    update_hover_state_horizontal(parent.get_local_mouse_position(), parent);
}

void GLToolbar::render_group_separators(const GLCanvas3D& parent) const
{
    const Size canvas = parent.get_canvas_size();
    const float scale = parent.get_scale();
    const float icon_size = m_layout.icons_size * m_layout.scale;
    const float gap = m_layout.gap_size * m_layout.scale;
    const float separator = m_layout.separator_size * m_layout.scale;
    const float left = 0.5f * canvas.get_width() + m_layout.left;
    const float right = m_layout.limit_width >= 0.0f ? left + m_layout.limit_width : float(canvas.get_width());
    const float toolbar_top = 0.5f * canvas.get_height() - m_layout.top;
    const bool prepare = parent.get_prepare_toolbar_inset() > 0.0f;
    // Align with the printer actions, independently of rounded tool icon padding.
    const float line_height = (prepare ? PreparePrinterLayout::action_side : 28.0f) * scale;
    const float line_top = toolbar_top + (prepare ? (Prepare_Height * scale - line_height) * 0.5f
                                                  : get_top_border() * m_layout.scale + (icon_size - line_height) * 0.5f);
    // Keep the stroke centered in the padded slot used for paging and hit testing.
    const float line_width = std::min(separator, prepare_separator_line_width(scale));
    const float line_inset = (separator - line_width) * 0.5f;
    const ImU32 color = wxGetApp().dark_mode() ? IM_COL32(61, 71, 84, 128) : IM_COL32(214, 217, 226, 128);
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    float cursor = left + m_layout.border * m_layout.scale + m_layout.scroll;
    for (const GLToolbarItem* item : m_items) {
        if (!item->is_visible())
            continue;
        if (item->is_separator()) {
            if (cursor >= left && cursor + separator <= right) {
                const float x = cursor + line_inset;
                draw->AddRectFilled(ImVec2(x, line_top), ImVec2(x + line_width, line_top + line_height), color);
            }
            cursor += separator + gap;
        } else {
            cursor += icon_size + gap;
        }
    }
}

Vec2f GLToolbar::get_separator_position(int separator_idx)
{ 
    if (separator_idx < 0) 
        return Vec2f(FLT_MAX, FLT_MAX);
    
    const float icons_size_x   = m_layout.icons_size * m_layout.scale;
    const float icons_size_y   = m_layout.icons_size * m_layout.scale;
    const float separator_size = m_layout.separator_size * m_layout.scale;
    const float gap_size       = m_layout.gap_size * m_layout.scale;
    const float border_w       = m_layout.border * m_layout.scale;
    const float border_h       = get_top_border() * m_layout.scale;

    const float separator_stride = separator_size + gap_size;
    const float icon_stride      = icons_size_x + gap_size;

    float left  = m_layout.left + m_layout.scroll;
    float top   = m_layout.top;
    
    /*if (type == GLToolbarItem::SeparatorLine)
        right = left + width * 0.5;*/

    left += border_w;
    top -= border_h;

    int idx = -1;
    for (size_t i = 0; i < m_items.size(); i++) {
        const GLToolbarItem* item = m_items.at(i);
        if (!item->is_visible())
            continue;

        if (item->is_separator() && left - gap_size > m_layout.left) {
            idx++;
            if (idx == separator_idx) {
                return Vec2f(left - gap_size, top);
            }
        }

        if (item->is_separator())
            left += separator_stride;
        else {
            left += icon_stride;
            // BBS: GUI refactor: GLToolbar
            /*if (item->is_action_with_text())
                left += icons_size * item->get_extra_size_ratio();*/
        }
    }

    return Vec2f(FLT_MAX, FLT_MAX); 
}

/* Vec2f GLToolbar::get_item_position(const std::string& name)
{
    if (name.empty())
        return Vec2f(FLT_MAX, FLT_MAX);

    const float icons_size_x   = m_layout.icons_size * m_layout.scale;
    const float icons_size_y   = m_layout.icons_size * m_layout.scale;
    const float separator_size = m_layout.separator_size * m_layout.scale;
    const float gap_size       = m_layout.gap_size * m_layout.scale;
    const float border_w       = m_layout.border * m_layout.scale;
    const float border_h       = m_layout.border * m_layout.scale;

    const float separator_stride = separator_size + gap_size;
    const float icon_stride      = icons_size_x + gap_size;

    float left = m_layout.left + m_layout.scroll;
    float top  = m_layout.top;

    left += border_w;
    top += border_h;

    for (size_t i = 0; i < m_items.size(); i++) {
        const GLToolbarItem* item = m_items.at(i);
        if (!item->is_visible())
            continue;

        if (item->is_separator())
            left += separator_stride;
        else {
            if (item->get_name() == name) {
                return Vec2f(left, top);
            } else {
                left += icon_stride;
            }
        }
    }

    return Vec2f(FLT_MAX, FLT_MAX);
}*/

Vec2f GLToolbar::get_item_position_from_top_left(const GLCanvas3D& parent, const std::string& name)
{
    if (name.empty())
        return Vec2f(FLT_MAX, FLT_MAX);
    
    float top  = m_layout.top;
    const float border_h = get_top_border() * m_layout.scale;
    top += border_h;

    const Size cnv_size = parent.get_canvas_size();

    for (size_t i = 0; i < m_items.size(); i++) {
        const GLToolbarItem* item = m_items.at(i);
        if (item->get_name() == name) {
            #ifdef __APPLE__
            float scale = parent.get_scale();
            return Vec2f((item->render_left_pos + 1.0f) * 0.5f * (float) cnv_size.get_width() / scale, 
                (top - 0.5f * (float) cnv_size.get_height())/scale);
            #else
            return Vec2f((item->render_left_pos + 1.0f) * 0.5f * (float) cnv_size.get_width(), 
                top - 0.5f * (float) cnv_size.get_height());
            #endif
        }
    }

    return Vec2f(FLT_MAX, FLT_MAX);
}

void GLToolbar::on_set_virtual_item(const std::string& item_name) 
{
    if (item_name.empty()) {
        m_pressed_toggable_id = -1;
        GLToolbarItem* virtual_clone_item = get_item("virtual-clone-item");
        if (virtual_clone_item) {
            virtual_clone_item->set_state(GLToolbarItem::Normal);
        }

        GLToolbarItem* virtual_fillbed_item = get_item("virtual-fill-bed-item");
        if (virtual_fillbed_item) {
            virtual_fillbed_item->set_state(GLToolbarItem::Normal);
        }

        return;
    }

    int item_id           = get_item_id(item_name);
    if (item_id >= 0) {
        m_pressed_toggable_id = item_id;
        GLToolbarItem* item   = m_items[item_id];
        item->set_state(GLToolbarItem::Pressed);
    }
}

GLToolbar::Layout GLToolbar::get_layout()
{
    return m_layout;
}

} // namespace GUI
} // namespace Slic3r
