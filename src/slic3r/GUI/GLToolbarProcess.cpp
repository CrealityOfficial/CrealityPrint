#include "libslic3r/Point.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/Utils.hpp"
#include <glad/gl.h>

#include "GLToolbarProcess.h"
#include "imgui/control_feedback.h"
#include "GUI.hpp"
#include "GUI_Colors.hpp"
#include <memory>
#include "nanosvg/nanosvg.h"
#include "nanosvg/nanosvgrast.h"

#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "ParamsPanel.hpp"
#include <cmath>
#include <algorithm>

#include <wx/event.h>
#include <wx/bitmap.h>
#include <wx/dcmemory.h>
#include <wx/settings.h>
#include <wx/glcanvas.h>

namespace Slic3r {
namespace GUI {
namespace ProcessBar {

    void GLToolbar::set_enabled(bool enable)
    {
        m_enabled = enable;
        if (!enable)
            m_mouse_capture.reset();
    }

	const GLToolbarItem::ActionCallback GLToolbarItem::Default_Action_Callback = []() {};
	const GLToolbarItem::VisibilityCallback GLToolbarItem::Default_Visibility_Callback = []()->bool { return true; };
	const GLToolbarItem::EnablingCallback GLToolbarItem::Default_Enabling_Callback = []()->bool { return true; };
	const GLToolbarItem::RenderCallback GLToolbarItem::Default_Render_Callback = [](float, float, float, float) {};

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
		}
		else {
			result = m_data.image_texture.load_from_raw_data(m_data.image_data, m_data.image_width, m_data.image_height);
		}
		if (!result)
			ret = -1;

		return ret;
	}

    static GLTexture::Quad_UVs process_icon_uvs(unsigned int width, unsigned int height, unsigned int row, unsigned int state)
    {
        assert(width > 0 && height > 0);
        // Each tile starts after a one-pixel gutter on both axes.
        constexpr int states = GLToolbarItem::Num_States + GLToolbarItem::Num_Rendered_Highlight_States;
        const float stride = float(width - 1) / states;
        const float left = (1.f + state * stride) / width;
        const float right = (state + 1) * stride / width;
        const float top = (1.f + row * stride) / height;
        const float bottom = (row + 1) * stride / height;
        GLTexture::Quad_UVs uvs;
        uvs.left_top = {left, top};
        uvs.left_bottom = {left, bottom};
        uvs.right_bottom = {right, bottom};
        uvs.right_top = {right, top};
        return uvs;
    }

	void GLToolbarItem::render(unsigned int tex_id, float left, float right, float bottom, float top, unsigned int tex_width, unsigned int tex_height, unsigned int /*icon_size*/) const
	{
        // Hovering an already selected page retains the solid green tab.
        const unsigned int state = m_highlight_state != NotHighlighted ? Num_States + m_highlight_state
                                                                       : is_pressed() ? Pressed : m_state;
        GLTexture::render_sub_texture(tex_id, left, right, bottom, top, process_icon_uvs(tex_width, tex_height, m_data.sprite_id, state));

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

    namespace {
    // The original 30 DIP buttons used 26-unit SVGs. Centre the current
    // 24-unit artwork at the same scale without changing its paths or tint.
    constexpr float process_icon_viewport = 26.f;

    // Only the left corners are rounded. The right edge meets the sidebar.
    float process_box_distance(float x, float y, float width, float height, float left_radius)
    {
        const float radius = x < width * 0.5f ? left_radius : 0.f;
        const float dx = radius - std::min(x, width - x);
        const float dy = radius - std::min(y, height - y);
        return std::hypot(std::max(0.f, dx), std::max(0.f, dy)) + std::min(0.f, std::max(dx, dy)) - radius;
    }

    float coverage(float distance) { return std::clamp(0.5f - distance, 0.f, 1.f); }

    // GLTexture uses straight-alpha RGBA.
    void blend(unsigned char* pixel, const wxColour& color, float opacity)
    {
        if (opacity <= 0.f)
            return;
        const float background = (1.f - opacity) * (pixel[3] / 255.f);
        const float alpha = opacity + background;
        const unsigned char rgb[] = {color.Red(), color.Green(), color.Blue()};
        for (int c = 0; c < 3; ++c)
            pixel[c] = static_cast<unsigned char>(std::lround((rgb[c] * opacity + pixel[c] * background) / alpha));
        pixel[3] = static_cast<unsigned char>(std::lround(alpha * 255.f));
    }

    // Cache the shadow outside the layout bounds. Changing the visible page
    // count re-rasterizes the corners rather than stretching a fixed image.
    void update_background(GLTexture& texture, int width, int height, int pad, float scale)
    {
        const int w = width + 2 * pad, h = height + 2 * pad;
        if (texture.get_id() && texture.get_width() == w && texture.get_height() == h)
            return;

        const bool dark = wxGetApp().dark_mode();
        const wxColour fill_top = dark ? wxColour("#222830") : LightTheme::color(LightTheme::Role::ProcessToolbarBackground);
        const wxColour border_top(dark ? "#4B5563" : "#C6D2DE");
        const wxColour inset = dark ? *wxWHITE : wxColour(82, 107, 133);
        const auto distance = [=](float x, float y) {
            return process_box_distance(x, y, width, height, 9.f * scale);
        };
        // The CSS shadow blur radius is twice the Gaussian standard deviation.
        const auto blurred = [scale](float d, float blur) {
            return 0.5f * std::erfc(d * std::sqrt(2.f) / (blur * scale));
        };
        std::vector<unsigned char> pixels(w * h * 4, 0);
        for (int row = 0; row < h; ++row) {
            // Both light gradients end at white on the last visible row, excluding shadow padding.
            const float y = row + 0.5f - pad;
            const float t = std::clamp(float(row - pad) / std::max(1, height - 1), 0.f, 1.f);
            const auto row_color = [dark, t](const wxColour& top) {
                if (dark)
                    return top;
                const auto channel = [t](int c) { return std::lround(c + (255 - c) * t); };
                return wxColour(channel(top.Red()), channel(top.Green()), channel(top.Blue()));
            };
            const wxColour fill = row_color(fill_top);
            const wxColour border = row_color(border_top);
            for (int col = 0; col < w; ++col) {
                const float x = col + 0.5f - pad;
                auto* pixel = &pixels[(row * w + col) * 4];
                const float d = distance(x, y);
                const float outer = coverage(d);
                const float inner = coverage(d + scale);
                const float shadow = blurred(-distance(x, y - scale) - scale, 1.f);
                if (dark) {
                    blend(pixel, *wxBLACK, 0.22f * blurred(distance(x, y - 2.f * scale), 5.f));
                    blend(pixel, fill, outer);
                    blend(pixel, inset, 0.14f * inner * shadow);
                    blend(pixel, border, 0.35f * (outer - inner));
                } else {
                    // Draw the opaque rim first so the rounded edge is antialiased only once.
                    blend(pixel, border, outer);
                    blend(pixel, fill, inner);
                    blend(pixel, inset, 0.10f * inner * shadow);
                }
            }
        }
        texture.reset();
        texture.load_from_raw_data(pixels, w, h, false, false);
    }
    } // namespace

    bool GLToolbar::init(const BackgroundTexture::Metadata& background_texture)
    {
        // The actual height and DPI are known only when the toolbar is laid out.
        m_background_texture.metadata = background_texture;
        m_background_texture.texture.reset();
        m_icons_texture_dirty = true;
        return true;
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
		return true;
	}

	bool GLToolbar::del_all_item()
	{
		for (int i = 0; i < m_items.size(); i++) {
			delete m_items[i];
			m_items[i] = nullptr;
		}
		m_items.clear();
		m_layout.dirty = true;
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
    std::string GLToolbar::get_selected_item() {
        std::string name;
		for (GLToolbarItem* item : m_items) {
			if (item->is_hovered()) {
                name = item->get_name();
                break;
			}
		}
        return name;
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
		if (!m_enabled)
			return {};
		std::string tooltip;
		// An item keeps the hover state it had when the toolbar was disabled.
		if (!m_enabled)
			return tooltip;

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
        if (!tooltip.empty()) {
            ImGui::SetTooltip("%s", tooltip.c_str());
            tooltip.clear();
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

	void GLToolbar::render(const GLCanvas3D& parent, GLToolbarItem::EType type)
	{
		if (!m_enabled || m_items.empty())
			return;

		if (m_icons_texture_dirty)
			generate_icons_texture();

		switch (m_layout.type)
		{
		default:
		case Layout::Horizontal: { render_horizontal(parent, type); break; }
		case Layout::Vertical: { render_vertical(parent); break; }
		}
	}

	bool GLToolbar::on_mouse(wxMouseEvent& evt, GLCanvas3D& parent)
	{
        auto* plater = wxGetApp().plater();
        if (!m_enabled || !plater || plater->is_sidebar_collapsed() || plater->get_current_canvas3D() != &parent)
            return false;

		const Vec2d mouse_pos((double)evt.GetX(), (double)evt.GetY());
		bool processed = false;

		// mouse anywhere
		if (!evt.Dragging() && !evt.Leaving() && !evt.Entering() && m_mouse_capture.parent != nullptr) {
			if (m_mouse_capture.any() && (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())) {
				// prevents loosing selection into the scene if mouse down was done inside the toolbar and mouse up was down outside it,
				// as when switching between views
				m_mouse_capture.reset();
				update_hover_state(mouse_pos, parent);
				parent.set_as_dirty();
				return true;
			}
			m_mouse_capture.reset();
		}

		if (evt.Leaving())
			update_hover_state(Vec2d(-1.0, -1.0), parent);
		else if (evt.Moving() || evt.LeftDown() || evt.LeftDClick())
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
					// mouse is inside an icon
					do_action(GLToolbarItem::Left, item_id, parent, false);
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
			m_layout.width = get_width_horizontal();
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
		float size = 2.0f * m_layout.border;
		for (unsigned int i = 0; i < (unsigned int)m_items.size(); ++i)
		{
			if (!m_items[i]->is_visible())
				continue;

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
			size += ((float)m_items.size() - 1.0f) * m_layout.gap_size;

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
		return (2.0f * m_layout.border + m_layout.icons_size) * m_layout.scale;
	}

	float GLToolbar::get_height_vertical() const
	{
		return get_main_size();
	}

	float GLToolbar::get_main_size() const
	{
		int num_hide_state = 0;
		float size = 2.0f * m_layout.border;
		for (unsigned int i = 0; i < (unsigned int)m_items.size(); ++i)
		{
			if (!m_items[i]->is_visible())
			{
				num_hide_state++;
				continue;
			}

			if (m_items[i]->is_separator())
				size += m_layout.separator_size;
			else
				size += (float)m_layout.icons_size;
		}

		if (m_items.size()-num_hide_state > 1)
			size += ((float)(m_items.size()-num_hide_state) - 1.0f) * m_layout.gap_size;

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
						case GLToolbarItem::Left: { item->do_left_action(); break; }
						case GLToolbarItem::Right: { item->do_right_action(); break; }
						}
					}
					else {
						if (m_type == Radio)
							select_item(item->get_name());
						else
							item->set_state(item->is_hovered() ? GLToolbarItem::HoverPressed : GLToolbarItem::Pressed);

						item->reset_last_action_type();
                        
						// reset others state
						{
                            for (auto& sub : m_items) {
                                if (item != sub) {
                                    sub->set_state(GLToolbarItem::Normal);
								}
							}	
						}
						
						parent.set_as_dirty();
						switch (type)
						{
						default:
						case GLToolbarItem::Left: { item->do_left_action(); break; }
						case GLToolbarItem::Right: { item->do_right_action(); break; }
						}

						if (m_type == Normal && item->get_state() != GLToolbarItem::Disabled) {
							// the item may get disabled during the action, if not, set it back to normal state
							//item->set_state(GLToolbarItem::Normal);
							//parent.render();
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
		case Layout::Horizontal: { update_hover_state_horizontal(mouse_pos, parent); break; }
		case Layout::Vertical: { update_hover_state_vertical(mouse_pos, parent); break; }
		}
	}

	void GLToolbar::update_hover_state_horizontal(const Vec2d& mouse_pos, GLCanvas3D& parent)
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
		float top = m_layout.top - border;

		for (GLToolbarItem* item : m_items) {
			if (!item->is_visible())
				continue;

			if (item->is_separator())
				left += separator_stride;
			else {
				float right = left + icons_size;
				const float bottom = top - icons_size;

				//BBS: GUI refactor: GLToolbar
				if (item->is_action_with_text())
					right += icons_size * item->get_extra_size_ratio();

				const GLToolbarItem::EState state = item->get_state();
				bool inside = (left <= (float)scaled_mouse_pos.x()) &&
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

				left += icon_stride;
				//BBS: GUI refactor: GLToolbar
				if (item->is_action_with_text())
					left += icons_size * item->get_extra_size_ratio();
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
		float top = m_layout.top - border;

		for (GLToolbarItem* item : m_items) {
			if (!item->is_visible())
				continue;

			if (item->is_separator())
				top -= separator_stride;
			else {
				float right = left + icons_size;
				const float bottom = top - icons_size;

				if (item->is_action_with_text_image())
					right += m_layout.text_size * m_layout.scale;

				//BBS: GUI refactor: GLToolbar
				if (item->is_action_with_text())
					right += icons_size * item->get_extra_size_ratio();

				GLToolbarItem::EState state = item->get_state();
				// Adjacent buttons share an edge. Only the next row includes it.
				const bool inside = (left <= (float)scaled_mouse_pos.x()) &&
					((float)scaled_mouse_pos.x() < right) &&
					(bottom < (float)scaled_mouse_pos.y()) &&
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

	GLToolbarItem* GLToolbar::get_item(const std::string& item_name, bool check_enabled)
	{
		if(check_enabled) {
			if (!m_enabled)
				return nullptr;
		}

		for (GLToolbarItem* item : m_items)
		{
			if (item->get_name() == item_name)
			{
				return item;
			}
		}
		return nullptr;
	}

	GLToolbarItem* GLToolbar::get_item(int item_id) 
	{
        if (0 <= item_id && item_id < m_items.size()) 
		{
            return m_items.at(item_id);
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
		case Layout::Horizontal: { return contains_mouse_horizontal(mouse_pos, parent); }
		case Layout::Vertical: { return contains_mouse_vertical(mouse_pos, parent); }
		}
	}

	int GLToolbar::contains_mouse_horizontal(const Vec2d& mouse_pos, const GLCanvas3D& parent) const
	{
		const Size cnv_size = parent.get_canvas_size();
		const Vec2d scaled_mouse_pos((mouse_pos.x() - 0.5 * (double)cnv_size.get_width()), (0.5 * (double)cnv_size.get_height() - mouse_pos.y()));

		const float icons_size = m_layout.icons_size * m_layout.scale;
		const float separator_size = m_layout.separator_size * m_layout.scale;
		const float gap_size = m_layout.gap_size * m_layout.scale;
		const float border = m_layout.border * m_layout.scale;

		float left = m_layout.left + border;
		const float top = m_layout.top - border;

		for (size_t id = 0; id < m_items.size(); ++id) {
			GLToolbarItem* item = m_items[id];

			if (!item->is_visible())
				continue;

			if (item->is_separator()) {
				float right = left + separator_size;
				const float bottom = top - icons_size;

				// mouse inside the separator
				if (left <= (float)scaled_mouse_pos.x() &&
					(float)scaled_mouse_pos.x() <= right &&
					bottom <= (float)scaled_mouse_pos.y() &&
					(float)scaled_mouse_pos.y() <= top)
					return id;

				left = right;
				right += gap_size;

				if (id < m_items.size() - 1) {
					// mouse inside the gap
					if (left <= (float)scaled_mouse_pos.x() &&
						(float)scaled_mouse_pos.x() <= right &&
						bottom <= (float)scaled_mouse_pos.y() &&
						(float)scaled_mouse_pos.y() <= top)
						return -2;
				}

				left = right;
			}
			else {
				float right = left + icons_size;
				const float bottom = top - icons_size;

				//BBS: GUI refactor: GLToolbar
				if (item->is_action_with_text())
					right += icons_size * item->get_extra_size_ratio();

				// mouse inside the icon
				if (left <= (float)scaled_mouse_pos.x() &&
					(float)scaled_mouse_pos.x() <= right &&
					bottom <= (float)scaled_mouse_pos.y() &&
					(float)scaled_mouse_pos.y() <= top)
					return id;

				left = right;
				right += gap_size;

				if (id < m_items.size() - 1) {
					// mouse inside the gap
					if (left <= (float)scaled_mouse_pos.x() &&
						(float)scaled_mouse_pos.x() <= right &&
						bottom <= (float)scaled_mouse_pos.y() &&
						(float)scaled_mouse_pos.y() <= top)
						return -2;
				}

				left = right;
			}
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
					(float)scaled_mouse_pos.x() < right &&
					bottom < (float)scaled_mouse_pos.y() &&
					(float)scaled_mouse_pos.y() <= top)
					return id;

				top = bottom;
				bottom -= gap_size;

				if (id < m_items.size() - 1) {
					// mouse inside the gap
					if (left <= (float)scaled_mouse_pos.x() &&
						(float)scaled_mouse_pos.x() < right &&
						bottom < (float)scaled_mouse_pos.y() &&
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
					(float)scaled_mouse_pos.x() < right &&
					bottom < (float)scaled_mouse_pos.y() &&
					(float)scaled_mouse_pos.y() <= top)
					return id;

				top = bottom;
				bottom -= gap_size;

				if (id < m_items.size() - 1) {
					// mouse inside the gap
					if (left <= (float)scaled_mouse_pos.x() &&
						(float)scaled_mouse_pos.x() < right &&
						bottom < (float)scaled_mouse_pos.y() &&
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
        const unsigned int tex_id     = m_background_texture.texture.get_id();
		GLTexture::render_texture(tex_id, left, right, bottom, top);
	}
#if 0
	{		
		const unsigned int tex_id = m_background_texture.texture.get_id();
		const float tex_width = (float)m_background_texture.texture.get_width();
		const float tex_height = (float)m_background_texture.texture.get_height();
		if (tex_id != 0 && tex_width > 0.0f && tex_height > 0.0f) {
			const float inv_tex_width = 1.0f / tex_width;
			const float inv_tex_height = 1.0f / tex_height;

			const float internal_left = left + border_w;
			const float internal_right = right - border_w;
			const float internal_top = top - border_h;
			const float internal_bottom = bottom + border_w;

			const float left_uv = 0.0f;
			const float right_uv = 1.0f;
			const float top_uv = 1.0f;
			const float bottom_uv = 0.0f;

			const float internal_left_uv = (float)m_background_texture.metadata.left * inv_tex_width;
			const float internal_right_uv = 1.0f - (float)m_background_texture.metadata.right * inv_tex_width;
			const float internal_top_uv = 1.0f - (float)m_background_texture.metadata.top * inv_tex_height;
			const float internal_bottom_uv = (float)m_background_texture.metadata.bottom * inv_tex_height;

			// top-left corner
			if (m_layout.horizontal_orientation == Layout::HO_Left || m_layout.vertical_orientation == Layout::VO_Top)
				GLTexture::render_sub_texture(tex_id, left, internal_left, internal_top, top, { { 0, internal_bottom_uv }, { internal_right_uv, internal_bottom_uv }, { internal_right_uv, internal_top_uv }, { internal_left_uv, internal_top_uv } });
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
#endif

	void GLToolbar::render_arrow(const GLCanvas3D& parent, GLToolbarItem* highlighted_item)
	{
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

		float left = m_layout.left;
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
			float internal_bottom = internal_top - (internal_right - internal_left) * arrow_sides_ratio;

			const float left_uv = 0.0f;
			const float right_uv = 1.0f;
			const float top_uv = 1.0f;
			const float bottom_uv = 0.0f;

			GLTexture::render_sub_texture(tex_id, internal_left, internal_right, internal_bottom, internal_top, { { left_uv, top_uv }, { right_uv, top_uv }, { right_uv, bottom_uv }, { left_uv, bottom_uv } });
		}
	}

	void GLToolbar::render_horizontal(const GLCanvas3D& parent, GLToolbarItem::EType type)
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
		const float separator_size = 2.0f * m_layout.separator_size * m_layout.scale * inv_cnv_w;
		const float gap_size = 2.0f * m_layout.gap_size * m_layout.scale * inv_cnv_w;
		const float border_w = 2.0f * m_layout.border * m_layout.scale * inv_cnv_w;
		const float border_h = 2.0f * m_layout.border * m_layout.scale * inv_cnv_h;
		const float width = 2.0f * get_width() * inv_cnv_w;
		const float height = 2.0f * get_height() * inv_cnv_h;

		const float separator_stride = separator_size + gap_size;
		const float icon_stride = icons_size_x + gap_size;

		float left = 2.0f * m_layout.left * inv_cnv_w;
		float top = 2.0f * m_layout.top * inv_cnv_h;
		float right = left + width;
		if (type == GLToolbarItem::SeparatorLine)
			right = left + width * 0.5;
		const float bottom = top - height;

		render_background(left, top, m_horizontal_expand ? 1.0 : right, bottom, border_w, border_h);

		left += border_w;
		top -= border_h;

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
					item->render(tex_id, left, left + icons_size_x, top - icons_size_y, top, (unsigned int)tex_width, (unsigned int)tex_height, (unsigned int)(m_layout.icons_size * m_layout.scale));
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

	void GLToolbar::render_vertical(const GLCanvas3D& parent)
	{
		const Size cnv_size = parent.get_canvas_size();
		const float cnv_w = (float)cnv_size.get_width();
		const float cnv_h = (float)cnv_size.get_height();

		if (cnv_w == 0 || cnv_h == 0)
			return;

        // The canvas may extend under the rounded sidebar. At fractional DPI
        // the visible GL viewport can end a couple of pixels before the card.
        // Draw up to the same card edge as the collapse handle, keeping mouse
        // coordinates relative to the original canvas.
        int viewport_width = cnv_size.get_width();
        ScopeGuard restore_viewport;
#ifdef __WXMSW__
        auto* plater = wxGetApp().plater();
        const auto* canvas = parent.get_wxglcanvas();
        if (canvas && plater->get_sidebar_docking_state() == Sidebar::Right && !plater->is_sidebar_collapsed()) {
            const float scale = cnv_size.get_scale_factor();
            const int drawable_width = int(std::lround(canvas->GetSize().x * scale));
            const int edge = int(std::lround(plater->get_prepare_toolbar_edges(*canvas).second * scale));
            if (edge > viewport_width && edge <= drawable_width) {
                GLint previous[4];
                glsafe(::glGetIntegerv(GL_VIEWPORT, previous));
                viewport_width = edge;
                glsafe(::glViewport(0, 0, viewport_width, cnv_size.get_height()));
                restore_viewport = ScopeGuard([previous] {
                    glsafe(::glViewport(previous[0], previous[1], previous[2], previous[3]));
                });
                m_layout.left = edge - 0.5f * cnv_w - get_width();
            }
        }
#endif
        const float inv_cnv_w = 1.0f / viewport_width;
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

        float left = 2.0f * (m_layout.left + 0.5f * cnv_w) * inv_cnv_w - 1.0f;
		float top = 2.0f * m_layout.top * inv_cnv_h;
		const float right = left + width;
		const float bottom = top - height;

        // The halo is visual only. Keep it out of hit testing and sidebar alignment.
        const int pad = int(std::ceil(10.f * m_layout.scale));
        update_background(m_background_texture.texture, std::lround(get_width()), std::lround(get_height()), pad, m_layout.scale);
        const float pad_x = 2.f * pad * inv_cnv_w, pad_y = 2.f * pad * inv_cnv_h;
        render_background(left - pad_x, top + pad_y, right + pad_x, bottom - pad_y, border_w, border_h);

		left += border_w;
		top -= border_h;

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
                    // Changing the page can reset its hover state during the mouse-down callback.
                    // Use this toolbar's capture to distinguish a held tab from persistent selection.
                    if (m_mouse_capture.left && item->is_pressed() && !item->is_left_toggable() &&
                        !item->is_right_toggable() && item->get_highlight() == GLToolbarItem::NotHighlighted) {
                        const auto uvs = process_icon_uvs(tex_width, tex_height, item->m_data.sprite_id, GLToolbarItem::HoverPressed);
                        GLTexture::render_sub_texture(tex_id, left, left + icons_size_x, top - icons_size_y, top, uvs);
                    } else {
                        item->render(tex_id, left, left + icons_size_x, top - icons_size_y, top,
                                     tex_width, tex_height, (unsigned int)(m_layout.icons_size * m_layout.scale));
                    }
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
        // Preserve the existing sprite layout, including the one-pixel UV gutter.
        // The highlight and the hit target fill the cell.
        const int cell = std::lround(m_layout.icons_size * m_layout.scale);
        const int stride = cell + 1;
        constexpr int states = GLToolbarItem::Num_States + GLToolbarItem::Num_Rendered_Highlight_States;
        const int width = states * stride + 1;
        const int height = static_cast<int>(m_items.size()) * stride + 1;
        if (cell <= 0)
            return false;

        const bool dark = wxGetApp().dark_mode();
        const wxColour selected("#1FCA63");
        const wxColour normal = LightTheme::color(LightTheme::Role::ProcessToolbarIcon);
        const wxColour disabled = dark ? wxColour(124, 135, 148) : wxColour(145, 153, 166);
        std::vector<unsigned char> atlas(width * height * 4, 0);
        std::vector<unsigned char> glyph(cell * cell * 4);
        std::unique_ptr<NSVGrasterizer, decltype(&nsvgDeleteRasterizer)> raster(nsvgCreateRasterizer(), nsvgDeleteRasterizer);
        if (!raster)
            return false;

        for (const auto* item : m_items) {
            if (item->is_separator() || item->get_icon_filename().empty())
                continue;
            const std::string filename = resources_dir() + "/images/" + item->get_icon_filename();
            std::unique_ptr<NSVGimage, decltype(&nsvgDelete)> svg(nsvgParseFromFile(filename.c_str(), "px", 96.f), nsvgDelete);
            if (!svg || svg->width <= 0.f || svg->height <= 0.f || item->m_data.sprite_id >= m_items.size())
                continue;
            const float factor = cell / std::max({process_icon_viewport, svg->width, svg->height});
            nsvgRasterize(raster.get(), svg.get(), (cell - svg->width * factor) * 0.5f, (cell - svg->height * factor) * 0.5f,
                          factor, glyph.data(), cell, cell, cell * 4);

            // Modified pages retain their amber ink in both themes.
            const bool modified = item->get_icon_filename().find("_modified.svg") != std::string::npos;
            const bool tint = !dark && !modified;
            const int row = 1 + item->m_data.sprite_id * stride;
            for (int y = 0; y < cell; ++y) {
                for (int x = 0; x < cell; ++x) {
                    auto* pixel = &atlas[((row + y) * width + x + 1) * 4];
                    const auto* ink = &glyph[(y * cell + x) * 4];
                    const float alpha = ink[3] / 255.f;
                    const wxColour original(ink[0], ink[1], ink[2]);
                    const wxColour& color = tint ? normal : original;
                    const auto tile = [&](int state) { return pixel + state * stride * 4; };

                    blend(tile(GLToolbarItem::Normal), color, alpha);
                    blend(tile(GLToolbarItem::Disabled), disabled, 0.5f * alpha);
                    auto* hover = tile(GLToolbarItem::Hover);
                    const float cell_mask = coverage(process_box_distance(x + 0.5f, y + 0.5f, cell, cell, 6.f * m_layout.scale));
                    blend(hover, dark ? *wxWHITE : *wxBLACK, cell_mask * ControlFeedback::hover(dark).alpha / 255.f);
                    blend(hover, color, alpha);

                    auto* pressed = tile(GLToolbarItem::HoverPressed);
                    blend(pressed, selected, cell_mask * ControlFeedback::press(dark).alpha / 255.f);
                    blend(pressed, color, alpha);

                    auto* active = tile(GLToolbarItem::Pressed);
                    blend(active, selected, cell_mask);
                    blend(active, modified ? original : *wxWHITE, alpha);
                    std::copy_n(tile(GLToolbarItem::Disabled), 4, tile(GLToolbarItem::HoverDisabled));
                    std::copy_n(hover, 4, tile(GLToolbarItem::Num_States + GLToolbarItem::HighlightedShown));
                    std::copy_n(tile(m_type == Normal ? GLToolbarItem::Disabled : GLToolbarItem::Normal), 4,
                                tile(GLToolbarItem::Num_States + GLToolbarItem::HighlightedHidden));
                }
            }
        }
        m_icons_texture.reset();
        m_icons_texture_dirty = !m_icons_texture.load_from_raw_data(atlas, width, height, false, false);
        return !m_icons_texture_dirty;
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
				ret = true;
				item->set_state(GLToolbarItem::Disabled);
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
		return m_layout.icons_size * m_layout.scale;
	}

	void GLToolbar::reset_all_items_state_to_normal()
	{
		for (GLToolbarItem* item : m_items) 
		{
			item->set_state(GLToolbarItem::Normal);
		}
	}

		void GLToolbar::on_params_panel_tab_changed(Slic3r::GUI::Tab* cur_tab)
	{
		if(!cur_tab)
			return;

		// if the current tab is a "Slic3r::GUI::TabPrintPart", hide the Support item,
        // because TabPrintPart NOT have a "Support" page
		Slic3r::GUI::TabPrintPart* partTab = dynamic_cast<Slic3r::GUI::TabPrintPart *> (cur_tab);
        if (partTab != nullptr)
        {
            ProcessBar::GLToolbarItem* support_item = get_item("Support", false);
            if (support_item) {
                support_item->set_visible(false);
			}
            ProcessBar::GLToolbarItem* multi_item = get_item("Multimaterial", false);
            if (multi_item) {
                multi_item->set_visible(true);
            }
        }

		 Slic3r::GUI::TabPrintLayer* layerTab = dynamic_cast<Slic3r::GUI::TabPrintLayer*>(cur_tab);
        if (layerTab != nullptr) {
            ProcessBar::GLToolbarItem* support_item = get_item("Support", false);
            if (support_item) {
                support_item->set_visible(false);
            }

			ProcessBar::GLToolbarItem* multi_item = get_item("Multimaterial", false);
            if (multi_item) {
                multi_item->set_visible(false);
            }
        }


		if (layerTab == nullptr && partTab == nullptr)
		{
            ProcessBar::GLToolbarItem* support_item = get_item("Support", false);
            if (support_item) {
                support_item->set_visible(true);
            }
            ProcessBar::GLToolbarItem* multi_item = get_item("Multimaterial", false);
            if (multi_item) {
                multi_item->set_visible(true);
            }
		}
		set_layout_dirty();

	}

	std::string GLToolbar::get_process_toolbar_item_icon_file(std::string item_name, bool is_dark, bool is_modified)
    {
        std::string result("process_");
        if (item_name == "Frequent") {
            result += "frequent";
        } else if (item_name == "Quality") {
            result += "quality";
        } else if (item_name == "Strength") {
            result += "strength";
        } else if (item_name == "Speed") {
            result += "speed";
        } else if (item_name == "Support") {
            result += "support";
        } else if (item_name == "Others") {
            result += "others";
        } else if (item_name == "Multimaterial") {
            result += "multi_material";
        } else {
            return std::string();
		}

        if (is_dark) {
            result += "_dark";
        } else {
            result += "_light";
        }
        if (is_modified) {
            result += "_modified";
        } else {
            result += "_unmodified";
        }

		result += ".svg";

        return result;
    }
    }
} // namespace GUI
} // namespace Slic3r
