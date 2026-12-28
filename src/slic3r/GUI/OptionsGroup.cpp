#include "OptionsGroup.hpp"
#include "libslic3r/NozzlePreset.hpp"
#include "DeferredWindowDestroy.hpp"
#include "ConfigExceptions.hpp"
#include "Plater.hpp"
#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "GUI.hpp"
#include "SidebarLayout.hpp"
#include "OG_CustomCtrl.hpp"
#include "ParameterSwitchTrace.hpp"
#include "MsgDialog.hpp"
#include "format.hpp"
#include "Widgets/StaticLine.hpp"
#include "Widgets/TextInputCtrl.hpp"
#include "Widgets/ButtonPaint.hpp"

#include <utility>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <tuple>
#include <wx/dcbuffer.h>
#ifdef __WXMSW__
#include <wx/msw/dc.h>
#endif
#include <wx/graphics.h>
#include <wx/image.h>
#include <wx/panel.h>
#include <wx/timer.h>
#include <wx/bookctrl.h>
#include <wx/numformatter.h>
#include <wx/scrolwin.h>
#include <wx/weakref.h>
#include <boost/algorithm/string/split.hpp>
#include <boost/algorithm/string/classification.hpp>
#include "libslic3r/Exception.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/AppConfig.hpp"
#include "I18N.hpp"
#include <locale>
#include "../Config/OptionConfig.h"

namespace Slic3r { namespace GUI {

void draw_parameter_chevron(wxDC& dc, const wxWindow& window, wxPoint center, ParameterChevron direction)
{
    const wxSize size = window.FromDIP(wxSize(14, 14));
    if (size.x <= 0 || size.y <= 0)
        return;
    const int dpi_percent = window.FromDIP(100);
#ifdef __WXMSW__
    const double content_scale = 1.0;
#else
    const double content_scale = std::max(1.0, dc.GetContentScaleFactor());
#endif
    const bool dark = wxGetApp().dark_mode();
    const auto key = std::make_tuple(
        size.x, size.y, dpi_percent, int(std::lround(content_scale * 100.0)),
        dark, direction);
    static std::map<decltype(key), wxBitmap> chevron_cache;
    auto found = chevron_cache.find(key);
    if (found == chevron_cache.end()) {
        const int pixel_w = std::max(1, int(std::lround(size.x * content_scale)));
        const int pixel_h = std::max(1, int(std::lround(size.y * content_scale)));
        wxImage image(pixel_w, pixel_h, true);
        if (image.IsOk()) {
            image.InitAlpha();
            std::memset(image.GetAlpha(), 0, size_t(pixel_w) * pixel_h);
            if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::Create(image)}) {
                if (content_scale != 1.0)
                    gc->Scale(content_scale, content_scale);
                const int x = size.x / 2, y = size.y / 2;
                const int rise = window.FromDIP(2), half_width = window.FromDIP(4);
                const wxColour ink = dark ? wxColour("#F2F4F7") : wxColour("#435363");
                const double stroke = 1.25 * dpi_percent / 100.0;
                gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(ink, stroke)));
                wxGraphicsPath path = gc->CreatePath();
                if (direction == ParameterChevron::Right) {
                    path.MoveToPoint(x - rise, y - half_width);
                    path.AddLineToPoint(x + rise, y);
                    path.AddLineToPoint(x - rise, y + half_width);
                } else {
                    const int offset = direction == ParameterChevron::Down ? rise : -rise;
                    path.MoveToPoint(x - half_width, y - offset);
                    path.AddLineToPoint(x, y + offset);
                    path.AddLineToPoint(x + half_width, y - offset);
                }
                gc->StrokePath(path);
            }
            if (chevron_cache.size() >= 32)
                chevron_cache.clear();
            found = chevron_cache.emplace(key, wxBitmap(image, 32, content_scale)).first;
        }
    }
    if (found != chevron_cache.end() && found->second.IsOk())
        dc.DrawBitmap(found->second, center.x - size.x / 2, center.y - size.y / 2, true);
}

// Native focus, enable and snapshot paints can bypass wxEVT_PAINT on MSW.
// Keep the action name for accessibility, but render only the chevron.
class ParameterSectionToggle final : public wxButton
{
public:
    explicit ParameterSectionToggle(wxWindow* parent)
        : wxButton(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, parent->FromDIP(wxSize(28, 24)),
                   wxBU_EXACTFIT | wxBORDER_NONE)
    {
        SetMinSize(FromDIP(wxSize(28, 24)));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetCursor(wxCURSOR_HAND);
#ifdef __WXMSW__
        MakeOwnerDrawn();
#else
        bind_button_paint(*this, [this](wxDC& dc) { paint(dc); });
#endif
        Bind(wxEVT_DPI_CHANGED, [this](wxDPIChangedEvent& event) {
            SetMinSize(FromDIP(wxSize(28, 24)));
            event.Skip();
        });
    }

    void set_collapsed(bool collapsed, const wxString& title)
    {
        m_collapsed = collapsed;
        const wxString name = (collapsed ? _L("Expand") : _L("Collapse")) + " " + title;
        SetName(name);
        SetToolTip(name);
        Refresh(false);
    }

private:
    void paint(wxDC& dc)
    {
        if (!paint_settings_panel_background(dc, *this)) {
            dc.SetBackground(wxBrush(GetParent()->GetBackgroundColour()));
            dc.Clear();
        }
        const wxSize size = GetClientSize();
        draw_parameter_chevron(dc, *this, {size.x / 2 - FromDIP(7), size.y / 2},
                               m_collapsed ? ParameterChevron::Down : ParameterChevron::Up);
    }

#ifdef __WXMSW__
    bool MSWOnDraw(WXDRAWITEMSTRUCT* item) override
    {
        const wxSize size = GetClientSize();
        if (size.x > 0 && size.y > 0) {
            wxDCTemp target(reinterpret_cast<const DRAWITEMSTRUCT*>(item)->hDC, size);
            wxBufferedDC dc(&target, size);
            paint(dc);
        }
        return true;
    }
#endif
    bool m_collapsed = false;
};

class ParameterSectionBody final : public wxPanel
{
public:
    explicit ParameterSectionBody(wxWindow* parent)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxCLIP_CHILDREN),
          m_timer(this)
    {
        SetBackgroundColour(parent->GetBackgroundColour());
        SetSizer(new wxBoxSizer(wxVERTICAL));
        Bind(wxEVT_ERASE_BACKGROUND, [this](wxEraseEvent& event) {
            if (!event.GetDC() || !paint_settings_panel_background(*event.GetDC(), *this))
                event.Skip();
        });
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_started).count();
            const double t = std::min(elapsed / 0.19, 1.0);
            const double ease = t * t * (3.0 - 2.0 * t);
            m_progress = m_start + (m_target - m_start) * ease;
            if (t == 1.0) {
                m_timer.Stop();
                SetMinSize(wxDefaultSize);
                Show(m_target > 0.0);
            } else {
                apply_height();
            }
            layout_page();
        }, m_timer.GetId());
    }

    bool Layout() override
    {
        // Lay out the original controls at their full height inside the clipping window.
        if (auto* content = GetSizer()) {
            content->SetDimension(0, 0, GetClientSize().x, content->GetMinSize().y);
            return true;
        }
        return false;
    }

    void animate(bool expand)
    {
        m_start = m_timer.IsRunning() ? m_progress : (IsShown() ? 1.0 : 0.0);
        m_target = expand ? 1.0 : 0.0;
        m_progress = m_start;
        apply_height();
        Show();
        m_started = std::chrono::steady_clock::now();
        if (!m_timer.Start(16))
            snap(expand);
        layout_page();
    }

    bool is_animating() const { return m_timer.IsRunning(); }

    void fit_editor(TextInputCtrl& input)
    {
        auto fit = [this, editor = wxWeakRef<TextInputCtrl>(&input)] {
            // Fields may already have returned to the shared window pool.
            if (!editor || editor->IsBeingDeleted())
                return;
            auto* group = dynamic_cast<OG_CustomCtrl*>(editor->GetParent());
            if (editor->GetParent() != this && (!group || group->GetParent() != this))
                return;
            const int height = editor->GetContentHeight();
            if (editor->GetMinSize().y == height)
                return;
            editor->SetMinSize(wxSize(-1, height));
            if (group)
                group->recalculate_and_refresh();
            else
                on_content_size_changed();
        };
        // A resize may fire during layout, before native wrapping has settled.
        auto schedule = [this, fit] {
            if (m_fit_pending)
                return;
            m_fit_pending = true;
            CallAfter([this, fit] {
                m_fit_pending = false;
                fit();
            });
        };
        auto* text = input.text_ctrl;
        text->Bind(wxEVT_TEXT, [this, fit, schedule](wxCommandEvent& e) {
            e.Skip();
            // Update a visible preset editor before the next paint. Background
            // preset loads and the process sidebar still coalesce layout work.
            if (preset_parameter_surface(this) && !IsFrozen() && IsShownOnScreen())
                fit();
            else
                schedule();
        }, text->GetId());
        text->Bind(wxEVT_SIZE, [schedule](wxSizeEvent& e) {
            e.Skip();
            schedule();
        }, text->GetId());
        schedule();
    }

    void on_content_size_changed()
    {
        // Layout() only sizes the children. The page owns the clipping window's height.
        InvalidateBestSize();
        if (is_animating())
            apply_height();
        if (IsShown())
            layout_page();
    }

    void add_process_bottom_spacing()
    {
        if (!in_process_parameter_list(this))
            return;

        // Keep the spacing inside the animated body so it disappears on collapse.
        auto* content = GetSizer();
        auto* last = content->GetItem(content->GetItemCount() - 1);
        auto* spacer = content->AddSpacer(0);
        const auto rescale = [this, last, spacer] {
            const int gap = FromDIP(settings_process_row_gap_dip);
            const int row_bottom = dynamic_cast<OG_CustomCtrl*>(last->GetWindow()) ? gap - gap / 2 : 0;
            // attach_page_group supplies a physical inset on both adjacent groups.
            const int padding = 2 * settings_process_group_inset_px + row_bottom + last->GetBorder();
            spacer->SetMinSize(0, std::max(0, FromDIP(settings_process_section_gap_dip) - padding));
        };
        rescale();
        Bind(wxEVT_DPI_CHANGED, [rescale](wxDPIChangedEvent& event) {
            rescale();
            event.Skip();
        });
    }

    void snap(bool expand)
    {
        m_timer.Stop();
        SetMinSize(wxDefaultSize);
        Show(expand);
    }

private:
    void apply_height()
    {
        SetMinSize(wxSize(-1, int(std::lround(GetSizer()->GetMinSize().y * m_progress))));
    }

    void layout_page()
    {
        for (auto* parent = GetParent(); parent && !parent->IsTopLevel(); parent = parent->GetParent()) {
            parent->InvalidateBestSize();
            parent->Layout();
            if (auto* scroll = dynamic_cast<wxScrolledWindow*>(parent)) {
                scroll->FitInside();
                break;
            }
        }
    }

    wxTimer m_timer;
    bool m_fit_pending = false;
    std::chrono::steady_clock::time_point m_started;
    double m_start = 0.0;
    double m_target = 0.0;
    double m_progress = 0.0;
};

static bool is_process_variant_input(const std::string& opt_key)
{
    return print_options_with_variant.count(opt_key) != 0 &&
           opt_key != "print_extruder_id" &&
           opt_key != "print_extruder_variant" && opt_key != "print_nozzle_types" &&
           opt_key != "print_nozzle_variant";
}

	// BBS: new layout
	constexpr int titleWidth = 20;

const t_field& OptionsGroup::build_field(const Option& opt) {
    return build_field(opt.opt_id, opt.opt);
}
const t_field& OptionsGroup::build_field(const t_config_option_key& id) {
	const ConfigOptionDef& opt = m_options.at(id).opt;
    return build_field(id, opt);
}

const t_field& OptionsGroup::build_field(const t_config_option_key& id, const ConfigOptionDef& opt) {
    // Check the gui_type field first, fall through 
    // is the normal type.
    switch (opt.gui_type) {
    case ConfigOptionDef::GUIType::select_open:
        m_fields.emplace(id, Choice::Create<Choice>(this->ctrl_parent(), opt, id));
        break;
    case ConfigOptionDef::GUIType::color:
        m_fields.emplace(id, ColourPicker::Create<ColourPicker>(this->ctrl_parent(), opt, id));
        break;
    case ConfigOptionDef::GUIType::f_enum_open:
    case ConfigOptionDef::GUIType::i_enum_open:
        m_fields.emplace(id, Choice::Create<Choice>(this->ctrl_parent(), opt, id));
        break;
    case ConfigOptionDef::GUIType::slider:
        m_fields.emplace(id, SliderCtrl::Create<SliderCtrl>(this->ctrl_parent(), opt, id));
        break;
    case ConfigOptionDef::GUIType::legend: // StaticText
        m_fields.emplace(id, StaticText::Create<StaticText>(this->ctrl_parent(), opt, id));
        break;
    case ConfigOptionDef::GUIType::one_string:
        m_fields.emplace(id, TextCtrl::Create<TextCtrl>(this->ctrl_parent(), opt, id));
        break;
    case ConfigOptionDef::GUIType::multi_variant:
        m_fields.emplace(id, MultiVariantField::Create<MultiVariantField>(this->ctrl_parent(), opt, id));
        break;
    default:
        switch (opt.type) {
            case coFloatOrPercent:
            case coFloatsOrPercents:
            case coFloat:
            case coFloats:
			case coPercent:
			case coPercents:
			case coString:
			case coStrings:
                m_fields.emplace(id, TextCtrl::Create<TextCtrl>(this->ctrl_parent(), opt, id));
                break;
			case coBool:
			case coBools:
                m_fields.emplace(id, CheckBox::Create<CheckBox>(this->ctrl_parent(), opt, id));
				break;
			case coInt:
			case coInts:
                m_fields.emplace(id, SpinCtrl::Create<SpinCtrl>(this->ctrl_parent(), opt, id));
				break;
            case coEnum:
            case coEnums:
                m_fields.emplace(id, Choice::Create<Choice>(this->ctrl_parent(), opt, id));
				break;
            case coPoint:
            case coPoints:
                m_fields.emplace(id, PointCtrl::Create<PointCtrl>(this->ctrl_parent(), opt, id));
				break;
            case coNone:   break;
            default:
				throw Slic3r::LogicError("This control doesn't exist till now"); break;
        }
    }
    // Grab a reference to fields for convenience
    const t_field& field = m_fields[id];
	field->m_on_change = [this](const std::string& opt_id, const boost::any& value) {
			//! This function will be called from Field.
			//! Call OptionGroup._on_change(...)
			if (!m_disabled)
				this->on_change_OG(opt_id, value);
	};
    field->m_on_kill_focus = [this](const std::string& opt_id) {
			//! This function will be called from Field.
			if (!m_disabled)
				this->on_kill_focus(opt_id);
	};
    field->m_parent = parent();
    if (m_section_body && opt.multiline && opt.full_width &&
        ((opt.height < 0 && in_process_parameter_list(ctrl_parent())) || preset_parameter_surface(ctrl_parent()))) {
        if (auto* input = dynamic_cast<TextInputCtrl*>(field->getWindow()))
            m_section_body->fit_editor(*input);
    }

    if (edit_custom_gcode && opt.is_code) {
        field->m_fn_edit_value = [this](std::string opt_id) {
            if (!m_disabled)
                this->edit_custom_gcode(opt_id);
        };
        field->set_edit_tooltip(_L("Edit Custom G-code"));
    }

	field->m_back_to_initial_value = [this](std::string opt_id) {
        ScopedPaResetTrace reset_scope(is_pa_reset_key(opt_id));
        ParameterSwitchTrace reset_trace("PAReset.group_initial", this, trace_pa_reset(opt_id) ? 4 : 6);
        reset_trace.note("GATE", " key=", opt_id, " disabled=", m_disabled);
		if (!m_disabled)
			this->back_to_initial_value(opt_id);
        else
            reset_trace.note("BLOCKED", " reason=group_disabled");
	};
	field->m_back_to_sys_value = [this](std::string opt_id) {
        ScopedPaResetTrace reset_scope(is_pa_reset_key(opt_id));
        ParameterSwitchTrace reset_trace("PAReset.group_system", this, trace_pa_reset(opt_id) ? 4 : 6);
        reset_trace.note("GATE", " key=", opt_id, " disabled=", m_disabled);
		if (!this->m_disabled)
			this->back_to_sys_value(opt_id);
        else
            reset_trace.note("BLOCKED", " reason=group_disabled");
    };


    if (id == "filament_start_gcode" || id == "filament_end_gcode") {
        field->getWindow()->SetMinSize(wxSize(-1, opt.height));
        field->getWindow()->SetSize(wxSize(-1, opt.height));
    }


	// assign function objects for callbacks, etc.
    return field;
}

OptionsGroup::OptionsGroup(wxWindow *_parent, const wxString &title, const wxString &icon,
                            bool is_tab_opt /* = false */,
                            column_t extra_clmn /* = nullptr */) :
                m_parent(_parent), title(title), icon(icon),
                m_use_custom_ctrl(is_tab_opt),
				// BBS: new layout
				staticbox(!is_tab_opt), extra_column(extra_clmn)
{
}

wxWindow* OptionsGroup::ctrl_parent() const
{
    if (custom_ctrl && m_use_custom_ctrl_as_parent)
        return custom_ctrl;
    if (m_section_body)
        return m_section_body;
    return staticbox ? stb : m_parent;
}

void OptionsGroup::on_ctrl_size_changed()
{
    wxWindow* parent = custom_ctrl ? custom_ctrl->GetParent() : nullptr;
    if (!parent)
        return;
    parent->Layout();
    parent->Refresh();
    if (m_section_body)
        m_section_body->on_content_size_changed();
    else if (auto* scroll = dynamic_cast<wxScrolledWindow*>(parent))
        scroll->FitInside();
}

bool OptionsGroup::is_legend_line()
{
	if (m_lines.size() == 1) {
		const std::vector<Option>& option_set = m_lines.front().get_options();
		return !option_set.empty() && option_set.front().opt.gui_type == ConfigOptionDef::GUIType::legend;
	}
	return false;
}

void OptionsGroup::set_max_win_width(int max_win_width)
{
    if (custom_ctrl)
        custom_ctrl->set_max_win_width(max_win_width);
}

void OptionsGroup::show_field(const t_config_option_key& opt_key, bool show/* = true*/)
{
    Field* field = get_field(opt_key);
    if (!field) return;
    wxWindow* win = field->getWindow();
    if (!win) return;
    wxSizerItem* win_item = m_grid_sizer->GetItem(win, true);
    if (!win_item) return;

    const size_t cols = (size_t)m_grid_sizer->GetCols();
    const size_t rows = (size_t)m_grid_sizer->GetEffectiveRowsCount();

    auto show_row = [this, show, cols, win_item](wxSizerItem* item, size_t row_shift) {
        // check if item contanes required win
        if (!item->IsWindow() || item != win_item)
            return false;
        // show/hide hole line contanes this window
        for (size_t i = 0; i < cols; ++i)
            m_grid_sizer->Show(row_shift + i, show);
        return true;
    };

    size_t row_shift = 0;
    for (size_t j = 0; j < rows; ++j) {
        for (size_t i = 0; i < cols; ++i) {
            wxSizerItem* item = m_grid_sizer->GetItem(row_shift + i);
            if (!item)
                continue;
            if (item->IsSizer()) {
                for (wxSizerItem* child_item : item->GetSizer()->GetChildren())
                    if (show_row(child_item, row_shift))
                        return;
            }
            else if (show_row(item, row_shift))
                return;
        }
        row_shift += cols;
    }
}

void OptionsGroup::enable_field(const t_config_option_key& opt_key, bool enable)
{
    if (Field* f = get_field(opt_key); f) {
        f->toggle(enable);
    }
}

void OptionsGroup::set_name(const wxString& new_name)
{
	stb->SetLabel(new_name);
}

void OptionsGroup::append_line(const Line& line)
{
	m_lines.emplace_back(line);

	if (line.full_width && (
		line.widget != nullptr ||
		!line.get_extra_widgets().empty())
		)
		return;

	const auto& option_set = line.get_options();
	for (const auto& opt : option_set)
		m_options.emplace(opt.opt_id, opt);

	// add mode value for current line to m_options_mode
    if (!option_set.empty())
        m_options_mode.push_back(option_set[0].opt.mode);
}

//BBS: get line for opt_key
Line* OptionsGroup::get_line(const std::string& opt_key)
{
    for (auto& l : m_lines)
    {
        if(l.is_separator() || !l.has_options())
            continue;
        if (l.get_first_option_key() == opt_key)
            return &l;
    }

    return nullptr;
}

void OptionsGroup::append_separator()
{
    m_lines.emplace_back(Line());
}

static bool is_standalone_field(const Line& line, size_t label_width)
{
    const auto& options = line.get_options();
    return label_width == 0 && options.size() == 1 && options.front().opt.full_width &&
           options.front().opt.sidetext.empty() && !options.front().side_widget && line.get_extra_widgets().empty();
}

void OptionsGroup::activate_line(Line& line, wxSizer& content)
{
    if (line.is_separator())
        return;

    m_use_custom_ctrl_as_parent = false;

    if (line.full_width && (
        line.widget != nullptr ||
        !line.get_extra_widgets().empty())
        ) {
        // BBS: new layout
        const auto h_sizer = new wxBoxSizer(wxHORIZONTAL);
        content.Add(h_sizer, 1, wxEXPAND | wxALL, wxOSX ? 0 : 15);
        if (line.widget != nullptr) {
            // description lines
            content.Add(line.widget(this->ctrl_parent()), 0, wxEXPAND | wxALL, wxOSX ? 0 : 15);
            return;
        }
        if (!line.get_extra_widgets().empty()) {
            bool is_first_item = true;
            for (auto extra_widget : line.get_extra_widgets()) {
                h_sizer->Add(extra_widget(this->ctrl_parent()), is_first_item ? 1 : 0, wxLEFT, titleWidth * wxGetApp().em_unit());
                is_first_item = false;
            }
            return;
        }
    }

	const auto& option_set = line.get_options();
	bool is_legend_line = option_set.front().opt.gui_type == ConfigOptionDef::GUIType::legend;

    if (!custom_ctrl && m_use_custom_ctrl) {
        wxWindow* control_parent = is_legend_line || !staticbox ? m_parent : stb;
        if (m_section_body)
            control_parent = m_section_body;
        custom_ctrl = new OG_CustomCtrl(control_parent, this);
		// BBS: new layout
		custom_ctrl->SetLabel("");
		if (is_legend_line && !m_section_body)
			content.Add(custom_ctrl, 0, wxEXPAND | wxLEFT, wxOSX ? 0 : 10);
		else
            content.Add(custom_ctrl, 0, wxEXPAND | wxALL, wxOSX || !staticbox ? 0 : 5);
    }

	// Set sidetext width for a better alignment of options in line
	// "m_show_modified_btns==true" means that options groups are in tabs
	if (option_set.size() > 1 && m_use_custom_ctrl) {
        sublabel_width = Field::def_width() + 1;
        sidetext_width = Field::def_width_thinner();
	}

	// if we have a single option with no label, no sidetext just add it directly to sizer
    if (is_standalone_field(line, label_width)) {

		const auto& option = option_set.front();
		const auto& field = build_field(option);

		// BBS: new layout
		const auto h_sizer = new wxBoxSizer(wxHORIZONTAL);
		content.Add(h_sizer, 1, wxEXPAND | wxALL, wxOSX ? 0 : 5);
		if (is_window_field(field))
			h_sizer->Add(field->getWindow(), 1, wxEXPAND | wxLEFT, option.opt.multiline ? 0 : titleWidth * wxGetApp().em_unit());
		if (is_sizer_field(field))
			h_sizer->Add(field->getSizer(), 1, wxEXPAND | wxLEFT, titleWidth * wxGetApp().em_unit());
		return;
	}

    auto grid_sizer = m_grid_sizer;

    if (custom_ctrl)
        m_use_custom_ctrl_as_parent = true;

    // if we have an extra column, build it
    if (extra_column) {
		m_extra_column_item_ptrs.push_back(extra_column(this->ctrl_parent(), line));
		grid_sizer->Add(m_extra_column_item_ptrs.back(), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 3);
	}

	// Build a label if we have it
	wxStaticText* label=nullptr;
    if (label_width != 0) {
        if (custom_ctrl) {
            if (line.near_label_widget)
                line.near_label_widget_win = line.near_label_widget(this->ctrl_parent());
        }
        else {
            if (!line.near_label_widget || !line.label.IsEmpty()) {
                // Only create the label if it is going to be displayed.
                long label_style = staticbox ? 0 : wxALIGN_RIGHT;
#ifdef __WXGTK__
                // workaround for correct text align of the StaticBox on Linux
                // flags wxALIGN_RIGHT and wxALIGN_CENTRE don't work when Ellipsize flags are _not_ given.
                // Text is properly aligned only when Ellipsize is checked.
                label_style |= staticbox ? 0 : wxST_ELLIPSIZE_END;
#endif /* __WXGTK__ */
                label = new wxStaticText(this->ctrl_parent(), wxID_ANY, line.label + (line.label.IsEmpty() ? "" : ": "),
                    wxDefaultPosition, wxSize(label_width * wxGetApp().em_unit(), -1), label_style);
                label->SetBackgroundStyle(wxBG_STYLE_PAINT);
                label->SetFont(wxGetApp().normal_font());
                label->Wrap(label_width * wxGetApp().em_unit()); // avoid a Linux/GTK bug
            }
            if (!line.near_label_widget)
                grid_sizer->Add(label, 0, (staticbox ? 0 : wxALIGN_RIGHT | wxRIGHT) | wxALIGN_CENTER_VERTICAL, line.label.IsEmpty() ? 0 : 5);
            else if (!line.label.IsEmpty()) {
                // If we're here, we have some widget near the label
                // so we need a horizontal sizer to arrange these things
                auto sizer = new wxBoxSizer(wxHORIZONTAL);
                grid_sizer->Add(sizer, 0, wxEXPAND | (staticbox ? wxALL : wxBOTTOM | wxTOP | wxLEFT), staticbox ? 0 : 1);
                sizer->Add(label, 0, (staticbox ? 0 : wxALIGN_RIGHT | wxRIGHT) | wxALIGN_CENTER_VERTICAL, 5);
            }
            if (label != nullptr && line.label_tooltip != "")
                label->SetToolTip(line.label_tooltip);
        }
    }

	// If there's a widget, build it and add the result to the sizer.
	if (line.widget != nullptr) {
		auto wgt = line.widget(this->ctrl_parent());
        if (custom_ctrl)
            line.widget_sizer = wgt;
        else
            grid_sizer->Add(wgt, 0, wxEXPAND | wxBOTTOM | wxTOP, (wxOSX || line.label.IsEmpty()) ? 0 : 5);
		return;
	}

	// If we're here, we have more than one option or a single option with sidetext
    // so we need a horizontal sizer to arrange these things
    auto sizer = custom_ctrl ? nullptr : new wxBoxSizer(wxHORIZONTAL);
    if (!custom_ctrl)
        grid_sizer->Add(sizer, 0, wxEXPAND | (staticbox ? wxALL : wxBOTTOM | wxTOP | wxLEFT), staticbox ? 0 : 1);
    // If we have a single option with no sidetext just add it directly to the grid sizer
    if (option_set.size() == 1 && option_set.front().opt.sidetext.size() == 0 &&
		option_set.front().side_widget == nullptr && line.get_extra_widgets().size() == 0) {
		const auto& option = option_set.front();
		const auto& field = build_field(option);

        if (!custom_ctrl) {
            if (is_window_field(field))
                sizer->Add(field->getWindow(), option.opt.full_width ? 1 : 0,
                    wxBOTTOM | wxTOP | (option.opt.full_width ? int(wxEXPAND) : int(wxALIGN_CENTER_VERTICAL)), (wxOSX || !staticbox) ? 0 : 2);
            if (is_sizer_field(field))
                sizer->Add(field->getSizer(), 1, (option.opt.full_width ? int(wxEXPAND) : int(wxALIGN_CENTER_VERTICAL)), 0);
        }
        return;
	}

    bool is_multioption_line = option_set.size() > 1;
    for (const auto& opt : option_set) {
		const ConfigOptionDef& option = opt.opt;
        wxSizer* sizer_tmp = sizer;
		// add label if any
		if ((is_multioption_line || line.label.IsEmpty()) && !option.label.empty() && !custom_ctrl) {
//!			To correct translation by context have to use wxGETTEXT_IN_CONTEXT macro from wxWidget 3.1.1
			wxString str_label = (option.label == L_CONTEXT("Top", "Layers") || option.label == L_CONTEXT("Bottom", "Layers")) ?
				_CTX(option.label, "Layers") :
				_(option.label);
			label = new wxStaticText(this->ctrl_parent(), wxID_ANY, str_label + ": ", wxDefaultPosition, //wxDefaultSize);
				wxSize(sublabel_width != -1 ? sublabel_width * wxGetApp().em_unit() : -1, -1), wxALIGN_RIGHT);
			label->SetBackgroundStyle(wxBG_STYLE_PAINT);
            label->SetFont(wxGetApp().normal_font());
			sizer_tmp->Add(label, 0, wxALIGN_CENTER_VERTICAL, 0);
		}

		// add field
		auto& field = build_field(opt);
        if (!custom_ctrl) {
            if (option_set.size() == 1 && option_set.front().opt.full_width)
            {
                const auto v_sizer = new wxBoxSizer(wxVERTICAL);
                sizer_tmp->Add(v_sizer, 1, wxEXPAND);
                is_sizer_field(field) ?
                    v_sizer->Add(field->getSizer(), 0, wxEXPAND) :
                    v_sizer->Add(field->getWindow(), 0, wxEXPAND);
                break;
            }

            is_sizer_field(field) ?
                sizer_tmp->Add(field->getSizer(), 0, wxALIGN_CENTER_VERTICAL, 0) :
                sizer_tmp->Add(field->getWindow(), 0, wxALIGN_CENTER_VERTICAL, 0);

            // add sidetext if any
            if (!field->combine_side_text() && (!option.sidetext.empty() || sidetext_width > 0)) {
                auto sidetext = new wxStaticText(this->ctrl_parent(), wxID_ANY, _(option.sidetext), wxDefaultPosition,
                    wxSize(sidetext_width != -1 ? sidetext_width * wxGetApp().em_unit() : -1, -1), wxALIGN_LEFT);
                sidetext->SetBackgroundStyle(wxBG_STYLE_PAINT);
                sidetext->SetFont(wxGetApp().normal_font());
                sizer_tmp->Add(sidetext, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, 4);
            }

            // add side widget if any
            if (opt.side_widget != nullptr) {
                sizer_tmp->Add(opt.side_widget(this->ctrl_parent())/*!.target<wxWindow>()*/, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, 1);    //! requires verification
            }

            if (opt.opt_id != option_set.back().opt_id) //! istead of (opt != option_set.back())
                sizer_tmp->AddSpacer(6);
        }
	}

	// add extra sizers if any
	for (auto extra_widget : line.get_extra_widgets())
    {
        if (line.get_extra_widgets().size() == 1 && !staticbox)
        {
            // extra widget for non-staticbox option group (like for the frequently used parameters on the sidebar) should be wxALIGN_RIGHT
            const auto v_sizer = new wxBoxSizer(wxVERTICAL);
            sizer->Add(v_sizer, option_set.size() == 1 ? 0 : 1, wxEXPAND);
            v_sizer->Add(extra_widget(this->ctrl_parent()), 0, wxALIGN_RIGHT);
            return;
        }

        line.extra_widget_sizer = extra_widget(this->ctrl_parent());
        if (!custom_ctrl)
            sizer->Add(line.extra_widget_sizer, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, 4);        //! requires verification
	}

}

// create all controls for the option group from the m_lines
bool OptionsGroup::activate(std::function<void()> throw_if_canceled/* = [](){}*/, int horiz_alignment/* = wxALIGN_LEFT*/)
{
    ParameterSwitchTrace trace("Group.activate", this);
    trace.note("STATE", " ctrl=", custom_ctrl, " sizer=", sizer, " lines=", m_lines.size(), " fields=", m_fields.size());
	if (sizer)//(!sizer->IsEmpty())
		return false;

	try {
		if (staticbox) {
			wxStaticBox * stb = new wxStaticBox(m_parent, wxID_ANY, _(title));
			if (!wxOSX) stb->SetBackgroundStyle(wxBG_STYLE_PAINT);
            stb->SetBackgroundColour(m_parent->GetBackgroundColour());
			stb->SetFont(wxOSX ? wxGetApp().normal_font() : wxGetApp().bold_font());
			wxGetApp().UpdateDarkUI(stb);
			// BBS: new layout
			sizer = new wxStaticBoxSizer(stb, wxVERTICAL);
			this->stb = stb;
		}
		else {
			// BBS: new layout
			::StaticLine* stl = new ::StaticLine(m_parent, false, _(title), icon);
            stl->SetFont(Label::Head_14);
            stl->SetForegroundColour("#262E30");
            sizer = new wxBoxSizer(wxVERTICAL);
            if (title.IsEmpty()) {
                stl->Hide();
            } else {
                bool in_process_panel = false;
                for (auto* ancestor = m_parent; ancestor && !ancestor->IsTopLevel(); ancestor = ancestor->GetParent()) {
                    if (ancestor->GetName() == "right_settings_panel") {
                        in_process_panel = true;
                        break;
                    }
                }
                const auto finish_header = [this](wxBoxSizer* header) {
                    wxSizer* header_widget = m_header_widget ? m_header_widget(m_parent) : nullptr;
                    if (header_widget) {
                        header->Add(header_widget, 1, wxALIGN_CENTER_VERTICAL);
                    } else {
                        auto* divider = new wxWindow(m_parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
                        divider->DisableFocusFromKeyboard();
                        divider->SetBackgroundStyle(wxBG_STYLE_PAINT);
                        divider->SetMinSize(wxSize(0, divider->FromDIP(1)));
                        divider->Bind(wxEVT_PAINT, [divider](wxPaintEvent&) {
                            wxPaintDC dc(divider);
                            paint_parameter_section_divider(dc, divider->GetClientRect(), preset_parameter_surface(divider) != nullptr);
                        });
                        divider->Bind(wxEVT_DPI_CHANGED, [divider](wxDPIChangedEvent& event) {
                            divider->SetMinSize(wxSize(0, divider->FromDIP(1)));
                            event.Skip();
                        });
                        header->Add(divider, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, m_parent->FromDIP(8));
                    }
                    sizer->Add(header, 0, wxEXPAND);
                    m_section_body = new ParameterSectionBody(m_parent);
                    sizer->Add(m_section_body, 0, wxEXPAND);
                };
                const bool editor = m_use_custom_ctrl && m_lines.size() == 1 &&
                    is_standalone_field(m_lines.front(), label_width) && m_lines.front().get_options().front().opt.multiline;
                if (in_process_panel && m_use_custom_ctrl) {
                    stl->HideRule();
                    auto* header = new wxBoxSizer(wxHORIZONTAL);
                    header->Add(stl, 0, wxALIGN_CENTER_VERTICAL);
                    auto* toggle = new ParameterSectionToggle(m_parent);
                    toggle->set_collapsed(m_section_collapsed, _(title));
                    header->Add(toggle, 0, wxALIGN_CENTER_VERTICAL);
                    // Standalone editors have no label row. Keep their reset action
                    // beside the chevron, including while the section is collapsed.
                    if (editor && m_lines.front().get_options().front().opt.height < 0) {
                        custom_ctrl = new OG_CustomCtrl(m_parent, this);
                        custom_ctrl->use_header_layout();
                        header->Add(custom_ctrl, 0, wxALIGN_CENTER_VERTICAL);
                    }
                    finish_header(header);
                    toggle->Bind(wxEVT_BUTTON, [this, toggle](wxCommandEvent&) {
                        if (!m_section_body)
                            return;
                        m_section_collapsed = !m_section_collapsed;
                        toggle->set_collapsed(m_section_collapsed, _(title));
                        m_section_body->animate(!m_section_collapsed);
                    });
                } else if (editor && preset_parameter_surface(m_parent)) {
                    // Standalone preset editors have no label row. Keep their
                    // actions and the rule in the section title, above the text.
                    stl->HideRule();
                    auto* header = new wxBoxSizer(wxHORIZONTAL);
                    header->Add(stl, 0, wxALIGN_CENTER_VERTICAL);
                    custom_ctrl = new OG_CustomCtrl(m_parent, this);
                    custom_ctrl->use_header_layout();
                    header->Add(custom_ctrl, 0, wxALIGN_CENTER_VERTICAL);
                    finish_header(header);
                } else {
                    sizer->Add(stl, 0, wxEXPAND);
                }
                wxSizer* content = m_section_body ? m_section_body->GetSizer() : sizer;
                content->AddSpacer(5);
                if (!m_section_body && m_header_widget) {
                    if (wxSizer* header_widget = m_header_widget(m_parent))
                        content->Add(header_widget, 0, wxEXPAND | wxBOTTOM, m_parent->FromDIP(4));
                }
            }
			this->stb = stl;
		}

		auto num_columns = 1U;
		size_t grow_col = 1;

		if (label_width == 0)
			grow_col = 0;
		else
			num_columns++;

		if (extra_column) {
			num_columns++;
			grow_col++;
		}

		m_grid_sizer = new wxFlexGridSizer(0, num_columns, 1, 0);
		static_cast<wxFlexGridSizer*>(m_grid_sizer)->SetFlexibleDirection(wxBOTH);
		static_cast<wxFlexGridSizer*>(m_grid_sizer)->AddGrowableCol(grow_col);

		wxSizer* content = m_section_body ? m_section_body->GetSizer() : sizer;
		content->Add(m_grid_sizer, 0, wxEXPAND | wxALL, wxOSX || !staticbox ? 0 : 5);

		// activate lines
		for (Line& line: m_lines) {
			throw_if_canceled();
            trace.note("BUILD_LINE_BEGIN", " line=", &line);
			activate_line(line, *content);
            trace.note("BUILD_LINE_END", " line=", &line, " ctrl=", custom_ctrl, " fields=", m_fields.size());
		}

        if (m_section_body) {
            m_section_body->add_process_bottom_spacing();
            m_section_body->snap(!m_section_collapsed);
        }

        ctrl_horiz_alignment = horiz_alignment;
        if (custom_ctrl)
        {
            custom_ctrl->init_max_win_width();
        }
            
	} catch (UIBuildCanceled&) {
		auto p = sizer;
		this->clear();
		p->Clear(true);
		delete p;
		throw;
	}

	return true;
}

void free_window(wxWindow *win);

// delete all controls from the option group
void OptionsGroup::clear(bool destroy_custom_ctrl)
{
    ParameterSwitchTrace trace("Group.clear", this);
    trace.note("STATE", " ctrl=", custom_ctrl, " sizer=", sizer, " lines=", m_lines.size(), " fields=", m_fields.size());
    // Hiding a focused editor can synchronously send a focus-loss event on
    // macOS. Retiring fields must not update presets during teardown.
    const bool was_disabled = m_disabled;
    m_disabled = true;
    ScopeGuard restore_callbacks([this, was_disabled] { m_disabled = was_disabled; });

    // Retire callbacks while their fields and Line references are still valid.
    if (custom_ctrl)
        custom_ctrl->on_destroyed();

	if (!sizer)
		return;

	m_grid_sizer = nullptr;
    if (m_section_body) {
        m_section_body->snap(false);
        m_section_body = nullptr;
    }
	sizer = nullptr;
    stb = nullptr; // BBS: fix pointer

	for (Line& line : m_lines) {
        if (line.near_label_widget_win)
            line.near_label_widget_win = nullptr;

        if (line.widget_sizer) {
            line.widget_sizer->Clear(true);
            line.widget_sizer = nullptr;
        }

        if (line.extra_widget_sizer) {
            line.extra_widget_sizer->Clear(true);
            line.extra_widget_sizer = nullptr;
        }
	}

    for (auto const &item : m_fields) {
        if (auto* multi_variant = dynamic_cast<MultiVariantField*>(item.second.get())) {
            multi_variant->release_windows();
        } else if (custom_ctrl) {
            wxWindow* win = item.second.get()->getWindow();
            if (win) {
                free_window(win);
                win = nullptr;
            }
        }
    }

    if (custom_ctrl) {
        // A reset or mode-change callback may still be dispatching on this panel.
        // on_destroyed() above has already invalidated its model/line callbacks.
        // Keep the native event receiver alive until the current event returns.
        detach_and_defer_destroy(custom_ctrl);
        custom_ctrl = nullptr;
    }

	m_extra_column_item_ptrs.clear();
	m_fields.clear();
}

Line OptionsGroup::create_single_option_line(const Option& option, const std::string& path /* = std::string()*/, bool subline) const
{
    OptionConfig::Option data = OptionConfig::Ins().get_option(option.opt.opt_key);

    wxString tooltip = _(option.opt.tooltip);
    edit_tooltip(tooltip);
    Line retval{_(option.opt.label), tooltip};
    retval.label_path = path;
    retval.subline    = subline;
    retval.append_option(option);
    if (const auto* group = dynamic_cast<const ConfigOptionsGroup*>(this)) {
        const int type = group->config_type();
        if (type == Preset::TYPE_PRINT || type == Preset::TYPE_MODEL || type == Preset::TYPE_PLATE) {
            const std::string key = option.opt_id.substr(0, option.opt_id.find('#'));
            retval.nozzle_diameter_mirror = key == "layer_height" || key == "initial_layer_print_height" ||
                key == "line_width" || key == "initial_layer_line_width" || key == "outer_wall_line_width" ||
                key == "inner_wall_line_width" || key == "top_surface_line_width" ||
                key == "sparse_infill_line_width" || key == "internal_solid_infill_line_width" ||
                key == "support_line_width";
        }
    }

    if (data.is_valid())
    {
        if (!data.tooltip.empty())
            retval.label_tooltip = L(data.tooltip);

        if (!data.tooltip_img.empty())
            retval.label_tooltip_img = data.tooltip_img;

        if (!data.url.empty())
            retval.label_hyperlink = data.url;
    }

    return retval;
}

void OptionsGroup::clear_fields_except_of(const std::vector<std::string> left_fields)
{
    auto it = m_fields.begin();
    while (it != m_fields.end()) {
        if (std::find(left_fields.begin(), left_fields.end(), it->first) == left_fields.end())
            it = m_fields.erase(it);
        else
            it++;
    }
}

void OptionsGroup::on_change_OG(const t_config_option_key& opt_id, const boost::any& value) {
    // The callback may rebuild this group. Only refresh a surviving native control.
    wxWeakRef<OG_CustomCtrl> mirror_ctrl(custom_ctrl);
    const t_config_option_key changed_opt_id = opt_id;
	if (m_on_change != nullptr)
		m_on_change(opt_id, value);
    if (mirror_ctrl)
        mirror_ctrl->refresh_nozzle_mirror_values(changed_opt_id);
}

Option ConfigOptionsGroup::get_option(const std::string& opt_key, int opt_index /*= -1*/)
{
	if (!m_config->has(opt_key)) {
		std::cerr << "No " << opt_key << " in ConfigOptionsGroup config.\n";
	}

	std::string opt_id = opt_index == -1 ? opt_key : opt_key + "#" + std::to_string(opt_index);
	std::pair<std::string, int> pair(opt_key, opt_index);
	m_opt_map.emplace(opt_id, pair);

	if (m_use_custom_ctrl) // fill group and category values just for options from Settings Tab
	    wxGetApp().sidebar().get_searcher().add_key(opt_id, static_cast<Preset::Type>(this->config_type()), title, this->config_category());

	Option option(*m_config->def()->get(opt_key), opt_id);
    if (opt_key == "time_flush_interval") {
        option.opt.min /= 60.;
        option.opt.max /= 60.;
        option.opt.set_default_value(new ConfigOptionFloat(option.opt.default_value->getFloat() / 60.));
    }
	if (is_process_variant_input(opt_key) ||
		(this->config_type() == Preset::TYPE_FILAMENT && opt_index == -1 &&
		 filament_options_with_variant.count(opt_key) != 0 && !is_filament_variant_selector(opt_key)))
		option.opt.gui_type = ConfigOptionDef::GUIType::multi_variant;
	return option;
}

static bool is_extruder_position_field(const DynamicPrintConfig& config, const std::string& key)
{
    if (key != "nozzle_type" && key != "extruder_offset" && key != "min_layer_height" && key != "max_layer_height")
        return false;
    return nozzle_preset_capabilities(config).supports_multi_diameter();
}

void ConfigOptionsGroup::on_change_OG(const t_config_option_key& opt_id, const boost::any& value)
{
    if (is_nozzle_type_auto_field(opt_id))
        return;

    ScopedPaResetTrace reset_scope(is_pa_reset_key(opt_id));
    ParameterSwitchTrace reset_trace("PAReset.write", this, trace_pa_reset(opt_id) ? 4 : 6);
    reset_trace.note("REQUEST", " key=", opt_id, " config=", m_config, " value_type=", value.type().name());
    if (m_config)
        trace_pa_config(reset_trace, "BEFORE_WRITE", *m_config, opt_id);
    if (!m_reset_prechecked && m_on_before_change && m_on_before_change(opt_id, value)) {
        reset_trace.note("BLOCKED", " reason=before_change_callback");
        return;
    }
	if (!m_opt_map.empty())
	{
		auto it = m_opt_map.find(opt_id);
		int indexed_variant = -1;
		if (it == m_opt_map.end())
		{
			const size_t separator = opt_id.rfind('#');
			if (separator != std::string::npos && separator + 1 < opt_id.size()) {
				try {
					const std::string base_key = opt_id.substr(0, separator);
					it = m_opt_map.find(base_key);
					if (it != m_opt_map.end() && dynamic_cast<MultiVariantField*>(get_field(base_key)) != nullptr)
						indexed_variant = std::stoi(opt_id.substr(separator + 1));
				} catch (const std::exception& error) {
                    reset_trace.note("INDEX_PARSE_EXCEPTION", " error=", error.what());
					indexed_variant = -1;
				}
			}
			if (it == m_opt_map.end() || indexed_variant < 0) {
                reset_trace.note("NO_CONFIG_WRITE", " reason=option_mapping_missing", " key=", opt_id);
				OptionsGroup::on_change_OG(opt_id, value);
				return;
			}
		}

#if 0
        // BBS
        if (opt_id == "bed_temperature" || opt_id == "bed_temperature_initial_layer") {
            if (m_modelconfig)
                m_modelconfig->touch();
            OptionsGroup::on_change_OG(opt_id, value);
            return;
        }
#endif

		auto 				itOption  = it->second;
		const std::string  &opt_key   = itOption.first;
		int 			    opt_index = indexed_variant >= 0 ? indexed_variant : itOption.second;

        reset_trace.note("WRITE_INDEX", " key=", opt_key, " index=", opt_index == -1 ? 0 : opt_index);
        const int type = this->config_type();
        if (has_nozzle_type_parameters(*m_config) &&
            (type == Preset::TYPE_PRINTER || type == Preset::TYPE_PRINT || type == Preset::TYPE_FILAMENT || type == Preset::TYPE_MODEL)) {
            const NozzleParameterTable table = type == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
                (type == Preset::TYPE_PRINT || type == Preset::TYPE_MODEL) ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
            if (nozzle_parameter_option_stride(*m_config, table, opt_key) != 0 &&
                !get_multi_variant_input_unavailable_reason(opt_key, opt_index < 0 ? 0 : opt_index).empty()) {
                reload_config();
                return;
            }
        }
        if (opt_key == "silent_mode" && this->config_type() == Preset::TYPE_PRINTER &&
            has_nozzle_type_parameters(*m_config)) {
            // Change the table layout while the old mode flag still describes
            // its values. The helper commits the new flag and vectors together.
            try {
                set_nozzle_parameter_silent_mode(const_cast<DynamicPrintConfig&>(*m_config), boost::any_cast<bool>(value));
            } catch (const ConfigurationError& error) {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": cannot change silent mode: " << error.what();
                reload_config();
                return;
            }
        }
		this->change_opt_value(opt_key, value, opt_index == -1 ? 0 : opt_index);
        // The upstream callback may destroy this group; snapshot before dispatch.
        if (m_config)
            trace_pa_config(reset_trace, "AFTER_WRITE", *m_config, opt_id);
	}

    reset_trace.note("UPSTREAM_BEGIN");
	OptionsGroup::on_change_OG(opt_id, value);
    reset_trace.note("UPSTREAM_RETURN");
}

void ConfigOptionsGroup::back_to_initial_value(const std::string& opt_key)
{
    ScopedPaResetTrace reset_scope(is_pa_reset_key(opt_key));
    ParameterSwitchTrace reset_trace("PAReset.initial", this, trace_pa_reset(opt_key) ? 4 : 6);
    reset_trace.note("REQUEST", " key=", opt_key, " has_reference_getter=", bool(m_get_initial_config));
	if (m_get_initial_config == nullptr) {
        reset_trace.note("BLOCKED", " reason=initial_config_getter_missing");
		return;
    }
	back_to_config_value(m_get_initial_config(), opt_key);
}

void ConfigOptionsGroup::back_to_sys_value(const std::string& opt_key)
{
    if (is_nozzle_type_auto_field(opt_key))
        return;
    ScopedPaResetTrace reset_scope(is_pa_reset_key(opt_key));
    ParameterSwitchTrace reset_trace("PAReset.system", this, trace_pa_reset(opt_key) ? 4 : 6);
    reset_trace.note("REQUEST", " key=", opt_key, " has_reference_getter=", bool(m_get_sys_config));
	if (m_get_sys_config == nullptr) {
        reset_trace.note("BLOCKED", " reason=system_config_getter_missing");
		return;
    }
	if (!have_sys_config()) {
        reset_trace.note("BLOCKED", " reason=system_config_unavailable");
		return;
    }
    const std::string base_key = opt_key.substr(0, opt_key.rfind('#'));
    if (m_config != nullptr && this->config_type() == Preset::TYPE_MODEL &&
        has_nozzle_type_parameters(*m_config) &&
        is_process_variant_input(base_key)) {
        // A local reset removes the override. It must not copy a system-preset
        // row into the object, nor depend on that preset's row order.
        OptionsGroup::on_change_OG(opt_key, boost::any());
        return;
    }
	back_to_config_value(m_get_sys_config(), opt_key, true);
}

void ConfigOptionsGroup::back_to_config_value(const DynamicPrintConfig& config, const std::string& opt_key, bool reset_to_system)
{
    if (is_nozzle_type_auto_field(opt_key))
        return;

    // A shared offset editor must restore the saved vector, including any per-slot differences.
    if (const auto binding = m_opt_map.find(opt_key); binding != m_opt_map.end() &&
        binding->second.first == "extruder_offset" && binding->second.second < 0) {
        const auto* offsets = config.option<ConfigOptionPoints>("extruder_offset");
        if (offsets && !offsets->empty()) {
            set_value(opt_key, offsets->values);
            on_change_OG(opt_key, offsets->values);
        }
        return;
    }

    ParameterSwitchTrace reset_trace("PAReset.restore", this, trace_pa_reset(opt_key) ? 4 : 6);
    if (trace_pa_reset(opt_key)) {
        reset_trace.note("TARGET", " key=", opt_key, " edited=", m_config, " reference=", &config);
        trace_pa_config(reset_trace, "REFERENCE", config, opt_key);
        if (m_config) trace_pa_config(reset_trace, "BEFORE", *m_config, opt_key);
    }
	boost::any value;
	auto reference_index_for = [this, &config, &reset_trace](const std::string& base_key, int edited_index) {
		if (m_config == nullptr)
			return edited_index;
        const int type = this->config_type();
        if (has_nozzle_type_parameters(*m_config) &&
            (type == Preset::TYPE_PRINTER || type == Preset::TYPE_PRINT || type == Preset::TYPE_FILAMENT || type == Preset::TYPE_MODEL)) {
            const NozzleParameterTable table = type == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
                (type == Preset::TYPE_PRINT || type == Preset::TYPE_MODEL) ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
            const size_t stride = nozzle_parameter_option_stride(*m_config, table, base_key);
            if (stride != 0) {
                const auto* bundle = wxGetApp().preset_bundle;
                if (edited_index < 0 || (type != Preset::TYPE_PRINTER && bundle == nullptr) ||
                    !has_nozzle_type_parameters(config))
                    return -1;
                const DynamicPrintConfig& reference_printer = type == Preset::TYPE_PRINTER ? config :
                    bundle->printers.get_edited_preset().config;
                const DynamicPrintConfig& edited_printer = type == Preset::TYPE_PRINTER ? *m_config :
                    bundle->printers.get_edited_preset().config;
                try {
                    return nozzle_parameter_reference_index(config, reference_printer, *m_config, edited_printer,
                        table, base_key, size_t(edited_index) / stride, size_t(edited_index) % stride);
                } catch (const ConfigurationError& error) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": cannot match " << base_key << ": " << error.what();
                    return -1;
                }
            }
        }
        if (has_nozzle_type_parameters(*m_config)) {
            const auto* values = dynamic_cast<const ConfigOptionVectorBase*>(config.option(base_key));
            if (type == Preset::TYPE_PRINTER && values && values->size() == 1 && is_extruder_position_field(*m_config, base_key))
                return 0;
            return values == nullptr || edited_index < 0 || size_t(edited_index) >= values->size() ? -1 : edited_index;
        }
        if (filament_options_with_variant.count(base_key) != 0) {
            const auto* bundle = wxGetApp().preset_bundle;
            if (bundle == nullptr || !bundle->has_structured_nozzle_variants()) {
                // Preserve drive/flow-only preset resets outside the structured
                // nozzle catalog. These profiles may have only one nozzle index.
                const auto* reference = dynamic_cast<const ConfigOptionVectorBase*>(config.option(base_key));
                if (reference == nullptr || reference->empty())
                    return -1;
                if (reference->size() == 1)
                    return 0;
                const auto* edited_variants = m_config->option<ConfigOptionStrings>("filament_extruder_variant");
                const auto* reference_variants = config.option<ConfigOptionStrings>("filament_extruder_variant");
                if (edited_index >= 0 && edited_variants != nullptr && size_t(edited_index) < edited_variants->size() &&
                    reference_variants != nullptr) {
                    for (size_t row = 0; row < std::min(reference->size(), reference_variants->size()); ++row)
                        if (reference_variants->values[row] == edited_variants->values[size_t(edited_index)])
                            return int(row);
                }
                return 0;
            }
            const int reference_index = edited_index < 0 ? -1 :
                filament_variant_reference_index(config, *m_config, base_key, size_t(edited_index));
            reset_trace.note("MATCH_RULE", " rule=filament_identity", " index=", reference_index);
            return reference_index;
        }
		std::vector<PresetVariantOptionDiff> differences;
		if (compare_process_variant_option_by_identity(config, *m_config, base_key, differences)) {
			for (const PresetVariantOptionDiff& difference : differences)
				if (difference.edited_index == size_t(edited_index))
					return int(difference.reference_index);
		}
		return edited_index;
	};
	const size_t separator = opt_key.rfind('#');
	if (separator != std::string::npos && separator + 1 < opt_key.size()) {
		try {
			const std::string base_key = opt_key.substr(0, separator);
			const int opt_index = std::stoi(opt_key.substr(separator + 1));
			if (auto* multi_variant = dynamic_cast<MultiVariantField*>(get_field(base_key))) {
                if (!multi_variant->is_index_available(opt_index)) {
                    reset_trace.note("BLOCKED", " reason=variant_unavailable", " index=", opt_index);
                    return;
                }
				const int reference_index = reference_index_for(base_key, opt_index);
                if (reference_index < 0) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": no matching nozzle parameter reference row for " << opt_key;
                    return;
                }
                if (trace_pa_reset(base_key))
                    reset_trace.note("MATCH", " key=", base_key, " edited_index=", opt_index,
                                     " reference_index=", reference_index);
                value = get_config_value(config, base_key, reference_index);
                if (trace_pa_reset(base_key)) reset_trace.note("SET_FIELD_BEGIN");
				multi_variant->set_index_value(opt_index, value);
				if (Field* child = multi_variant->get_field(opt_index)) {
                    reset_trace.note("WRITE_DISPATCH", " child=", child, " index=", opt_index);
					on_change_OG(opt_key, child->get_value());
                } else {
                    reset_trace.note("BLOCKED", " reason=child_missing", " index=", opt_index);
                }
                // Do not access group/field members after the on-change callback.
                reset_trace.note("WRITE_RETURN");
				return;
			}
            if (is_process_variant_input(base_key) ||
                (m_config != nullptr && has_nozzle_type_parameters(*m_config))) {
                if (Field* field = get_field(opt_key)) {
                    // Printer fields retain their physical control IDs while the
                    // option map points to the actual shared parameter row.
                    const auto mapped = m_opt_map.find(opt_key);
                    const int source_index = mapped != m_opt_map.end() && mapped->second.second >= 0 ?
                        mapped->second.second : opt_index;
                    const int reference_index = reference_index_for(base_key, source_index);
                    if (reference_index < 0) {
                        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": no matching nozzle parameter reference row for " << opt_key;
                        return;
                    }
                    value = get_config_value(config, base_key, reference_index);
                    field->set_value(value, false);
                    on_change_OG(opt_key, field->get_value());
                    return;
                }
            }
		} catch (const std::exception& error) {
            reset_trace.note("INDEXED_RESTORE_EXCEPTION", " error=", error.what());
            if (m_config != nullptr && has_nozzle_type_parameters(*m_config)) {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": cannot restore " << opt_key << ": " << error.what();
                return;
            }
			// Not an indexed process-variant option. Use the legacy restore path.
		}
	}

	if (auto* multi_variant = dynamic_cast<MultiVariantField*>(get_field(opt_key))) {
        if (m_config != nullptr && has_nozzle_type_parameters(*m_config)) {
            std::vector<std::pair<int, boost::any>> restored_values;
            for (const MultiVariantField::VariantControl& control : multi_variant->controls()) {
                if (!multi_variant->is_index_available(control.opt_index))
                    continue;
                const int reference_index = reference_index_for(opt_key, control.opt_index);
                if (reference_index >= 0)
                    restored_values.emplace_back(control.opt_index, get_config_value(config, opt_key, reference_index));
            }
            if (restored_values.empty())
                return;
            for (const auto& restored : restored_values)
                if (m_on_before_change && m_on_before_change(opt_key + "#" + std::to_string(restored.first), restored.second))
                    return;
            DynamicPrintConfig restored_config(*m_config);
            for (const auto& restored : restored_values)
                Slic3r::GUI::change_opt_value(restored_config, opt_key, restored.second, restored.first);
            const_cast<DynamicPrintConfig&>(*m_config).apply_only(restored_config, {opt_key});
            if (m_modelconfig)
                m_modelconfig->touch();
            // Refresh once after all rows are written. The callback may destroy
            // this group and its fields; do not continue iterating UI controls.
            const auto& last = restored_values.back();
            OptionsGroup::on_change_OG(opt_key + "#" + std::to_string(last.first), last.second);
            return;
        }
        std::vector<std::pair<int, int>> reset_indices;
        for (const MultiVariantField::VariantControl& control : multi_variant->controls())
            if (multi_variant->get_field(control.opt_index) != nullptr)
                reset_indices.emplace_back(control.opt_index, reference_index_for(opt_key, control.opt_index));
        if (m_on_before_reset && m_on_before_reset(opt_key, config, reset_indices))
            return;

        const bool previous_prechecked = m_reset_prechecked;
        m_reset_prechecked = bool(m_on_before_reset);
        ScopeGuard reset_guard([this, previous_prechecked] { m_reset_prechecked = previous_prechecked; });
        for (const auto& indices : reset_indices) {
            // Object reset callbacks consume their inheritance flag per row.
            // Re-establish it before every commit in this accepted batch.
            if (reset_to_system && !have_sys_config())
                return;
            const boost::any variant_value = get_config_value(config, opt_key, indices.second);
            multi_variant->set_index_value(indices.first, variant_value);
            if (Field* child = multi_variant->get_field(indices.first))
                on_change_OG(opt_key + "#" + std::to_string(indices.first), child->get_value());
        }
		return;
	}
	if (opt_key == "extruders_count") {
		auto   *nozzle_diameter = dynamic_cast<const ConfigOptionFloats*>(config.option("nozzle_diameter"));
		value = int(nozzle_diameter->values.size());
        }
#if 0
    // BBS
    else if (opt_key == "bed_temperature" || opt_key == "bed_temperature_initial_layer") {
        // BBS: config is preset initial value, not presets.m_edited_preset,
        // so bed_type value does not contains modification.
        //int bed_type = config.opt_enum("bed_type", 0);
        if (!this->get_field("bed_type")) {
            value = 0;
            throw Slic3r::InvalidArgument("Too old 3MF which has no bed_type field.");
        } else {
            int bed_type = boost::any_cast<int>(this->get_field("bed_type")->get_value());
            const ConfigOptionInts* bed_temps = dynamic_cast<const ConfigOptionInts*>(config.option(opt_key));
            value = bed_type < bed_temps->size() ? bed_temps->get_at(bed_type) : 0;
        }
    }
#endif
        else if (m_opt_map.find(opt_key) == m_opt_map.end() ||
                 // This option don't have corresponded field
                 opt_key == "printable_area" || opt_key == "compatible_printers" || opt_key == "compatible_prints" ||
                 opt_key == "thumbnails" || opt_key == "bed_custom_texture" || opt_key == "bed_custom_model") {
        value = get_config_value(config, opt_key);
        set_value(opt_key, value);
        this->change_opt_value(opt_key, get_value(opt_key));
        OptionsGroup::on_change_OG(opt_key, get_value(opt_key));
        return;
        } else {
        auto opt_id = m_opt_map.find(opt_key)->first;
        std::string opt_short_key = m_opt_map.at(opt_id).first;
        int opt_index = m_opt_map.at(opt_id).second;
        const int reference_index = reference_index_for(opt_short_key, opt_index);
        if (opt_index >= 0 && reference_index < 0)
            return;
        value = get_config_value(config, opt_short_key, reference_index);
        }

    // "sparse_infill_density" >= 100: force initial value to 15
    if ("sparse_infill_density" == opt_key) 
    {
        auto v = boost::any_cast<wxString>(value);
        if (v.size() >= 3) 
        {
            bool is_hundreds = (v.at(0) != '.') && (v.at(1) != '.') && (v.at(2) != '.');
            if (is_hundreds)
                value = double_to_string(15);
        }
    }

    // BBS: restore all pages in preset
    if (set_value(opt_key, value))
	    on_change_OG(opt_key, get_value(opt_key));
    else if (m_opt_map.find(opt_key) != m_opt_map.end()) {
        auto opt_id = m_opt_map.find(opt_key)->first;
        std::string opt_short_key = m_opt_map.at(opt_id).first;
        int opt_index = m_opt_map.at(opt_id).second;
        const int reference_index = reference_index_for(opt_short_key, opt_index);
        if (opt_index >= 0 && reference_index < 0)
            return;
        on_change_OG(opt_key, get_config_value2(config, opt_short_key, reference_index));
    }
}

void ConfigOptionsGroup::on_kill_focus(const std::string& opt_key)
{
    if (m_fill_empty_value)
        m_fill_empty_value(opt_key);
    else
	    reload_config();
}

bool ConfigOptionsGroup::activate(std::function<void()> throw_if_canceled, int horiz_alignment)
{
    refresh_overhang_layout();
    update_overhang_visibility();
    return OptionsGroup::activate(throw_if_canceled, horiz_alignment);
}

void ConfigOptionsGroup::refresh_overhang_layout()
{
    // Only transpose the complete overhang group, leaving partial object overrides alone.
    if (m_overhang_template.empty()) {
        if (!m_use_custom_ctrl || get_line("enable_overhang_speed") == nullptr ||
            get_line("overhang_1_4_speed") == nullptr || get_line("overhang_4_4_speed") == nullptr)
            return;
        m_overhang_template = m_lines;
    }
    auto layout = get_multi_variant_input_layout("enable_overhang_speed");
    const bool classic = m_config->opt_bool("overhang_speed_classic");
    // Mode switches only change visibility; native fields keep their identity.
    if (m_overhang_layout_initialized && layout == m_overhang_layout)
        return;

    ParameterSwitchTrace trace("Overhang.rebuild", this);
    trace.note("STATE", " ctrl=", custom_ctrl, " old_variants=", m_overhang_layout.size(), " new_variants=", layout.size(),
               " classic=", classic, " fields=", m_fields.size());
    wxSizer* old_sizer = sizer;
    wxSizer* parent_sizer = old_sizer != nullptr ? m_parent->GetSizer() : nullptr;
    if (old_sizer != nullptr) {
        // Window destruction may be deferred. Hide the complete retired group before
        // rebuilding so neither its title nor its content remains visible.
        trace.note("HIDE_BEGIN");
        old_sizer->ShowItems(false);
        trace.note("HIDE_END");
        clear();
        trace.note("CLEAR_END");
    }
    m_overhang_layout = layout;
    m_overhang_layout_initialized = true;
    if (layout.empty())
        layout.emplace_back(-1, wxString());
    trace.note("REPLACE_LINES", " old_lines=", m_lines.size());
    m_lines.clear();
    m_options.clear();
    m_options_mode.clear();
    m_opt_map.clear();
    const auto is_speed = [](const std::string& key) {
        return key == "overhang_1_4_speed" || key == "overhang_2_4_speed" ||
               key == "overhang_3_4_speed" || key == "overhang_4_4_speed" ||
               key == "overhang_totally_speed";
    };
    for (const Line& original : m_overhang_template) {
        const auto& options = original.get_options();
        if (options.size() == 1 && is_speed(options.front().opt_id)) {
            if (options.front().opt_id != "overhang_1_4_speed")
                continue;
            for (const auto& nozzle : layout) {
                // Build one native multi-option line per nozzle, using the existing vertical layout.
                Line line(L("Overhang speed"), L("This is the speed for various overhang degrees. Overhang degrees are expressed as a percentage of line width. 0 speed means no slowing down for the overhang degree range and wall speed is used"));
                line.label_path = original.label_path;
                if (MultiVariantField::show_variant_labels(layout.size()) && !nozzle.second.empty())
                    line.label = nozzle.second + "\n" + line.label;
                for (const Line& speed : m_overhang_template) {
                    if (speed.get_options().size() != 1 || !is_speed(speed.get_options().front().opt_id))
                        continue;
                    const auto& key = speed.get_options().front().opt_id;
                    Option option = get_option(key, nozzle.first);
                    option.opt.gui_type = ConfigOptionDef::GUIType::undefined;
                    line.append_option(option);
                }
                append_line(line);
            }
        } else if (options.size() == 1 && options.front().opt_id == "bridge_speed") {
            const auto internal = std::find_if(m_overhang_template.begin(), m_overhang_template.end(),
                [](const Line& line) {
                    return line.get_options().size() == 1 &&
                        line.get_options().front().opt_id == "internal_bridge_speed";
                });
            for (const auto& nozzle : layout) {
                Line line(L("Bridge"), L("Set speed for external and internal bridges"));
                line.label_path = original.label_path;
                if (MultiVariantField::show_variant_labels(layout.size()) && !nozzle.second.empty())
                    line.label = nozzle.second + "\n" + line.label;
                Option external = get_option("bridge_speed", nozzle.first);
                external.opt.gui_type = ConfigOptionDef::GUIType::undefined;
                line.append_option(external);
                if (internal != m_overhang_template.end()) {
                    Option internal_speed = get_option("internal_bridge_speed", nozzle.first);
                    internal_speed.opt.gui_type = ConfigOptionDef::GUIType::undefined;
                    line.append_option(internal_speed);
                }
                append_line(line);
            }
        } else if (options.size() == 1 && options.front().opt_id == "internal_bridge_speed") {
            // Already included in each nozzle's bridge list.
            continue;
        } else {
            for (const Option& option : options)
                get_option(option.opt_id);
            append_line(original);
        }
    }
    trace.note("LINES_READY", " lines=", m_lines.size());
    if (old_sizer != nullptr) {
        OptionsGroup::activate();
        trace.note("CONTROLS_READY", " ctrl=", custom_ctrl, " fields=", m_fields.size());
        trace.note("OLD_SIZER_DESTROY_BEGIN", " sizer=", old_sizer);
        // Clear remaining windows before Replace(), which deletes the old sizer on success.
        old_sizer->Clear(true);
        trace.note("OLD_SIZER_CLEAR_END");
        const bool replaced = parent_sizer != nullptr && parent_sizer->Replace(old_sizer, sizer, true);
        trace.note("SIZER_REPLACE_END", " replaced=", replaced);
        // If no parent item owned the old sizer, it still needs to be deleted here.
        if (!replaced)
            delete old_sizer;
        trace.note("OLD_SIZER_DESTROY_END");
        // Rebuilt native fields must display the current values after a nozzle layout change.
        reload_config();
    }
}

void ConfigOptionsGroup::update_overhang_visibility()
{
    if (m_overhang_template.empty() || m_config == nullptr)
        return;
    refresh_overhang_layout();
    const auto* enabled = m_config->option<ConfigOptionBoolsNullable>("enable_overhang_speed");
    if (enabled == nullptr || enabled->empty())
        return;
    bool any_enabled = false;
    auto layout = m_overhang_layout;
    if (layout.empty())
        layout.emplace_back(0, wxString());
    const bool classic = m_config->opt_bool("overhang_speed_classic");
    for (const auto& nozzle : layout) {
        const bool show = enabled->get_at(nozzle.first) == 1;
        any_enabled |= show;
        const std::string id = m_overhang_layout.empty() ? "overhang_1_4_speed" :
            "overhang_1_4_speed#" + std::to_string(nozzle.first);
        if (Line* line = get_line(id))
            line->toggle_visible = show;
    }
    for (const char* key : {"overhang_speed_classic", "slowdown_for_curled_perimeters",
                            "smooth_speed_discontinuity_area", "smooth_coefficient"}) {
        if (Line* line = get_line(key)) {
            bool show = any_enabled;
            if (std::string(key) == "slowdown_for_curled_perimeters")
                show &= !classic;
            else if (std::string(key) != "overhang_speed_classic")
                show &= classic;
            if (std::string(key) == "smooth_coefficient")
                show &= m_config->opt_bool("smooth_speed_discontinuity_area");
            line->toggle_visible = show;
        }
    }
}

void ConfigOptionsGroup::reload_config()
{
    refresh_overhang_layout();
    update_overhang_visibility();
#if 0
    // BBS
    auto bed_type_field = this->get_field("bed_type");
    int default_bed_type = BedType::btPC;
    if (bed_type_field != nullptr) {
        auto iter = m_opt_map.find("bed_temperature");
        const ConfigOptionDef& option = m_options.at("bed_temperature").opt;
        if (iter != m_opt_map.end()) {
            for (int bed_type = BedType::btPC; bed_type < BedType::btCount; bed_type++) {
                int bed_temp = boost::any_cast<int>(config_value("bed_temperature", bed_type, option.gui_flags == "serialized"));
                if (bed_temp != 0) {
                    default_bed_type = bed_type;
                    break;
                }
            }
        }

        bed_type_field->set_value(default_bed_type, false);
    }
#endif

    bool has_multi_variant_fields = false;
	for (auto &kvp : m_opt_map) {
		// Name of the option field (name of the configuration key, possibly suffixed with '#' and the index of a scalar inside a vector.
		const std::string &opt_id    = kvp.first;
		// option key (may be scalar or vector)
		const std::string &opt_key   = kvp.second.first;
		// index in the vector option, zero for scalars
		int 			   opt_index = kvp.second.second;
		const ConfigOptionDef &option = m_options.at(opt_id).opt;
#if 0
        // BBS
        if ((opt_id == "bed_temperature" || opt_id == "bed_temperature_initial_layer") && bed_type_field != nullptr)
            opt_index = default_bed_type;
#endif
		if (auto* multi_variant = dynamic_cast<MultiVariantField*>(get_field(opt_id))) {
			multi_variant->refresh_layout();
			for (const MultiVariantField::VariantControl& control : multi_variant->controls())
				multi_variant->set_index_value(
					control.opt_index,
					config_value(opt_key, control.opt_index, option.gui_flags == "serialized"));
			if (custom_ctrl) {
				custom_ctrl->update_line_height_for_field(opt_id, false);
				has_multi_variant_fields = true;
			}
        } else if (opt_key == "extruder_offset" && opt_index < 0) {
            if (const auto* offsets = m_config->option<ConfigOptionPoints>(opt_key))
                set_value(opt_id, offsets->values);
		} else {
			this->set_value(opt_id, config_value(opt_key, opt_index, option.gui_flags == "serialized"));
		}
	}
    if (has_multi_variant_fields)
        custom_ctrl->recalculate_and_refresh();
    if (custom_ctrl)
        custom_ctrl->refresh_nozzle_mirror_values();
}

bool ConfigOptionsGroup::set_config_option_index(const t_config_option_key& opt_id, int opt_index)
{
    auto it = m_opt_map.find(opt_id);
    if (it == m_opt_map.end())
        return false;
    it->second.second = opt_index;
    return true;
}

void ConfigOptionsGroup::Hide()
{
    Show(false);
}

void ConfigOptionsGroup::Show(const bool show)
{
    sizer->ShowItems(show);
    if (show && custom_ctrl)
        custom_ctrl->update_header_action_visibility();
    if (m_section_body && (!show || !m_section_body->is_animating()))
        m_section_body->snap(show && !m_section_collapsed);
#if 0//#ifdef __WXGTK__
    m_panel->Show(show);
    m_grid_sizer->Show(show);
#endif /* __WXGTK__ */
}

bool ConfigOptionsGroup::is_visible(ConfigOptionMode mode)
{
    if (m_options_mode.empty())
        return true;
    if (m_options_mode.size() == 1)
        return m_options_mode[0] <= mode;

    size_t hidden_row_cnt = 0;
    for (auto opt_mode : m_options_mode)
        if (opt_mode > mode)
            hidden_row_cnt++;

    return hidden_row_cnt != m_options_mode.size();
}

bool ConfigOptionsGroup::update_visibility(ConfigOptionMode mode)
{
	if (m_options_mode.empty() || !m_grid_sizer)
		return true;

    if (custom_ctrl) {
        bool show = custom_ctrl->update_visibility(mode);
        this->Show(show);
        return show;
    }

	int opt_mode_size = m_options_mode.size();
	if (m_grid_sizer->GetEffectiveRowsCount() != opt_mode_size &&
		opt_mode_size == 1)
		return m_options_mode[0] <= mode;

	Show(true);

    int coef = 0;
    int hidden_row_cnt = 0;
    const int cols = m_grid_sizer->GetCols();
    Line * line = &m_lines.front();
    size_t line_opt_end = line->get_options().size();
    for (auto opt_mode : m_options_mode) {
        const bool show = opt_mode <= mode && line->toggle_visible;
        if (--line_opt_end == 0) {
            ++line;
            line_opt_end = line->get_options().size();
        }
        if (!show) {
            hidden_row_cnt++;
            for (int i = 0; i < cols; ++i)
                m_grid_sizer->Show(coef + i, show);
        }
        coef+= cols;
	}

    if (hidden_row_cnt == opt_mode_size) {
        sizer->ShowItems(false);
        return false;
    }
    return true;
}

void ConfigOptionsGroup::msw_rescale()
{
    // update bitmaps for extra column items (like "mode markers" or buttons on settings panel)
    if (rescale_extra_column_item)
        for (auto extra_col : m_extra_column_item_ptrs)
            rescale_extra_column_item(extra_col);

    // update undo buttons : rescale bitmaps
    for (const auto& field : m_fields)
        field.second->msw_rescale();

    auto rescale = [](wxSizer* sizer) {
        for (wxSizerItem* item : sizer->GetChildren())
            if (item->IsWindow()) {
                wxWindow* win = item->GetWindow();
                // check if window is ScalableButton
                ScalableButton* sc_btn = dynamic_cast<ScalableButton*>(win);
                if (sc_btn) {
                    sc_btn->msw_rescale();
                    sc_btn->SetSize(sc_btn->GetBestSize());
                    return;
                }
                // check if window is wxButton
                wxButton* btn = dynamic_cast<wxButton*>(win);
                if (btn) {
                    btn->SetSize(btn->GetBestSize());
                    return;
                }
            }
    };

    // scale widgets and extra widgets if any exists
    for (const Line& line : m_lines) {
        if (line.widget_sizer)
            rescale(line.widget_sizer);
        if (line.extra_widget_sizer)
            rescale(line.extra_widget_sizer);
    }

    if (custom_ctrl)
        custom_ctrl->msw_rescale();

    if (auto line = dynamic_cast<::StaticLine*>(stb))
        line->Rescale();
}

void ConfigOptionsGroup::sys_color_changed()
{
#ifdef _WIN32
    if (staticbox && stb) {
        wxGetApp().UpdateAllStaticTextDarkUI(stb);
        // update bitmaps for extra column items (like "delete" buttons on settings panel)
        for (auto extra_col : m_extra_column_item_ptrs)
            wxGetApp().UpdateDarkUI(extra_col);
    }

    if (custom_ctrl)
        wxGetApp().UpdateDarkUI(custom_ctrl);
#endif

    auto update = [](wxSizer* sizer) {
        for (wxSizerItem* item : sizer->GetChildren())
            if (item->IsWindow()) {
                wxWindow* win = item->GetWindow();
                // check if window is ScalableButton
                if (ScalableButton* sc_btn = dynamic_cast<ScalableButton*>(win)) {
                    sc_btn->msw_rescale();
                    return;
                }
                wxGetApp().UpdateDarkUI(win, dynamic_cast<wxButton*>(win) != nullptr);
            }
    };

    // scale widgets and extra widgets if any exists
    for (const Line& line : m_lines) {
        if (line.widget_sizer)
            update(line.widget_sizer);
        if (line.extra_widget_sizer)
            update(line.extra_widget_sizer);
    }

	// update undo buttons : rescale bitmaps
	for (const auto& field : m_fields)
		field.second->sys_color_changed();

    // Most sections share one SVG. Reload it through the current theme's
    // bitmap cache even when there is no separate light/dark resource.
    if (auto* header = dynamic_cast<::StaticLine*>(stb); header && !icon.empty()) {
        const std::string themed = (wxGetApp().dark_mode() ? "process/dark/" : "process/light/") + icon.ToStdString();
        header->SetIcon(boost::filesystem::exists(Slic3r::var(themed + ".svg")) ? wxString::FromUTF8(themed) : icon);
    }
}

void ConfigOptionsGroup::refresh()
{
    if (custom_ctrl) {
        custom_ctrl->update_header_action_visibility();
        custom_ctrl->Refresh();
    }
}

boost::any ConfigOptionsGroup::config_value(const std::string& opt_key, int opt_index, bool deserialize) {

    if (opt_key == "bed_type")
        return boost::any((int)BedType::btPC);

	if (deserialize) {
		// Want to edit a vector value(currently only multi - strings) in a single edit box.
		// Aggregate the strings the old way.
		// Currently used for the post_process config value only.
		if (opt_index != -1)
			throw Slic3r::OutOfRange("Can't deserialize option indexed value");
// 		return join(';', m_config->get(opt_key)});
		return get_config_value(*m_config, opt_key);
	}
	else {
//		return opt_index == -1 ? m_config->get(opt_key) : m_config->get_at(opt_key, opt_index);
		return get_config_value(*m_config, opt_key, opt_index);
	}
}

boost::any ConfigOptionsGroup::get_config_value(const DynamicPrintConfig& config, const std::string& opt_key, int opt_index /*= -1*/)
{
	size_t idx = opt_index == -1 ? 0 : opt_index;

	boost::any ret;
	wxString text_value = wxString("");
	const ConfigOptionDef* opt = config.def()->get(opt_key);
    if (opt == nullptr)
        return ret;

    const bool keep_legacy_missing_enum_fallback =
        opt_key == "first_layer_sequence_choice" ||
        opt_key == "other_layers_sequence_choice" ||
        opt_key == "curr_bed_type";
    DynamicPrintConfig defaulted_config;
    const DynamicPrintConfig* cfg_ptr = &config;
    if (!config.has(opt_key) && !keep_legacy_missing_enum_fallback) {
        if (!opt->default_value)
            return ret;
        defaulted_config = config;
        defaulted_config.set_key_value(opt_key, opt->default_value->clone());
        cfg_ptr = &defaulted_config;
    }
    const DynamicPrintConfig& cfg = *cfg_ptr;

    if (opt->nullable)
    {
        switch (opt->type)
        {
        case coPercents:
        case coFloats: {
            const auto* values = dynamic_cast<const ConfigOptionVectorBase*>(cfg.option(opt_key));
            const size_t value_idx = values != nullptr && idx < values->size() ? idx : 0;
            if (values == nullptr || values->empty() || values->is_nil(value_idx))
                ret = _(L("N/A"));
            else {
                double val = opt->type == coFloats ?
                            cfg.option<ConfigOptionFloatsNullable>(opt_key)->get_at(value_idx) :
                            cfg.option<ConfigOptionPercentsNullable>(opt_key)->get_at(value_idx);
                ret = double_to_string(val); }
            }
            break;


        case coFloatsOrPercents: {
            const auto* values = cfg.option<ConfigOptionFloatsOrPercentsNullable>(opt_key);
            const size_t value_idx = values != nullptr && idx < values->size() ? idx : 0;
            if (values == nullptr || values->empty() || values->is_nil(value_idx))
                ret = _(L("N/A"));
            else {
                const auto& value = values->get_at(value_idx);
                text_value = double_to_string(value.value);
                if (value.percent)
                    text_value += "%";
                ret = text_value;
            }
            break;
        }
        case coBools:
            {
                const auto* values = cfg.option<ConfigOptionBoolsNullable>(opt_key);
                ret = values->empty() ? ConfigOptionBoolsNullable::nil_value() :
                    values->values[idx < values->size() ? idx : 0];
            }
            break;
        case coInts:
            ret = cfg.option<ConfigOptionIntsNullable>(opt_key)->get_at(idx);
            break;
        case coEnums:
            ret = cfg.option<ConfigOptionEnumsGenericNullable>(opt_key)->get_at(idx);
            break;
        default:
            break;
        }
        return ret;
    }

	switch (opt->type) {
	case coFloatOrPercent:{
		const auto &value = *cfg.option<ConfigOptionFloatOrPercent>(opt_key);

        text_value = double_to_string(value.value);
		if (value.percent)
			text_value += "%";

		ret = text_value;
		break;
	}
    case coFloatsOrPercents: {
        const auto& value = cfg.option<ConfigOptionFloatsOrPercents>(opt_key)->get_at(idx);
        text_value = double_to_string(value.value);
        if (value.percent)
            text_value += "%";
        ret = text_value;
        break;
    }
	case coPercent:{
		double val = cfg.option<ConfigOptionPercent>(opt_key)->value;
		ret = double_to_string(val);// += "%";
	}
		break;
	case coPercents:
	case coFloats:
	case coFloat:{
		double val = opt->type == coFloats ?
					cfg.opt_float(opt_key, idx) :
						opt->type == coFloat ? cfg.opt_float(opt_key) :
						cfg.option<ConfigOptionPercents>(opt_key)->get_at(idx);
        if (opt_key == "time_flush_interval")
            val /= 60.;
		ret = double_to_string(val);
		}
		break;
	case coString:
		ret = from_u8(cfg.opt_string(opt_key));
		break;
	case coStrings:
		if (opt_key == "compatible_printers" || opt_key == "compatible_prints") {
			ret = cfg.option<ConfigOptionStrings>(opt_key)->values;
			break;
		}
		if (cfg.option<ConfigOptionStrings>(opt_key)->values.empty())
			ret = text_value;
		else if (opt->gui_flags == "serialized") {
			std::vector<std::string> values = cfg.option<ConfigOptionStrings>(opt_key)->values;
			if (!values.empty() && !values[0].empty())
				for (auto el : values)
					text_value += el + ";";
			ret = text_value;
		}
		else
			ret = from_u8(cfg.opt_string(opt_key, static_cast<unsigned int>(idx)));
		break;
	case coBool:
		ret = cfg.opt_bool(opt_key);
		break;
	case coBools:
		ret = cfg.opt_bool(opt_key, idx);
		break;
	case coInt:
		ret = cfg.opt_int(opt_key);
		break;
	case coInts:
		ret = cfg.opt_int(opt_key, idx);
		break;
	case coEnum:
        if (!cfg.has("first_layer_sequence_choice") && opt_key == "first_layer_sequence_choice") {
            // reset to Auto value
            ret = 0;
            break;
        }
        if (!cfg.has("other_layers_sequence_choice") && opt_key == "other_layers_sequence_choice") {
            // reset to Auto value
            ret = 0;
            break;
        }
        if (!cfg.has("curr_bed_type") && opt_key == "curr_bed_type") {
            // reset to global value
            DynamicConfig& global_cfg = wxGetApp().preset_bundle->project_config;
            ret = global_cfg.option("curr_bed_type")->getInt();
            break;
        }
        ret = cfg.option(opt_key)->getInt();
        break;
    // BBS
    case coEnums:
        ret = cfg.opt_int(opt_key, idx);
        break;
    case coPoint:
        ret = cfg.option<ConfigOptionPoint>(opt_key)->value;
        break;
	case coPoints:
		if (opt_key == "printable_area")
            ret = get_thumbnails_string(cfg.option<ConfigOptionPoints>(opt_key)->values);
        else if (opt_key == "bed_exclude_area")
            ret = get_thumbnails_string(cfg.option<ConfigOptionPoints>(opt_key)->values);
		else
			ret = cfg.option<ConfigOptionPoints>(opt_key)->get_at(idx);
		break;
	case coNone:
	default:
		break;
	}
	return ret;
}

// BBS: restore all pages in preset
boost::any ConfigOptionsGroup::get_config_value2(const DynamicPrintConfig& config, const std::string& opt_key, int opt_index /*= -1*/)
{
    size_t idx = opt_index == -1 ? 0 : opt_index;

    boost::any ret;
    const ConfigOptionDef* opt = config.def()->get(opt_key);
    if (opt == nullptr)
        return ret;

    DynamicPrintConfig defaulted_config;
    const DynamicPrintConfig* cfg_ptr = &config;
    if (!config.has(opt_key)) {
        if (!opt->default_value)
            return ret;
        defaulted_config = config;
        defaulted_config.set_key_value(opt_key, opt->default_value->clone());
        cfg_ptr = &defaulted_config;
    }
    const DynamicPrintConfig& cfg = *cfg_ptr;

    if (opt->nullable)
    {
        switch (opt->type)
        {
        case coPercents:
        case coFloats: {
            if (cfg.option(opt_key)->is_nil())
                ret = ConfigOptionFloatsNullable::nil_value();
            else {
                double val = opt->type == coFloats ?
                    cfg.option<ConfigOptionFloatsNullable>(opt_key)->get_at(idx) :
                    cfg.option<ConfigOptionPercentsNullable>(opt_key)->get_at(idx);
                ret = val; }
        }
                     break;


        case coFloatsOrPercents: {
            const auto* values = cfg.option<ConfigOptionFloatsOrPercentsNullable>(opt_key);
            const size_t value_idx = values != nullptr && idx < values->size() ? idx : 0;
            if (values == nullptr || values->empty() || values->is_nil(value_idx))
                ret = ConfigOptionFloatsOrPercentsNullable::nil_value();
            else {
                const auto& value = values->get_at(value_idx);
                wxString text_value = double_to_string(value.value);
                if (value.percent)
                    text_value += "%";
                ret = into_u8(text_value);
            }
            break;
        }
        case coBools:
            {
                const auto* values = cfg.option<ConfigOptionBoolsNullable>(opt_key);
                ret = values->empty() ? ConfigOptionBoolsNullable::nil_value() :
                    values->values[idx < values->size() ? idx : 0];
            }
            break;
        case coInts:
            ret = cfg.option<ConfigOptionIntsNullable>(opt_key)->get_at(idx);
            break;
        default:
            break;
        }
        return ret;
    }

    switch (opt->type) {
    case coFloatOrPercent:{
        const auto &value = *cfg.option<ConfigOptionFloatOrPercent>(opt_key);

        wxString text_value = double_to_string(value.value);
        if (value.percent)
            text_value += "%";

        ret = into_u8(text_value);
        break;
    }
    case coFloatsOrPercents: {
        const auto& value = cfg.option<ConfigOptionFloatsOrPercents>(opt_key)->get_at(idx);
        wxString text_value = double_to_string(value.value);
        if (value.percent)
            text_value += "%";
        ret = into_u8(text_value);
        break;
    }
    case coPercent:{
        double val = cfg.option<ConfigOptionPercent>(opt_key)->value;
        ret = val;
    }
                  break;
    case coPercents:
    case coFloats:
    case coFloat:{
        double val = opt->type == coFloats ?
            cfg.opt_float(opt_key, idx) :
            opt->type == coFloat ? cfg.opt_float(opt_key) :
            cfg.option<ConfigOptionPercents>(opt_key)->get_at(idx);
        if (opt_key == "time_flush_interval")
            val /= 60.;
        ret = val;
    }
                break;
    case coString:
        ret = cfg.opt_string(opt_key);
        break;
    case coStrings:
        if (opt_key == "compatible_printers" || opt_key == "compatible_prints") {
            ret = cfg.option<ConfigOptionStrings>(opt_key)->values;
            break;
        }
        if (cfg.option<ConfigOptionStrings>(opt_key)->values.empty())
            ret = std::string();
        else if (opt->gui_flags == "serialized") {
            ret = cfg.option<ConfigOptionStrings>(opt_key)->values;
        }
        else
            ret = cfg.opt_string(opt_key, static_cast<unsigned int>(idx));
        break;
    case coBool:
        ret = cfg.opt_bool(opt_key);
        break;
    case coBools:
        ret = static_cast<unsigned char>(cfg.opt_bool(opt_key, idx));
        break;
    case coInt:
        ret = cfg.opt_int(opt_key);
        break;
    case coInts:
        ret = cfg.opt_int(opt_key, idx);
        break;
    case coEnum:
        ret = cfg.option(opt_key)->getInt();
        break;
    case coEnums:
        ret = cfg.opt_int(opt_key, idx);
        break;
    case coPoint:
        ret = cfg.option<ConfigOptionPoint>(opt_key)->value;
        break;
    case coPoints:
        if (opt_key == "printable_area")
            ret = get_thumbnails_string(cfg.option<ConfigOptionPoints>(opt_key)->values);
        else if (opt_key == "bed_exclude_area")
            ret = get_thumbnails_string(cfg.option<ConfigOptionPoints>(opt_key)->values);
        else
            ret = cfg.option<ConfigOptionPoints>(opt_key)->get_at(idx);
        break;
    case coNone:
    default:
        break;
    }
    return ret;
}

Field* ConfigOptionsGroup::get_fieldc(const t_config_option_key& opt_key, int opt_index)
{
    const int type = this->config_type();
    if (m_config != nullptr && has_nozzle_type_parameters(*m_config) &&
        (type == Preset::TYPE_PRINTER || type == Preset::TYPE_PRINT || type == Preset::TYPE_FILAMENT || type == Preset::TYPE_MODEL)) {
        const size_t separator = opt_key.rfind('#');
        const std::string base_key = opt_key.substr(0, separator);
        int source_index = opt_index;
        if (source_index < 0 && separator != std::string::npos) {
            try {
                source_index = std::stoi(opt_key.substr(separator + 1));
            } catch (const std::exception&) {
                return nullptr;
            }
        }
        const NozzleParameterTable table = type == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
            (type == Preset::TYPE_PRINT || type == Preset::TYPE_MODEL) ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
        if (source_index >= 0 && (nozzle_parameter_option_stride(*m_config, table, base_key) != 0 ||
                                  (type == Preset::TYPE_PRINTER && is_extruder_position_field(*m_config, base_key)))) {
            if (auto* multi_variant = dynamic_cast<MultiVariantField*>(get_field(base_key)))
                return multi_variant->get_field(source_index);
            for (const auto& item : m_opt_map)
                if (item.second.first == base_key && item.second.second == source_index)
                    return get_field(item.first);
            // An undisplayed shared row is not the physical control with the
            // same numeric suffix. Keep its dirty state off unrelated fields.
            return nullptr;
        }
    }
	// Dirty-option ids contain the source vector index (for example
	// retraction_length#6), while a remapped UI field may retain a stable id
	// such as retraction_length#1. Resolve the source mapping before accepting
	// an exact id match so a field is not decorated with another variant row's
	// dirty state.
    if (opt_index == -1) {
        const size_t separator = opt_key.rfind('#');
        if (separator != std::string::npos && separator + 1 < opt_key.size()) {
            try {
                const std::string source_key = opt_key.substr(0, separator);
                const int source_index = std::stoi(opt_key.substr(separator + 1));
                if (auto* multi_variant = dynamic_cast<MultiVariantField*>(get_field(source_key)))
                    if (Field* child = multi_variant->get_field(source_index))
                        return child;
                for (const auto& item : m_opt_map) {
                    if (item.second.first == source_key && item.second.second == source_index)
                        return get_field(item.first);
                }
            } catch (const std::exception&) {
                // Not an indexed option id. Fall through to the legacy lookup.
            }
        }
    }

	Field* field = get_field(opt_key);
	if (auto* multi_variant = dynamic_cast<MultiVariantField*>(field); multi_variant != nullptr && opt_index >= 0)
		return multi_variant->get_field(opt_index);
	if (field != nullptr)
		return field;
	std::string opt_id = "";
	for (t_opt_map::iterator it = m_opt_map.begin(); it != m_opt_map.end(); ++it) {
		if (opt_key == m_opt_map.at(it->first).first && opt_index == m_opt_map.at(it->first).second) {
			opt_id = it->first;
			break;
		}
	}
	if (opt_id.empty() && opt_index == -1) {
		// Merged lines register their options under indexed ids (key#0, key#1, ...).
		// A caller passing the bare key with the default index means "any row of
		// this option": resolve to the first registered field, except multi-variant
		// inputs where picking one nozzle's row silently would be wrong.
		for (t_opt_map::iterator it = m_opt_map.begin(); it != m_opt_map.end(); ++it) {
			if (opt_key != m_opt_map.at(it->first).first)
				continue;
			Field* candidate = get_field(it->first);
			if (candidate == nullptr || dynamic_cast<MultiVariantField*>(candidate) != nullptr)
				continue;
			return candidate;
		}
	}
	return opt_id.empty() ? nullptr : get_field(opt_id);
}

std::pair<OG_CustomCtrl*, bool*> ConfigOptionsGroup::get_custom_ctrl_with_blinking_ptr(const t_config_option_key& opt_key, int opt_index/* = -1*/)
{
	Field* field = get_fieldc(opt_key, opt_index);

	if (field)
		return {custom_ctrl, field->get_blink_ptr()};

	for (Line& line : m_lines)
		for (const Option& opt : line.get_options())
			if (opt.opt_id == opt_key && line.widget)
				return { custom_ctrl, line.get_blink_ptr() };

	return { nullptr, nullptr };
}

// Change an option on m_config, possibly call ModelConfig::touch().
void ConfigOptionsGroup::change_opt_value(const t_config_option_key& opt_key, const boost::any& value, int opt_index /*= 0*/)

{
    // Convert only at the UI boundary, including undo/reset. File values and
    // time_flush_interval in custom G-code remain seconds for compatibility.
    boost::any stored_value = value;
    if (opt_key == "time_flush_interval")
        stored_value = boost::any_cast<double>(value) * 60.;
    auto& config = const_cast<DynamicPrintConfig&>(*m_config);
    if (opt_key == "extruder_offset") {
        // Whole-vector edits keep compact defaults compact and retain the untouched axis.
        if (const auto* offsets = boost::any_cast<std::vector<Vec2d>>(&value)) {
            config.option<ConfigOptionPoints>(opt_key)->values = *offsets;
            return;
        }
    }
    // A compact value is also the fallback for slots 2..N. Expand before writing
    // even slot 1, and restore compact storage on undo if the saved value was compact.
    ConfigOptionVectorBase* positions = nullptr;
    if (config_type() == Preset::TYPE_PRINTER && is_extruder_position_field(config, opt_key)) {
        const auto* diameters = config.option<ConfigOptionFloats>("nozzle_diameter");
        positions = dynamic_cast<ConfigOptionVectorBase*>(config.option(opt_key));
        if (positions && !positions->empty() && diameters && positions->size() < diameters->size())
            positions->resize(diameters->size());
    }
    Slic3r::GUI::change_opt_value(config, opt_key, stored_value, opt_index);
    if (positions && positions->size() > 1 && m_get_initial_config) {
        auto reference = m_get_initial_config();
        auto* saved = dynamic_cast<ConfigOptionVectorBase*>(reference.option(opt_key));
        if (saved && saved->size() == 1) {
            saved->resize(positions->size());
            if (*positions == *saved)
                positions->resize(1);
        }
    }
	if (m_modelconfig)
		m_modelconfig->touch();
}

// BBS
void ExtruderOptionsGroup::on_change_OG(const t_config_option_key& opt_id, const boost::any& value)
{
    if (!m_opt_map.empty())
    {
        auto it = m_opt_map.find(opt_id);
        if (it == m_opt_map.end())
        {
            OptionsGroup::on_change_OG(opt_id, value);
            return;
        }

        auto 				itOption = it->second;
        const std::string& opt_key = itOption.first;

        auto opt = m_config->option(opt_key);
        const ConfigOptionVectorBase* opt_vec = dynamic_cast<const ConfigOptionVectorBase*>(opt);
        if (opt_vec != nullptr) {
            for (int opt_index = 0; opt_index < opt_vec->size(); opt_index++) {
                this->change_opt_value(opt_key, value, opt_index);
            }
        }
        else {
            int opt_index = itOption.second;
            this->change_opt_value(opt_key, value, opt_index == -1 ? 0 : opt_index);
        }
    }

    OptionsGroup::on_change_OG(opt_id, value);
}

wxString OptionsGroup::get_url(const std::string& path_end)
{
    //BBS
    wxString str = from_u8(path_end);
    auto     pos = str.find(L'#');
    if (pos != size_t(-1)) {
        pos++;
        wxString anchor = str.Mid(pos).Lower();
        anchor.Replace(L" ", "-");
        str = str.Left(pos) + anchor;
    }
    // Orca: point to sf wiki for seam parameters
    return wxString::Format(L"https://github.com/SoftFever/OrcaSlicer/wiki/%s", from_u8(path_end));

}

bool OptionsGroup::launch_browser(const std::string& path_end)
{
    return wxLaunchDefaultBrowser(path_end);
}


//-------------------------------------------------------------------------------------------
// ogStaticText
//-------------------------------------------------------------------------------------------

ogStaticText::ogStaticText(wxWindow* parent, const wxString& text) :
    wxStaticText(parent, wxID_ANY, text, wxDefaultPosition, wxDefaultSize)
{
    if (!text.IsEmpty()) {
		Wrap(60 * wxGetApp().em_unit());
		GetParent()->Layout();
    }
}


void ogStaticText::SetText(const wxString& value, bool wrap/* = true*/)
{
	SetLabel(value);
    if (wrap) Wrap(60 * wxGetApp().em_unit());
	GetParent()->Layout();
}

void ogStaticText::SetPathEnd(const std::string& link)
{
    Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) {
        if (HasCapture())
            return;
        this->CaptureMouse();
        event.Skip();
    } );
    Bind(wxEVT_LEFT_UP, [link, this](wxMouseEvent& event) {
        if (!HasCapture())
            return;
        ReleaseMouse();
        //BBS
        // OptionsGroup::launch_browser(link);
        event.Skip();
    } );
    Bind(wxEVT_ENTER_WINDOW, [this, link](wxMouseEvent& event) {
        SetToolTip(OptionsGroup::get_url(std::string()));
        FocusText(true); 
        event.Skip(); 
    });
    Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& event) { FocusText(false); event.Skip(); });
}

void ogStaticText::FocusText(bool focus)
{
    SetFont(focus ? Slic3r::GUI::wxGetApp().link_font() :
                    Slic3r::GUI::wxGetApp().normal_font());
    Refresh();
}

} // GUI
} // Slic3r
