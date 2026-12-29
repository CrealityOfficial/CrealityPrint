#include "OG_CustomCtrl.hpp"
#include "ParameterSwitchTrace.hpp"
#include "OptionsGroup.hpp"
#include "MarkdownTip.hpp"
#include "Plater.hpp"
#include "GUI_App.hpp"
#include "GUI.hpp"
#include "SidebarLayout.hpp"
#include <cmath>
#include "MsgDialog.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Flow.hpp"

#include <algorithm>
#include <cmath>
#include <wx/weakref.h>
#include <boost/log/trivial.hpp>
#include <iostream>
#include <ostream>
#include <wx/colour.h>
#include <wx/gdicmn.h>
#include <wx/graphics.h>
#include <wx/dcbuffer.h>
#include <optional>
#include <wx/scrolwin.h>
#include <wx/utils.h>
#include <boost/algorithm/string/split.hpp>
#include "libslic3r/Utils.hpp"
#include "I18N.hpp"
#include "format.hpp"
#include "slic3r/GUI/ParamsPanel.hpp"
//#include "wx/msw/window.h"
#include <slic3r/GUI/Widgets/Label.hpp>
#include "Widgets/StaticLine.hpp"

namespace Slic3r { namespace GUI {

 // BBS: modify param ui style
    constexpr int titleWidth = 20;
    constexpr int ctrlWidth = 50;
#ifdef __WXOSX__
    constexpr int ctrlWidthExtra = 0;
#else
    constexpr int ctrlWidthExtra = 6;
#endif

#define DISABLE_BLINKING
#define DISABLE_UNDO_SYS

constexpr int action_column_count = 1
#ifndef DISABLE_UNDO_SYS
    + 1
#endif
#ifndef DISABLE_BLINKING
    + 1
#endif
    ;

static bool is_point_in_rect(const wxPoint& pt, const wxRect& rect)
{
    return  rect.GetLeft() <= pt.x && pt.x <= rect.GetRight() &&
            rect.GetTop() <= pt.y && pt.y <= rect.GetBottom();
}

static wxSize get_bitmap_size(const wxBitmap& bmp)
{
#ifdef __APPLE__
    return bmp.GetScaledSize();
#else
    return bmp.GetSize();
#endif
}

namespace {
bool in_right_settings_panel(const wxWindow* window)
{
    for (; window && !window->IsTopLevel(); window = window->GetParent())
        if (window->GetName() == "right_settings_panel")
            return true;
    return false;
}

} // namespace

void OG_CustomCtrl::refresh_exposed_field_area(const wxRegion& exposed)
{
    if (exposed.IsEmpty())
        return;
    if (GetBackgroundStyle() != wxBG_STYLE_PAINT) {
        for (wxRegionIterator part(exposed); part; ++part)
            RefreshRect(part.GetRect(), false);
        return;
    }

    // Native child moves can be batched by layout. Repaint their exposed
    // pixels after the batch so the old child rectangles no longer clip them.
    const bool queued = !m_exposed_field_area.IsEmpty();
    m_exposed_field_area.Union(exposed);
    if (!queued) {
        CallAfter([this] {
            if (is_active() && IsShownOnScreen()) {
                for (wxRegionIterator part(m_exposed_field_area); part; ++part)
                    RefreshRect(part.GetRect(), false);
            }
            m_exposed_field_area.Clear();
        });
    }
}

OG_CustomCtrl::OG_CustomCtrl(   wxWindow*            parent,
                                OptionsGroup*        og,
                                const wxPoint&       pos /* = wxDefaultPosition*/,
                                const wxSize&        size/* = wxDefaultSize*/,
                                const wxValidator&   val /* = wxDefaultValidator*/,
                                const wxString&      name/* = wxEmptyString*/) :
    wxPanel(parent, wxID_ANY, pos, size, /*wxWANTS_CHARS |*/ wxBORDER_NONE | wxTAB_TRAVERSAL),
    opt_group(og)
{
    ParameterSwitchTrace trace("Ctrl.construct", this);
    trace.note("GROUP", " group=", og, " parent_window=", parent);
    if (!wxOSX) {
#ifdef __WXMSW__
        // The process list buffers only the label paint, not the native editors.
        if (!preset_parameter_surface(this) && !in_process_parameter_list(this))
#endif
            SetDoubleBuffered(true);
    }
    if (in_right_settings_panel(this)) {
        SetName("right_settings_parameter_group");
        // SetName() sets wxPanel's default label; clear it before init_ctrl_lines()
        // so empty-title groups (such as Plate Settings) use get_title_width() == 2.
        SetLabel("");
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetBackgroundColour(settings_panel_background(this, wxColour("#F8F8FB")));
    } else {
        if (preset_parameter_surface(this))
            SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetBackgroundColour(parent->GetBackgroundColour());
    }

    // BBS: new font
    m_font = Label::Body_13;
    SetFont(m_font);
    update_layout_metrics();

    //m_bmp_mode_sz       = get_bitmap_size(create_scaled_bitmap("mode_simple", this, wxOSX ? 10 : 12));
    m_bmp_blinking_sz   = get_bitmap_size(create_scaled_bitmap("blank_16", this));

    init_ctrl_lines();// from og.lines()
    refresh_nozzle_mirror_context();

    this->Bind(wxEVT_PAINT,     &OG_CustomCtrl::OnPaint, this);
    this->Bind(wxEVT_MOTION,    &OG_CustomCtrl::OnMotion, this);
    this->Bind(wxEVT_LEFT_DOWN, &OG_CustomCtrl::OnLeftDown, this);
     this->Bind(wxEVT_LEAVE_WINDOW, &OG_CustomCtrl::OnLeaveWin, this);
}

bool OG_CustomCtrl::refresh_nozzle_mirror_context()
{
    // Construction precedes OptionsGroup::custom_ctrl assignment, so is_active()
    // is checked by event callers instead of here.
    if (opt_group == nullptr)
        return false;
    const bool old_enabled = m_nozzle_mirror_enabled;
    const double old_diameter = m_primary_nozzle_diameter;
    m_nozzle_mirror_enabled = false;
    m_primary_nozzle_diameter = 0.;
    const auto* bundle = wxGetApp().preset_bundle;
    const bool has_mirrors = std::any_of(ctrl_lines.begin(), ctrl_lines.end(),
        [](const CtrlLine& line) { return line.og_line.nozzle_diameter_mirror; });
    if (has_mirrors && bundle != nullptr) {
        const auto& printer = bundle->printers.get_edited_preset().config;
        try {
            if (has_nozzle_type_parameters(printer) && multi_nozzle_diameter_mode_enabled(bundle->project_config)) {
                m_primary_nozzle_diameter = primary_nozzle_diameter(printer);
                m_nozzle_mirror_enabled = m_primary_nozzle_diameter > EPSILON;
            }
        } catch (const ConfigurationError&) {
            // A partially changed preset is validated elsewhere, not in paint.
        }
    }
    bool changed = old_enabled != m_nozzle_mirror_enabled ||
        std::abs(old_diameter - m_primary_nozzle_diameter) > EPSILON;
    for (CtrlLine& line : ctrl_lines) {
        const wxCoord old_height = line.height;
        line.update_nozzle_mirror_height();
        changed |= old_height != line.height;
    }
    return changed;
}

void OG_CustomCtrl::refresh_nozzle_mirror_values(const t_config_option_key& opt_id)
{
    if (!is_active())
        return;
    if (std::none_of(ctrl_lines.begin(), ctrl_lines.end(),
        [](const CtrlLine& line) { return line.og_line.nozzle_diameter_mirror; }))
        return;
    // A default line-width change can also change other zero/inherited widths.
    // The group config already contains effective global/plate/object values.
    (void)opt_id;
    refresh_nozzle_mirror_context();
    recalculate_and_refresh();
}

void OG_CustomCtrl::update_layout_metrics()
{
    m_em_unit = em_unit(m_parent);
    m_h_gap = lround(0.2 * m_em_unit);
    if (in_process_parameter_list(this)) {
        m_v_gap = m_v_gap2 = FromDIP(settings_process_row_gap_dip);
    } else {
        m_v_gap = lround(1.2 * m_em_unit);
        m_v_gap2 = lround(0.8 * m_em_unit);
    }
}

wxCoord OG_CustomCtrl::calculate_line_height(const Line& line)
{
    wxClientDC dc(this);
    dc.SetFont(Label::Body_14);

    const std::vector<Option>& option_set = line.get_options();

    const bool process = in_process_parameter_list(this);
    const auto process_row_height = [this](int label_height) {
        return std::max(FromDIP(settings_process_input_height), label_height) + m_v_gap;
    };
    if (opt_group->split_multi_line && option_set.size() > 1) {
        const wxSize label_size = dc.GetTextExtent(line.label.AfterLast('\n'));
        if (process)
            return process_row_height(label_size.y) * line.visible_options_count();
        return (label_size.y + m_v_gap2) * line.visible_options_count() + m_v_gap - m_v_gap2 + FromDIP(5);
    }

    wxString multiline_text;
    const bool variant = option_set.size() == 1 &&
        dynamic_cast<MultiVariantField*>(opt_group->get_field(option_set.front().opt_id)) != nullptr;
    const int label_width = variant || uses_leading_action_layout(line) ?
        get_field_layout(line).label_width : label_column_width(line);
    const wxSize label_size = Label::split_lines(dc, label_width, line.label, multiline_text);
    if (process)
        return process_row_height(label_size.y);
    const int height = label_size.y + m_v_gap + FromDIP(5);
    return in_right_settings_panel(this) ? std::max(height, FromDIP(36)) : height;
}

OG_CustomCtrl::~OG_CustomCtrl()
{
    ParameterSwitchTrace trace("Ctrl.destruct", this);
    trace.note("STATE", " valid=", m_is_valid, " group=", opt_group, " cached_lines=", ctrl_lines.size());
}

void OG_CustomCtrl::trace_state(const char* event) const noexcept
{
    if (Slic3r::get_logging_level() < 5) return;
    ParameterSwitchTrace trace(event, this, 5);
    trace.note("STATE", " valid=", m_is_valid, " group=", opt_group, " cached_lines=", ctrl_lines.size());
    if (!m_is_valid || opt_group == nullptr) return;
    try {
        const auto& live = opt_group->get_lines();
        trace.note("GROUP", " active_ctrl=", opt_group->custom_ctrl, " live_lines=", live.size());
        std::ostringstream rows;
        for (const CtrlLine& cached : ctrl_lines) {
            const Line* address = &cached.og_line;
            const auto found = std::find_if(live.begin(), live.end(),
                [address](const Line& line) { return &line == address; });
            rows << " [line=" << address << " live=" << (found != live.end()) << " visible=" << cached.is_visible;
            if (found != live.end()) {
                for (const auto& option : found->get_options())
                    rows << " key=" << option.opt_id << " field=" << opt_group->get_field(option.opt_id);
            }
            rows << ']';
        }
        trace.note("ROWS", rows.str());
    } catch (...) {
        trace.note("SNAPSHOT_FAILED");
    }
}

void OG_CustomCtrl::init_ctrl_lines()
{
    // BBS: Add null pointer check to prevent crash when opt_group is destroyed
    if (!opt_group) {
        BOOST_LOG_TRIVIAL(error) << "OG_CustomCtrl::init_ctrl_lines: opt_group is null, cannot initialize control lines";
        return;
    }
    
    const std::vector<Line>& og_lines = opt_group->get_lines();
    for (const Line& line : og_lines)
    {
        if (line.is_separator()) {
            ctrl_lines.emplace_back(CtrlLine(0, this, line));
            continue;
        }

        if (line.full_width && (
            // description line
            line.widget != nullptr ||
            // description line with widget (button)
            !line.get_extra_widgets().empty())
            )
            continue;

        const std::vector<Option>& option_set = line.get_options();
        wxCoord height;

        // if we have a single option with no label, no sidetext just add it directly to sizer
        if (option_set.size() == 1 && opt_group->label_width == 0 && option_set.front().opt.full_width &&
            option_set.front().opt.sidetext.size() == 0 && option_set.front().side_widget == nullptr &&
            line.get_extra_widgets().size() == 0)
        {
            height = m_bmp_blinking_sz.GetHeight() + m_v_gap;
            ctrl_lines.emplace_back(CtrlLine(height, this, line, true));
        }
        else if (opt_group->label_width != 0 && (!line.label.IsEmpty() || option_set.front().opt.gui_type == ConfigOptionDef::GUIType::legend) )
        {
            height = calculate_line_height(line);
            ctrl_lines.emplace_back(CtrlLine(height, this, line, false, opt_group->staticbox));
        }
        else
            assert(false);
    }
}

int OG_CustomCtrl::get_height(const Line& line)
{
    for (const auto& ctrl_line : ctrl_lines)
        if (&ctrl_line.og_line == &line)
            return ctrl_line.control_height();
        
    return 0;
}

wxPoint OG_CustomCtrl::get_client_rect_point(const wxPoint& pos)
{
    return ClientToScreen(pos);
}

void OG_CustomCtrl::set_ctrl_widget_tooltip_binding(CtrlLine& line)
{
    if (!is_active())
        return;

    if (!line.is_visible || line.og_line.is_separator() || line.draw_just_act_buttons || line.has_right_widget_binding) 
        return;

    const std::vector<Option>& option_set = line.og_line.get_options();

    for (const auto& opt : option_set)
    {
        Field* field = line.ctrl->opt_group->get_field(opt.opt_id);
        if (!field)
            continue;

        if (field->getSizer())
            continue;

        wxWindow* field_win = field->getWindow();
        if (field_win)
        {
            field_win->Bind(wxEVT_ENTER_WINDOW, &OG_CustomCtrl::CtrlLine::on_ctrl_widget_enter, &line);
            field_win->Bind(wxEVT_LEAVE_WINDOW, &OG_CustomCtrl::CtrlLine::on_ctrl_widget_leave, &line);

            line.has_right_widget_binding = true;

        }

    }

}

void OG_CustomCtrl::on_destroyed()
{
    ParameterSwitchTrace trace("Ctrl.retire", this);
    trace_state("Ctrl.retire.snapshot");
    if (!m_is_valid)
        return;

    // Stop callbacks before any fields or lines are released. Repeated cleanup is harmless.
    m_is_valid = false;
    if (m_header_actions)
        clear_header_interaction();
    for (CtrlLine& line : ctrl_lines)
    {
        const std::vector<Option>& option_set = line.og_line.get_options();

        for (const auto& opt : option_set)
        {
            Field* field = line.ctrl->opt_group->get_field(opt.opt_id);
            if (!field)
                continue;

            wxWindow* field_win = field->getWindow();
            if (field_win)
            {
                field_win->Unbind(wxEVT_ENTER_WINDOW, &OG_CustomCtrl::CtrlLine::on_ctrl_widget_enter, &line);
                field_win->Unbind(wxEVT_LEAVE_WINDOW, &OG_CustomCtrl::CtrlLine::on_ctrl_widget_leave, &line);
            }
        }
    }
    // Keep CtrlLine callback receivers alive until the window is destroyed.
    // Their Line references must no longer be used after detaching the group.
    opt_group = nullptr;
}

void OG_CustomCtrl::on_ctrl_widget_enter(wxMouseEvent& event)
{
    if (!is_active())
        return;

    const wxPoint pos = event.GetLogicalPosition(wxClientDC(this));
    for (CtrlLine& line : ctrl_lines)
    {
        if (!line.is_visible) continue;
        line.is_focused = line.rect_label.GetTop() >= pos.y && pos.y >= line.rect_label.GetBottom();
        if (line.is_focused)
        {
			if (line.og_line.get_options().size() > 0)
			{
				std::string markdowntip;
				markdowntip = line.og_line.label.empty()
					? line.og_line.get_options().front().opt_id : into_u8(line.og_line.label);
				markdowntip.erase(0, markdowntip.find_last_of('#') + 1);
				if (!markdowntip.empty())
				{
					wxString tooltip;
					if (!line.og_line.label_hyperlink.empty())
						tooltip = line.og_line.label_hyperlink + "\n\n";
					tooltip += line.og_line.label_tooltip;

					wxPoint pos2 = { line.rect_label.x, line.rect_label.y + 25 };
					pos2 = ClientToScreen(pos2);
					MarkdownTip::ShowTip(markdowntip, into_u8(tooltip), pos2);
				}

				wxString img = line.og_line.label_tooltip_img;
				std::string tooltip_img;
				tooltip_img = "process/";
				tooltip_img += wxGetApp().dark_mode() ? "dark/" : "light/";
				tooltip_img += img.ToStdString();
				tooltip_img += ".svg";

				std::string url = Slic3r::var(tooltip_img);
				fs::path    ph(url);
				if (!fs::exists(ph))
					tooltip_img = "";

				if (!tooltip_img.empty())
				{
				}
			}

            break;
        }
    }

    std::cout << "on enter";
}

void OG_CustomCtrl::on_ctrl_widget_leave(wxMouseEvent& event)
{
    if (!is_active())
        return;

    std::cout << "on leave";
    MarkdownTip::ShowTip("", "", {});
}

bool OG_CustomCtrl::uses_leading_action_layout(const Line& line)
{
    const auto* group = dynamic_cast<ConfigOptionsGroup*>(opt_group);
    const auto& options = line.get_options();
    if (group == nullptr || group->config_type() != Preset::TYPE_FILAMENT ||
        options.size() != 1 || opt_group->label_width == 0 || line.label.IsEmpty() ||
        line.widget || line.near_label_widget_win || line.extra_widget_sizer ||
        options.front().side_widget || !line.get_extra_widgets().empty() || options.front().opt.full_width)
        return false;
    Field* field = opt_group->get_field(options.front().opt_id);
    return field != nullptr && field->getWindow() != nullptr && field->getSizer() == nullptr &&
        !field->has_edit_ui() && (dynamic_cast<MultiVariantField*>(field) != nullptr ||
        options.front().opt.sidetext.empty() || field->combine_side_text());
}

static bool displays_automatic_value(const Line& line)
{
    return !line.automatic_value.empty() ||
           (line.has_options() && is_nozzle_type_auto_field(line.get_options().front().opt_id));
}

OG_CustomCtrl::FieldLayout OG_CustomCtrl::get_field_layout(const Line& line)
{
    const int label_x = label_column_start();
    const int label_width = line.label.IsEmpty() ? 0 :
        label_column_width(line);
    const int buttons_x = label_x + (label_width > 0 ? label_width + m_h_gap : 0);
    // Keep a slot even before the child action bitmaps are initialized.
    int buttons_width = m_bmp_blinking_sz.GetWidth() + m_h_gap;
#ifndef DISABLE_UNDO_SYS
    buttons_width += m_bmp_blinking_sz.GetWidth() + m_h_gap;
#endif
#ifndef DISABLE_BLINKING
    buttons_width += m_bmp_blinking_sz.GetWidth() + m_h_gap;
#endif
    Field* field = opt_group->get_field(line.get_options().front().opt_id);
    // Reserve every action slot, including empty icons, using the same bitmaps as render().
    auto include_buttons = [&](Field* child) {
        if (child == nullptr || child->undo_bitmap() == nullptr || child->undo_to_sys_bitmap() == nullptr)
            return;
        int row_width = get_bitmap_size(child->undo_bitmap()->bmp()).GetWidth() + m_h_gap;
#ifndef DISABLE_UNDO_SYS
        row_width += get_bitmap_size(child->undo_to_sys_bitmap()->bmp()).GetWidth() + m_h_gap;
#endif
#ifndef DISABLE_BLINKING
        row_width += get_bitmap_size(create_scaled_bitmap(child->blink() ? "blank_16" : "empty", this)).GetWidth() + m_h_gap;
#endif
        buttons_width = std::max(buttons_width, row_width);
    };
    if (auto* multi = dynamic_cast<MultiVariantField*>(field)) {
        const bool process = in_process_parameter_list(this) && !displays_automatic_value(line);
        int caption_width = 0;
        for (const auto& control : multi->controls()) {
            include_buttons(control.field.get());
            if (process && !control.label->GetLabel().empty())
                caption_width = std::max(caption_width, control.label->GetBestSize().x);
        }
        if (caption_width > 0)
            return {label_x, std::max(1, label_width - caption_width - FromDIP(10)),
                    buttons_x, buttons_x + buttons_width};
    } else {
        include_buttons(field);
    }
    if (uses_leading_action_layout(line)) {
        // Keep the original input column; reserve actions inside the label area.
        return {label_x, std::max(1, label_width - buttons_width),
                buttons_x - buttons_width, buttons_x};
    }
    return {label_x, label_width, buttons_x, buttons_x + buttons_width};
}

wxPoint OG_CustomCtrl::get_pos(const Line& line, Field* field_in/* = nullptr*/)
{
    // BBS: new layout
    wxCoord v_pos = 0;
    wxCoord h_pos = label_column_start();

    const int row_gap = in_process_parameter_list(this) ? m_v_gap : 0;
    auto correct_line_height = [row_gap](int& line_height, wxWindow* win)
    {
        if (win == nullptr)
            return;
        line_height = std::max(line_height, win->GetSize().GetHeight() + row_gap);
    };

    auto correct_horiz_pos = [this](int& h_pos, Field* field) {
        if (m_max_win_width > 0 && field->getWindow()) {
            int win_width = field->getWindow()->GetSize().GetWidth();
            if (dynamic_cast<CheckBox*>(field))
                win_width *= 0.5;
            h_pos += m_max_win_width - win_width;
        }
    };

    auto add_label_width = [&h_pos, this](CtrlLine &ctrl_line, wxString const & label, int label_width) {
        wxClientDC dc(this);
        dc.SetFont(m_font);
        auto checkDCstate = [this](const wxDC& dc, const wxString& label, const char* caller = nullptr) -> bool {
            bool ok = true; // 整体状态：默认通过

            // ===== 1. DC State Check =====
            if (!dc.IsOk()) {
                ok = false;
                BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Invalid DC state | Label: \"" << label << "\"";
                boost::log::core::get()->flush();
            }

            // ===== 2. Font State Check =====
            if (!dc.GetFont().IsOk()) {
                ok = false;
                BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Invalid font | Label: \"" << label << "\"";
                boost::log::core::get()->flush();
            }

            // ===== 3. Windows HDC Check =====
#ifdef __WXMSW__
            if (dc.GetHDC() == nullptr) {
                ok             = false;
                DWORD winError = ::GetLastError(); // 必须先取错误码
                try {
                    // 核心错误码
                    BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - HDC_NULL | WinErr: " << winError << " | Label: \"" << label
                                             << "\"";

                    // Self 窗口状态
                    if (HWND selfHwnd = (HWND) GetHandle(); selfHwnd != nullptr) {
                        BOOST_LOG_TRIVIAL(error)
                            << (caller ? caller : "") << " - Self: hwnd=0x" << std::hex << selfHwnd << std::dec
                            << " | IsWindow=" << (::IsWindow(selfHwnd) ? 1 : 0) << " | IsBeingDeleted=" << this->IsBeingDeleted()
                            << " | IsShown=" << this->IsShown() << " | Label: \"" << label << "\"";
                    } else {
                        BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Self: NULL_HANDLE | Label: \"" << label << "\"";
                    }

                    // 资源状态
                    try {
                        DWORD gdiCount  = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
                        DWORD userCount = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
                        BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Resources: GDI=" << gdiCount << " | USER=" << userCount
                                                 << " | Label: \"" << label << "\"";
                    } catch (...) {
                        BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - ResourceCheckFailed | Label: \"" << label << "\"";
                    }

                    // 线程验证
                    BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Thread: current=" << GetCurrentThreadId()
                                             << " | main=" << wxThread::GetMainId() << " | Label: \"" << label << "\"";

                    boost::log::core::get()->flush();

                    // 父窗口状态
                    if (wxWindow* parent = GetParent()) {
                        if (HWND parentHwnd = (HWND) parent->GetHandle(); parentHwnd != nullptr) {
                            BOOST_LOG_TRIVIAL(error)
                                << (caller ? caller : "") << " - Parent: hwnd=0x" << std::hex << parentHwnd << std::dec
                                << " | IsWindow=" << (::IsWindow(parentHwnd) ? 1 : 0) << " | IsBeingDeleted=" << parent->IsBeingDeleted()
                                << " | IsShown=" << parent->IsShown() << " | Label: \"" << label << "\"";
                        } else {
                            BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Parent: NULL_HANDLE | Label: \"" << label << "\"";
                        }
                    } else {
                        BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Parent: None | Label: \"" << label << "\"";
                    }
                    boost::log::core::get()->flush();

                    // 错误描述
                    if (winError != 0) {
                        char  errBuf[256] = {0};
                        DWORD fmtRet      = ::FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, winError, 0,
                                                             errBuf, sizeof(errBuf) - 1, NULL);
                        if (fmtRet > 0) {
                            for (char* p = errBuf; *p; ++p)
                                if (*p == '\r' || *p == '\n')
                                    *p = ' ';
                            BOOST_LOG_TRIVIAL(error)
                                << (caller ? caller : "") << " - ErrDesc: " << errBuf << " | Label: \"" << label << "\"";
                        } else {
                            BOOST_LOG_TRIVIAL(error)
                                << (caller ? caller : "") << " - ErrDesc: [FormatMessage failed] | Label: \"" << label << "\"";
                        }
                    }

                } catch (const std::bad_alloc&) {
                    ::OutputDebugStringA("HDC_NULL_LOG: std::bad_alloc\n");
                } catch (const std::exception& e) {
                    BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - LoggingException: " << e.what() << " | Label: \"" << label
                                             << "\"";
                } catch (...) {
                    ::OutputDebugStringA("HDC_NULL_LOG: Unknown exception\n");
                }
            }
#endif

            if (!ok)
                boost::log::core::get()->flush();
            return ok; // 全部流程完成后统一返回状态
        };

        checkDCstate(dc, label, __FUNCTION__);

        wxString multiline_text;
        auto size = Label::split_lines(dc, label_width, label, multiline_text);
        if (label_width > 0) size.x = label_width;
        h_pos += size.x + m_h_gap;
        if (ctrl_line.height < size.y)
            ctrl_line.height = size.y;
    };

    auto add_buttons_width = [&h_pos, this] (int blinking_button_width) {
        h_pos += action_column_count * blinking_button_width;
    };

    for (CtrlLine& ctrl_line : ctrl_lines) {
        if (&ctrl_line.og_line == &line)
        {
            // BBS: new layout
            // h_pos = m_bmp_mode_sz.GetWidth() + m_h_gap;
            if (line.near_label_widget_win) {
                wxSize near_label_widget_sz = line.near_label_widget_win->GetSize();
                if (field_in)
                    h_pos += near_label_widget_sz.GetWidth() + m_h_gap;
                else
                    break;
            }

            const std::vector<Option>& option_set = line.get_options();
            if (option_set.size() == 1) {
                Field* field = opt_group->get_field(option_set.front().opt_id);
                if (dynamic_cast<MultiVariantField*>(field) != nullptr || uses_leading_action_layout(line)) {
                    // Unit text belongs to the child control and must not select another layout.
                    h_pos = get_field_layout(line).panel_x;
                    ctrl_line.height = std::max(ctrl_line.height, calculate_line_height(line));
                    correct_line_height(ctrl_line.height, field->getWindow());
                    break;
                }
            }

            wxString label = line.label;
            if (opt_group->label_width != 0)
                add_label_width(ctrl_line, label, label_column_width(line));

            int blinking_button_width = m_bmp_blinking_sz.GetWidth() + m_h_gap;

            if (line.widget) {
                // Process action buttons share the same reset slot as value editors.
                if (in_process_parameter_list(this) && opt_group->option_label_at_right)
                    add_buttons_width(blinking_button_width);
#ifndef DISABLE_BLINKING
                h_pos += (line.has_undo_ui() ? 3 : 1) * blinking_button_width;
#endif

                for (auto child : line.widget_sizer->GetChildren())
                    if (child->IsWindow())
                        correct_line_height(ctrl_line.height, child->GetWindow());
                break;
            }

            if (opt_group->option_label_at_right) // BBS: position buttons at right
                add_buttons_width(blinking_button_width);

            // If we have a single option with no sidetext
            if (option_set.size() == 1 && option_set.front().opt.sidetext.size() == 0 &&
                option_set.front().side_widget == nullptr && line.get_extra_widgets().size() == 0)
            {
                // BBS: new layout
                // h_pos += 3 * blinking_button_width;
                Field* field = opt_group->get_field(option_set.front().opt_id);
                if (field == nullptr)
                    break;
                correct_line_height(ctrl_line.height, field->getWindow());
                correct_horiz_pos(h_pos, field);
                break;
            }

            bool is_multioption_line = option_set.size() > 1;
            for (const auto& opt : option_set) {
                if (!opt.toggle_visible)
                    continue;
                Field* field = opt_group->get_field(opt.opt_id);
                correct_line_height(ctrl_line.height, field->getWindow());

                if (!opt_group->option_label_at_right) { // BBS: position option label at right
                    const ConfigOptionDef& option = opt.opt;
                    // add label if any
                    if (is_multioption_line && !option.label.empty()) {
                        //!            To correct translation by context have to use wxGETTEXT_IN_CONTEXT macro from wxWidget 3.1.1
                        auto label = (option.label == L_CONTEXT("Top", "Layers") || option.label == L_CONTEXT("Bottom", "Layers")) ? _CTX(option.label, "Layers") :
                                                                                                                                     _(option.label);
                        // BBS
                        // label += ":";
                        add_label_width(ctrl_line, label, opt_group->sublabel_width * m_em_unit);
                        h_pos += 8;
                    }

                }

                if (field == field_in) {
                    correct_horiz_pos(h_pos, field);
                    break;
                }
                if (opt_group->split_multi_line) {// BBS
                    v_pos += (ctrl_line.height - m_v_gap + m_v_gap2) / std::max(size_t(1), line.visible_options_count());
                } else {
                    // BBS: new layout
                    h_pos += field->getWindow()->GetSize().x;
                    add_buttons_width(blinking_button_width);
                    if (option_set.size() == 1 && option_set.front().opt.full_width)
                        break;

                    // add sidetext if any
                    if (!field->combine_side_text() && (!opt.opt.sidetext.empty() || opt_group->sidetext_width > 0))
                        h_pos += opt_group->sidetext_width * m_em_unit + m_h_gap;

                    if (opt.opt_id != option_set.back().opt_id) //! istead of (opt != option_set.back())
                        h_pos += lround(0.6 * m_em_unit);
                }
            }
            break;
        }
        if (ctrl_line.is_visible)
            v_pos += ctrl_line.height;
    }

    return wxPoint(h_pos, v_pos);
}

// BBS: draw multi-line title
static void draw_title(wxDC& dc, wxPoint pos, const wxString& text, const wxColour* color, int width)
{
    wxString multiline_text;
    if (width > 0 && dc.GetTextExtent(text).x > width) {
        multiline_text = text;

        size_t idx = size_t(-1);
        size_t start = 0;
        for (size_t i = 0; i < multiline_text.Len(); i++)
        {
            if (multiline_text[i] == ' ')
            {
                if (dc.GetTextExtent(multiline_text.SubString(start, i)).x < width)
                    idx = i;
                else {
                    if (idx == size_t(-1))
                        idx = i;
                    multiline_text[idx] = '\n';
                    start = idx + 1;
                    idx = size_t(-1);
                }
            }
        }
        if (idx != size_t(-1))
            multiline_text[idx] = '\n';
    }

    if (!text.IsEmpty()) {
        const wxString& out_text = multiline_text.IsEmpty() ? text : multiline_text;
        wxCoord text_width, text_height;
        dc.GetMultiLineTextExtent(out_text, &text_width, &text_height);

        wxColour old_clr = dc.GetTextForeground();
        wxFont old_font = dc.GetFont();
        dc.SetTextForeground(color ? *color :
#ifdef _WIN32
            wxGetApp().get_label_clr_default());
#else
            wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOWTEXT));
#endif /* _WIN32 */
        dc.DrawText(out_text, pos);
        dc.SetTextForeground(old_clr);
        dc.SetFont(old_font);

        if (width < 1)
            width = text_width;
    }
}

void OG_CustomCtrl::OnPaint(wxPaintEvent&)
{
    ParameterSwitchTrace trace("Ctrl.paint", this, 5);
    trace_state("Ctrl.paint.snapshot");
    // Validate the paint region even when this retired window has queued paint events.
    wxPaintDC paint(this);
    if (!is_active())
        return;

    if (refresh_nozzle_mirror_context()) {
        if (!m_nozzle_mirror_refresh_pending) {
            m_nozzle_mirror_refresh_pending = true;
            wxWeakRef<OG_CustomCtrl> weak(this);
            CallAfter([weak] {
                if (weak && weak->is_active()) {
                    weak->m_nozzle_mirror_refresh_pending = false;
                    weak->recalculate_and_refresh();
                }
            });
        }
        return;
    }

    auto checkDCstate = [this](const wxDC& dc, const char* caller = nullptr) -> bool {
        bool ok = true; // 整体状态：默认通过

        // ===== 1. DC State Check =====
        if (!dc.IsOk()) {
            ok = false;
            BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Invalid DC state";
            boost::log::core::get()->flush();
        }

        // ===== 2. Font State Check =====
        if (!dc.GetFont().IsOk()) {
            ok = false;
            BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Invalid font";
            boost::log::core::get()->flush();
        }

        // ===== 3. Windows HDC Check =====
#ifdef __WXMSW__
        if (dc.GetHDC() == nullptr) {
            ok             = false;
            DWORD winError = ::GetLastError(); // 必须先取错误码
            try {
                // 核心错误码
                BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - HDC_NULL | WinErr: " << winError;

                // Self 窗口状态
                if (HWND selfHwnd = (HWND) GetHandle(); selfHwnd != nullptr) {
                    BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Self: hwnd=0x" << std::hex << selfHwnd << std::dec
                                             << " | IsWindow=" << (::IsWindow(selfHwnd) ? 1 : 0)
                                             << " | IsBeingDeleted=" << this->IsBeingDeleted() << " | IsShown=" << this->IsShown();
                } else {
                    BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Self: NULL_HANDLE";
                }

                // 资源状态
                try {
                    DWORD gdiCount  = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
                    DWORD userCount = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
                    BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Resources: GDI=" << gdiCount << " | USER=" << userCount;
                } catch (...) {
                    BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - ResourceCheckFailed";
                }

                // 线程验证
                BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Thread: current=" << GetCurrentThreadId()
                                         << " | main=" << wxThread::GetMainId();

                boost::log::core::get()->flush();

                                // 父窗口状态
                if (wxWindow* parent = GetParent()) {
                    if (HWND parentHwnd = (HWND) parent->GetHandle(); parentHwnd != nullptr) {
                        BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Parent: hwnd=0x" << std::hex << parentHwnd << std::dec
                                                 << " | IsWindow=" << (::IsWindow(parentHwnd) ? 1 : 0)
                                                 << " | IsBeingDeleted=" << parent->IsBeingDeleted() << " | IsShown=" << parent->IsShown();
                    } else {
                        BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Parent: NULL_HANDLE";
                    }
                } else {
                    BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - Parent: None";
                }
                boost::log::core::get()->flush();


                // 错误描述
                if (winError != 0) {
                    char  errBuf[256] = {0};
                    DWORD fmtRet = ::FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, winError, 0, errBuf,
                                                    sizeof(errBuf) - 1, NULL);
                    if (fmtRet > 0) {
                        for (char* p = errBuf; *p; ++p)
                            if (*p == '\r' || *p == '\n')
                                *p = ' ';
                        BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - ErrDesc: " << errBuf;
                    } else {
                        BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - ErrDesc: [FormatMessage failed]";
                    }
                }

            } catch (const std::bad_alloc&) {
                ::OutputDebugStringA("HDC_NULL_LOG: std::bad_alloc\n");
            } catch (const std::exception& e) {
                BOOST_LOG_TRIVIAL(error) << (caller ? caller : "") << " - LoggingException: " << e.what();
            } catch (...) {
                ::OutputDebugStringA("HDC_NULL_LOG: Unknown exception\n");
            }
        }
#endif

        return ok; // 全部流程完成后统一返回状态
    };
    bool res = checkDCstate(paint, __FUNCTION__);
    if (!res) {
        if (!ctrl_lines.empty()) {
            // 打印第一个ctrl_line的og_line信息
            const Slic3r::GUI::Line& first_og_line = ctrl_lines.front().og_line;
            BOOST_LOG_TRIVIAL(error) << "First line label: " << first_og_line.get_options().front().opt_id;
            boost::log::core::get()->flush();
        }
        static thread_local std::mt19937_64                    eng{std::random_device{}()};
        static thread_local std::uniform_int_distribution<int> dist(0, 3); // [0,3]
        if (dist(eng) != 0) {
            return;
        }
    }

    const wxRect dirty = GetUpdateRegion().GetBox();
#ifdef __WXMSW__
    // ScrollWindow exposes a strip of each group. Compose its gradient and
    // labels before the paint DC copies the invalid pixels to the screen.
    std::optional<wxBufferedDC> buffer;
    if (!dirty.IsEmpty() && (m_header_actions || in_process_parameter_list(this))) {
        buffer.emplace(&paint, GetClientSize());
        buffer->SetClippingRegion(dirty);
    }
    wxDC& dc = buffer ? static_cast<wxDC&>(*buffer) : paint;
#else
    wxDC& dc = paint;
#endif
    if (in_right_settings_panel(this) || preset_parameter_surface(this)) {
        if (!paint_settings_panel_background(dc, *this)) {
            dc.SetBackground(wxBrush(GetBackgroundColour()));
            dc.Clear();
        }
        dc.SetBackgroundMode(wxTRANSPARENT);
    }

    wxCoord h_pos = label_column_start();
    wxCoord v_pos = 0;
    // BBS: new layout
    if (!GetLabel().IsEmpty()) {
        BOOST_LOG_TRIVIAL(warning) << "!GetLabel().IsEmpty().";
        dc.SetFont(Label::Head_16);
        wxColour color = StateColor::darkModeColorFor("#283436");
        draw_title(dc, {0, v_pos}, GetLabel(), &color, h_pos);
        dc.SetFont(m_font);
    }
    for (CtrlLine& line : ctrl_lines) {
        if (!line.is_visible)
            continue;
        if (!dirty.IsEmpty() && v_pos >= dirty.GetBottom() + 1)
            break;
        if (dirty.IsEmpty() || v_pos + line.height >= dirty.GetTop())
            line.render(dc, h_pos, v_pos);
        v_pos += line.height;
    }
}

// A wheel scroll generates mouse motion as each section passes the pointer.
// Only the reset highlight changes, so leave the text and editors untouched.
void OG_CustomCtrl::update_reset_hover(const wxPoint& pos)
{
    if (pos == m_reset_hover_pos)
        return;
    const wxPoint previous = m_reset_hover_pos;
    m_reset_hover_pos = pos;
    for (const CtrlLine& line : ctrl_lines) {
        if (!line.is_visible)
            continue;
        for (wxRect icon : line.rects_undo_icon) {
            if (icon.Contains(previous) != icon.Contains(pos)) {
                icon.Inflate(std::min(FromDIP(2), m_h_gap));
                RefreshRect(icon, false);
            }
        }
    }
}

void OG_CustomCtrl::OnMotion(wxMouseEvent& event)
{
    ParameterSwitchTrace trace("Ctrl.motion", this, 5);
    trace_state("Ctrl.motion.snapshot");
    if (!is_active())
        return;
    
    if (m_header_actions) {
        update_header_hover(event.GetPosition());
        return;
    }

    const wxPoint pos = event.GetLogicalPosition(wxClientDC(this));
    const bool process = in_process_parameter_list(this);
    if (process)
        update_reset_hover(event.LeftIsDown() ? wxDefaultPosition : pos);
    wxString tooltip;
    std::string tooltip_img;
    std::string markdowntip;
    wxString	tooltip_title;
    wxString      tooltip_url;
    wxString      tooltip_content;
    wxString      tooltip_key;

    // BBS: markdown tip
    CtrlLine* focusedLine = nullptr;
    wxRect focused_rect;
    const auto* group = dynamic_cast<const ConfigOptionsGroup*>(opt_group);
    const bool printer_settings = group && group->config_type() == Preset::TYPE_PRINTER;
    // Clear the previous target even when the hit-test loop stops at an earlier line.
    for (CtrlLine& line : ctrl_lines) {
        line.is_focused = false;
        line.focused_option = -1;
    }

    for (CtrlLine& line : ctrl_lines) {
        if (!line.is_visible) continue;
        line.is_focused = !line.rect_label.IsEmpty() && is_point_in_rect(pos, line.rect_label);
        const bool over_summary = printer_settings && !line.og_line.context_tooltip.empty() &&
                                  !line.rect_auto_input.IsEmpty() && is_point_in_rect(pos, line.rect_auto_input);
        const auto& options = line.og_line.get_options();
        for (size_t i = 0; i < line.rects_option_label.size(); ++i) {
            if (!line.rects_option_label[i].Contains(pos))
                continue;
            // One option can have several nozzle captions with distinct availability.
            if (options.size() == 1) {
                auto* multi = dynamic_cast<MultiVariantField*>(opt_group->get_field(options.front().opt_id));
                if (multi && i < multi->controls().size())
                    tooltip = multi->controls()[i].unavailable_reason;
            } else if (i < options.size() && options[i].toggle_visible) {
                line.focused_option = int(i);
            }
            break;
        }
        if (!tooltip.empty())
            break;
        trace.note("HIT_TEST", " line=", &line.og_line, " focused=", line.is_focused);
        if (line.is_focused || line.focused_option >= 0 || over_summary) {
            const auto& option_set = line.og_line.get_options();
            if (option_set.empty())
                continue;
            const bool is_option = line.focused_option >= 0;
            const size_t option_idx = is_option ? size_t(line.focused_option) : 0;
            if (option_idx >= option_set.size())
                continue;
            const Line tip_line = is_option ? opt_group->create_single_option_line(option_set[option_idx]) : line.og_line;
            focused_rect = over_summary ? line.rect_auto_input : (is_option ? line.rects_option_label[option_idx] : line.rect_label);
            if (!tip_line.label_hyperlink.empty()) {
                tooltip = tip_line.label_hyperlink + "\n\n";
                tooltip_url = tip_line.label_hyperlink;
            }
            // Some grouped options (such as overhang levels) share the original line help.
            tooltip_content = tip_line.label_tooltip.IsEmpty() ? line.og_line.label_tooltip : tip_line.label_tooltip;
            if (!line.og_line.context_tooltip.empty())
                tooltip_content = line.og_line.context_tooltip + "\n\n" + tooltip_content;
            tooltip += tooltip_content;
            const std::string& opt_key = option_set[option_idx].opt_id;
            trace.note("FOCUSED_KEY", " key=", opt_key, " options=", option_set.size());
            // A group summary does not describe a single parameter.
            tooltip_key = is_option || option_set.size() == 1 ? opt_key : std::string();
            tooltip_title = line.og_line.label;
            if (is_option)
                tooltip_title += " / " + tip_line.label;
            //tooltip_title = line.og_line.get_options()[0].opt_id;

            if(line.og_line.get_options().size() > 0)
            {
                wxString img = tip_line.label_tooltip_img;
          /*      tooltip_img  = "process/";
                tooltip_img += wxGetApp().dark_mode() ? "dark/" : "light/";*/
                tooltip_img += img.ToStdString();
                //tooltip_img += ".svg";
                tooltip_img += wxGetApp().dark_mode() ? "" : "_light";
                std::string url_svg = Slic3r::var(tooltip_img + ".svg");
                std::string url_png = Slic3r::var(tooltip_img + ".png");
                fs::path    phSvg(url_svg);
                fs::path    phPng(url_png);
                if(tip_line.label_tooltip_img=="detect_narrow_internal_solid_infill")
                {
                    Field* field = opt_group->get_field(tip_line.label_tooltip_img);
                    if(field)
                    {
                        try{
                            auto value =  boost::any_cast<bool>(field->get_value());
                            if(!value)
                            {
                                tooltip_img = tooltip_img + "_unchecked";
                                phPng = Slic3r::var(tooltip_img + ".png");
                                phSvg = Slic3r::var(tooltip_img + ".svg");
                            }
                        } catch(const boost::bad_any_cast &e) {
      
                        }

                    }
                }
                if (!fs::exists(phSvg) && !fs::exists(phPng))
                    tooltip_img  = "";
            }
                
            // BBS: markdown tip
            focusedLine = &line;
            markdowntip = line.og_line.label.empty() 
                ? line.og_line.get_options().front().opt_id : into_u8(line.og_line.label);
            markdowntip.erase(0, markdowntip.find_last_of('#') + 1);
            // BBS
            break;
        }else{
            // BBS: Add null pointer check to prevent crash when opt_group is destroyed
            if (!opt_group) {
                BOOST_LOG_TRIVIAL(warning) << "OG_CustomCtrl::OnMotion: opt_group is null, skipping tooltip handling";
                break;
            }
            
            try {
                ConfigOptionsGroup* config_group = dynamic_cast<ConfigOptionsGroup*>(opt_group);
                if (!config_group) {
                    BOOST_LOG_TRIVIAL(warning) << "OG_CustomCtrl::OnMotion: Failed to cast opt_group to ConfigOptionsGroup";
                    break;
                }
                
                int type = config_group->config_type();
                if(type == Preset::TYPE_PRINT || type == Preset::TYPE_PLATE || type == Preset::TYPE_MODEL)
                {
                    if(line.og_line.get_options().size() > 0)
                    {
                        Field* field = opt_group->get_field(line.og_line.get_options().front().opt_id);
                        if(field)
                        {
                            wxWindow *w = field->getWindow();
                            if(w)
                            {
                                w->UnsetToolTip();
                                for (wxWindow* c : w->GetChildren())
                                    c->UnsetToolTip();
                            }
                        }
                    }
                }
            } catch (const std::exception& e) {
                BOOST_LOG_TRIVIAL(error) << "OG_CustomCtrl::OnMotion: Exception in tooltip handling: " << e.what();
                break;
            } catch (...) {
                BOOST_LOG_TRIVIAL(error) << "OG_CustomCtrl::OnMotion: Unknown exception in tooltip handling";
                break;
            }
            
        }

        size_t undo_icons_cnt = line.rects_undo_icon.size();
        assert(line.rects_undo_icon.size() == line.rects_undo_to_sys_icon.size());
        const std::vector<Option>& option_set = line.og_line.get_options();
        if (displays_automatic_value(line.og_line))
            continue; // Mode may have changed before repaint cleared old action rectangles.
        
        // BBS: Add null pointer check to prevent crash when opt_group is destroyed
        if (!opt_group) {
            BOOST_LOG_TRIVIAL(warning) << "OG_CustomCtrl::OnMotion: opt_group is null, skipping undo icon handling";
            break;
        }
        
        Field* first_field = option_set.empty() ? nullptr : opt_group->get_field(option_set.front().opt_id);
        auto* multi_variant = dynamic_cast<MultiVariantField*>(first_field);
        auto field_for_icon = [&option_set, multi_variant, this](size_t opt_idx) -> Field* {
            if (multi_variant != nullptr) {
                const auto& controls = multi_variant->controls();
                return opt_idx < controls.size() ? controls[opt_idx].field.get() : nullptr;
            }
            return opt_idx < option_set.size() ? opt_group->get_field(option_set[opt_idx].opt_id) : nullptr;
        };

        for (size_t opt_idx = 0; opt_idx < undo_icons_cnt; opt_idx++) {
            if (multi_variant == nullptr &&
                (opt_idx >= option_set.size() || !option_set[opt_idx].toggle_visible))
                continue;
            if (multi_variant != nullptr &&
                (opt_idx >= multi_variant->controls().size() ||
                 !multi_variant->is_index_available(multi_variant->controls()[opt_idx].opt_index)))
                continue;
            Field* icon_field = field_for_icon(opt_idx);
            if (icon_field != nullptr && !icon_field->is_enabled())
                continue;
            if (is_point_in_rect(pos, line.rects_undo_icon[opt_idx])) {
                if (Slic3r::get_logging_level() >= 5)
                    trace.note("UNDO_HIT", " index=", opt_idx, " field=", icon_field,
                               " field_tip=", icon_field ? static_cast<const void*>(icon_field->undo_tooltip()) : nullptr,
                               " line_tip=", static_cast<const void*>(line.og_line.undo_tooltip()));
                if (multi_variant == nullptr && line.og_line.has_undo_ui())
                    tooltip = *line.og_line.undo_tooltip();
                else if (icon_field != nullptr)
                    tooltip = *icon_field->undo_tooltip();
                break;
            }
            if (is_point_in_rect(pos, line.rects_undo_to_sys_icon[opt_idx])) {
                if (Slic3r::get_logging_level() >= 5)
                    trace.note("SYSTEM_UNDO_HIT", " index=", opt_idx, " field=", icon_field,
                               " field_tip=", icon_field ? static_cast<const void*>(icon_field->undo_to_sys_tooltip()) : nullptr,
                               " line_tip=", static_cast<const void*>(line.og_line.undo_to_sys_tooltip()));
                if (multi_variant == nullptr && line.og_line.has_undo_ui())
                    tooltip = *line.og_line.undo_to_sys_tooltip();
                else if (icon_field != nullptr)
                    tooltip = *icon_field->undo_to_sys_tooltip();
                break;
            }
            if (opt_idx < line.rects_edit_icon.size() && is_point_in_rect(pos, line.rects_edit_icon[opt_idx])) {
                if (icon_field != nullptr && icon_field->has_edit_ui())
                    tooltip = *icon_field->edit_tooltip();
                break;
            }
        }
        if (!tooltip.IsEmpty())
            break;
    }
    
    trace.note("TOOLTIP_LOOKUP", " focused_line=", focusedLine, " mouse_x=", pos.x, " mouse_y=", pos.y);
    ProcessTip* mdt = ProcessTip::processTip();
    trace.note("TOOLTIP_READY", " tip=", mdt);
    if(!focusedLine)
    {
        mdt->closeTip();
        if (!process)
            Refresh();
        return;
    }
    const wxPoint tip_anchor = ClientToScreen(wxPoint(0, focused_rect.y));
    wxPoint screenPos = ClientToScreen(focused_rect.GetPosition());
    mdt->setLineRect(wxRect(screenPos, focused_rect.GetSize()));
    // Set tooltips with information for each icon
    // BBS: markdown tip
    if (!markdowntip.empty()) {
        assert(focusedLine);
        

        int type = dynamic_cast<ConfigOptionsGroup*>(opt_group)->config_type();
        bool isShow = false;
        if(type == Preset::TYPE_PRINT || type == Preset::TYPE_PLATE || type == Preset::TYPE_MODEL)
        {
            isShow = ProcessTip::ShowTip(markdowntip, tooltip_title, tooltip_content, tooltip_key, tooltip_img, tooltip_url, tip_anchor, *this);
        }else{
            isShow = MarkdownTip::ShowTip(markdowntip, into_u8(tooltip), tip_anchor - wxPoint(FromDIP(ProcessTip::legacy_width_dip), 0));
        }

        if (isShow) {
            try {
                    ParamsPanel* params_panel = dynamic_cast<ParamsPanel*>(focusedLine->ctrl->GetGrandParent()->GetParent());
                    if (params_panel && params_panel->get_image_tooltip_panel()) {
                    wxGetApp().params_panel()->show_image_tooltip(tooltip_title,wxString(tooltip_img));
                    }
            } catch (...) {
                BOOST_LOG_TRIVIAL(warning) << "show image tool tip exception";
            }

            tooltip.clear();
            
        }
    }
    else {
        int type = dynamic_cast<ConfigOptionsGroup*>(opt_group)->config_type();
        bool isShow = false;
        if(type == Preset::TYPE_PRINT || type == Preset::TYPE_PLATE || type == Preset::TYPE_MODEL)
        {
            isShow = ProcessTip::ShowTip(markdowntip, tooltip_title, tooltip_content, tooltip_key, tooltip_img, tooltip_url,
                                         {tooltip.empty() ? 0 : 1, 0}, *this);
        }else{
            isShow = MarkdownTip::ShowTip(markdowntip, "", {tooltip.empty() ? 0 : 1, 0});
        }
    }

    trace.note("TOOLTIP_DONE");
    if (GetToolTipText() != tooltip)
        this->SetToolTip(tooltip);
    // BBS

    if (!process) {
        trace.note("REFRESH_BEGIN");
        Refresh();
        Update();
        trace.note("REFRESH_END");
    }
    event.Skip();
}

void OG_CustomCtrl::OnLeftDown(wxMouseEvent& event)
{
    if (!m_header_actions) {
        activate_at(event);
        return;
    }
    update_header_hover(event.GetPosition());
    if (m_header_hover != HeaderAction::Idle && !HasCapture()) {
        m_header_press = m_header_hover;
        CaptureMouse();
        Refresh(false);
    }
}

void OG_CustomCtrl::activate_at(wxMouseEvent& event)
{
    const bool active = is_active();
    // A retired group no longer owns valid Line references: never inspect them.
    bool trace_click = !active;
    if (active) {
        for (const CtrlLine& line : ctrl_lines) {
            if (!line.is_visible)
                continue;
            for (const Option& option : line.og_line.get_options())
                trace_click |= is_pa_reset_key(option.opt_id);
        }
    }
    ScopedPaResetTrace reset_scope(trace_click);
    ParameterSwitchTrace reset_trace("PAReset.mouse", this, trace_click ? 4 : 6);
    reset_trace.note("MOUSE_DOWN", " active=", active, " x=", event.GetX(), " y=", event.GetY());
    if (!active) {
        reset_trace.note("EXIT", " reason=inactive_group");
        return;
    }

    const wxPoint pos = event.GetLogicalPosition(wxClientDC(this));
    reset_trace.note("LOGICAL_POSITION", " x=", pos.x, " y=", pos.y);

    refresh_nozzle_mirror_context();
    for (CtrlLine& line : ctrl_lines) {
        if (!line.is_visible || !m_nozzle_mirror_enabled || !line.og_line.nozzle_diameter_mirror)
            continue;
        if (!line.rect_nozzle_mirror.IsEmpty() && is_point_in_rect(pos, line.rect_nozzle_mirror)) {
            line.nozzle_mirror_expanded = !line.nozzle_mirror_expanded;
            line.update_nozzle_mirror_height();
            recalculate_and_refresh();
            return;
        }
        // Preview boxes are painted read-only: never forward clicks to reset/help.
        for (const wxRect& rect : line.rects_nozzle_mirror_values)
            if (is_point_in_rect(pos, rect))
                return;
    }

    for (const CtrlLine& line : ctrl_lines) {
        if (!line.is_visible) continue;
        size_t undo_icons_cnt = line.rects_undo_icon.size();
        assert(line.rects_undo_icon.size() == line.rects_undo_to_sys_icon.size());

        const std::vector<Option>& option_set = line.og_line.get_options();
        if (displays_automatic_value(line.og_line))
            continue;
        const bool pa_line = !option_set.empty() && is_pa_reset_key(option_set.front().opt_id);
        Field* first_field = option_set.empty() ? nullptr : opt_group->get_field(option_set.front().opt_id);
        auto* multi_variant = dynamic_cast<MultiVariantField*>(first_field);
        auto field_for_icon = [&option_set, multi_variant, this](size_t opt_idx) -> Field* {
            if (multi_variant != nullptr) {
                const auto& controls = multi_variant->controls();
                return opt_idx < controls.size() ? controls[opt_idx].field.get() : nullptr;
            }
            return opt_idx < option_set.size() ? opt_group->get_field(option_set[opt_idx].opt_id) : nullptr;
        };

        for (size_t opt_idx = 0; opt_idx < undo_icons_cnt; opt_idx++) {
            if (pa_line) {
                Field* candidate = field_for_icon(opt_idx);
                const auto* control = multi_variant != nullptr && opt_idx < multi_variant->controls().size()
                    ? &multi_variant->controls()[opt_idx] : nullptr;
                const wxRect& undo = line.rects_undo_icon[opt_idx];
                const wxRect system = opt_idx < line.rects_undo_to_sys_icon.size()
                    ? line.rects_undo_to_sys_icon[opt_idx] : wxRect();
                reset_trace.note("ROW", " key=", option_set.front().opt_id,
                    " visible_row=", opt_idx, " source_index=", control != nullptr ? control->opt_index : -1,
                    " field=", candidate, " enabled=", candidate != nullptr && candidate->is_enabled(),
                    " available=", control != nullptr && multi_variant->is_index_available(control->opt_index),
                    " modified=", candidate != nullptr && candidate->m_is_modified_value,
                    " callback=", candidate != nullptr && bool(candidate->m_back_to_initial_value),
                    " undo=", undo.x, ",", undo.y, ",", undo.width, ",", undo.height,
                    " sys=", system.x, ",", system.y, ",", system.width, ",", system.height,
                    " hit_initial=", is_point_in_rect(pos, undo), " hit_system=", is_point_in_rect(pos, system));
            }
            if (multi_variant == nullptr &&
                (opt_idx >= option_set.size() || !option_set[opt_idx].toggle_visible))
                continue;
            if (multi_variant != nullptr &&
                (opt_idx >= multi_variant->controls().size() ||
                 !multi_variant->is_index_available(multi_variant->controls()[opt_idx].opt_index))) {
                if (pa_line) reset_trace.note("SKIP_ROW", " row=", opt_idx, " reason=unavailable_or_missing");
                continue;
            }
            Field* icon_field = field_for_icon(opt_idx);
            if (icon_field != nullptr && !icon_field->is_enabled()) {
                if (pa_line) reset_trace.note("SKIP_ROW", " row=", opt_idx, " reason=disabled_field");
                continue;
            }
            if (is_point_in_rect(pos, line.rects_undo_icon[opt_idx])) {
                reset_trace.note("HIT_INITIAL", " row=", opt_idx, " field=", icon_field);
                if (multi_variant != nullptr) {
                    if (icon_field != nullptr)
                        icon_field->on_back_to_initial_value();
                } else if (line.og_line.has_undo_ui()) {
                    if (ConfigOptionsGroup* conf_OG = dynamic_cast<ConfigOptionsGroup*>(line.ctrl->opt_group))
                        conf_OG->back_to_initial_value(option_set[opt_idx].opt_id);
                }
                else if (icon_field != nullptr)
                    icon_field->on_back_to_initial_value();
                event.Skip();
                return;
            }
            if (is_point_in_rect(pos, line.rects_undo_to_sys_icon[opt_idx])) {
                reset_trace.note("HIT_SYSTEM", " row=", opt_idx, " field=", icon_field);
                if (multi_variant != nullptr) {
                    if (icon_field != nullptr)
                        icon_field->on_back_to_sys_value();
                } else if (line.og_line.has_undo_ui()) {
                    if (ConfigOptionsGroup* conf_OG = dynamic_cast<ConfigOptionsGroup*>(line.ctrl->opt_group))
                        conf_OG->back_to_sys_value(option_set[opt_idx].opt_id);
                }
                else if (icon_field != nullptr)
                    icon_field->on_back_to_sys_value();
                event.Skip();
                return;
            }

            if (opt_idx < line.rects_edit_icon.size() && is_point_in_rect(pos, line.rects_edit_icon[opt_idx])) {
                if (icon_field != nullptr)
                    icon_field->on_edit_value();
                event.Skip();
                return;
            }
        }
    }
    reset_trace.note("NO_HIT");
#ifndef __linux__
    SetFocusIgnoringChildren();
#endif
}

void OG_CustomCtrl::OnLeaveWin(wxMouseEvent& event)
{
    if (m_header_actions) {
        update_header_hover(wxDefaultPosition);
        return;
    }
    if (!is_active())
        return;

    const bool process = in_process_parameter_list(this);
    if (process)
        update_reset_hover(wxDefaultPosition);
    for (CtrlLine& line : ctrl_lines) {
        line.is_focused = false;
        line.focused_option = -1;
    }

    // BBS: markdown tip
    MarkdownTip::ShowTip("", "", {});
    wxGetApp().params_panel()->show_image_tooltip("","");

    if (!process) {
        Refresh();
        Update();
    }
    event.Skip();
}

int OG_CustomCtrl::label_column_start() const
{
    if (!opt_group->title.IsEmpty() && (in_right_settings_panel(this) || preset_parameter_surface(this))) {
        if (const auto* header = dynamic_cast<const ::StaticLine*>(opt_group->stb))
            return header->GetTextInset();
    }
    return get_title_width() * m_em_unit;
}

int OG_CustomCtrl::label_column_width(const Line& line) const
{
    const int width = int(opt_group->label_width) * m_em_unit;
    if (width == 0)
        return 0;
    if (!in_right_settings_panel(this)) {
        if (!preset_parameter_surface(this))
            return width;
        // Move the label to the title's inset while keeping the input column in place.
        const int label_shift = label_column_start() - get_title_width() * m_em_unit;
        return std::max(1, width - label_shift);
    }

    const auto& options = line.get_options();
    // Every vertical process row shares one editor column, independent of the
    // group's label width, number of options, and number of nozzle variants.
    const bool stacked = opt_group->split_multi_line && opt_group->option_label_at_right;
    if (in_process_parameter_list(this) && !options.empty() && (options.size() == 1 || stacked) &&
        !line.label.IsEmpty() && !line.near_label_widget_win && !line.extra_widget_sizer &&
        !options.front().side_widget && line.get_extra_widgets().empty()) {
        const Field* field = opt_group->get_field(options.front().opt_id);
        const int sidebar_width = FromDIP(settings_card_width + 2 * settings_card_margin);
        const int content_inset = FromDIP(settings_card_margin + settings_content_inset);
        const int thumb_width = FromDIP(settings_process_scrollbar_thumb_width);
        const int thumb_x = sidebar_width - content_inset - settings_process_scrollbar_right_inset(*this) - thumb_width;
        // The scrollbar gutter and the group border must both fit before the thumb.
        const int scrollbar_gutter = FromDIP(settings_process_scrollbar_width) - thumb_width;
        const int input_gap = std::max(FromDIP(9), scrollbar_gutter + settings_process_group_inset_px + FromDIP(1));
        const int input_x = thumb_x - input_gap - FromDIP(settings_process_input_width) - settings_process_group_inset_px;
        const int actions_width = opt_group->option_label_at_right || dynamic_cast<const MultiVariantField*>(field) ?
            action_column_count * (m_bmp_blinking_sz.GetWidth() + m_h_gap) : 0;
        return std::max(1, input_x - label_column_start() - m_h_gap - actions_width);
    }

    // Keep the input column anchored as the label moves to the header inset.
    const int label_shift = label_column_start() - get_title_width() * m_em_unit;
    return std::max(1, width - FromDIP(8) - label_shift);
}

wxCoord OG_CustomCtrl::include_multi_variant_width(const CtrlLine& line, wxCoord width)
{
    if (!line.is_visible || line.draw_just_act_buttons)
        return width;
    const auto& options = line.og_line.get_options();
    if (options.size() != 1 || !options.front().toggle_visible)
        return width;
    auto* field = dynamic_cast<MultiVariantField*>(opt_group->get_field(options.front().opt_id));
    if (field == nullptr || field->getWindow() == nullptr)
        return width;

    // These panels are positioned manually, so the group's sizer cannot measure
    // their right edge. Their minimum size already includes labels and units.
    wxWindow* panel = field->getWindow();
    const int panel_width = std::max(panel->GetSize().x, panel->GetMinSize().x);
    return std::max(width, get_field_layout(line.og_line).panel_x + panel_width + m_h_gap);
}

wxSize OG_CustomCtrl::layout_size(int width, int height) const
{
    if (!m_header_actions)
        return wxSize(width, height);
    const Line& line = ctrl_lines.front().og_line;
    const Field* field = opt_group->get_field(line.get_options().front().opt_id);
    const bool two_actions = field && field->has_edit_ui() &&
        (line.undo_to_sys ? field->m_is_nonsys_value : field->m_is_modified_value);
    const int side = FromDIP(24);
    return wxSize(two_actions ? 2 * side : side, side);
}

void OG_CustomCtrl::use_header_layout()
{
    assert(ctrl_lines.size() == 1 && ctrl_lines.front().draw_just_act_buttons);
    m_header_actions = true;
    SetLabel(wxEmptyString); // StaticLine owns the title. Do not paint wxPanel's default label under the icons.
    SetMinSize(layout_size(0, 0));
    Hide();
    Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent& event) { update_header_hover(event.GetPosition()); });
    Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& event) {
        if (m_header_press == HeaderAction::Idle)
            return;
        update_header_hover(event.GetPosition());
        const bool activate = m_header_press == m_header_hover;
        // Release capture before an editor opens or a reset rebuilds the group.
        clear_header_interaction();
        if (activate)
            activate_at(event);
    });
    Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent&) {
        m_header_press = HeaderAction::Idle;
        update_header_hover(wxDefaultPosition);
    });
    Bind(wxEVT_SHOW, [this](wxShowEvent& event) {
        if (!event.IsShown())
            clear_header_interaction();
        event.Skip();
    });
}

void OG_CustomCtrl::clear_header_interaction()
{
    m_header_press = HeaderAction::Idle;
    if (HasCapture())
        ReleaseMouse();
    update_header_hover(wxDefaultPosition);
}

void OG_CustomCtrl::update_header_hover(const wxPoint& pos)
{
    HeaderAction action = HeaderAction::Idle;
    const wxString* tip = nullptr;
    if (is_active() && IsEnabled() && GetClientRect().Contains(pos)) {
        const CtrlLine& row = ctrl_lines.front();
        const Line& line = row.og_line;
        const Option& option = line.get_options().front();
        Field* field = opt_group->get_field(option.opt_id);
        if (row.is_visible && option.toggle_visible && !displays_automatic_value(line) && field && field->is_enabled()) {
            const auto& reset = line.undo_to_sys ? row.rects_undo_to_sys_icon : row.rects_undo_icon;
            const bool modified = line.undo_to_sys ? field->m_is_nonsys_value : field->m_is_modified_value;
            if (field->has_edit_ui() && !row.rects_edit_icon.empty() && row.rects_edit_icon.front().Contains(pos)) {
                action = HeaderAction::Edit;
                tip = field->edit_tooltip();
            } else if (modified && !reset.empty() && reset.front().Contains(pos)) {
                action = HeaderAction::Reset;
                const UndoValueUIManager& undo = line.has_undo_ui() ? static_cast<const UndoValueUIManager&>(line) : *field;
                tip = line.undo_to_sys ? undo.undo_to_sys_tooltip() : undo.undo_tooltip();
            }
        }
    }
    if (m_header_press != HeaderAction::Idle && action != m_header_press)
        action = HeaderAction::Idle;
    if (m_header_hover == action)
        return;
    m_header_hover = action;
    if (action == HeaderAction::Idle) {
        SetCursor(wxNullCursor);
        UnsetToolTip();
    } else {
        SetCursor(wxCursor(wxCURSOR_HAND));
        SetToolTip(tip && !tip->empty() ? *tip : _L("Reset"));
    }
    Refresh(false);
}

void OG_CustomCtrl::update_header_action_visibility()
{
    if (!m_header_actions || !is_active() || !opt_group->stb || !opt_group->stb->IsShown())
        return;

    const Line& line = ctrl_lines.front().og_line;
    const Field* field = opt_group->get_field(line.get_options().front().opt_id);
    const bool modified = field && (line.undo_to_sys ? field->m_is_nonsys_value : field->m_is_modified_value);
    const wxSize size = layout_size(0, 0);
    const bool resized = GetMinSize() != size;
    if (resized) {
        clear_header_interaction();
        SetMinSize(size);
    }
    if ((Show(modified || (field && field->has_edit_ui())) || resized) && GetContainingSizer())
        GetContainingSizer()->Layout();
}

bool OG_CustomCtrl::update_visibility(ConfigOptionMode mode)
{
    if (!is_active())
        return false;
    refresh_nozzle_mirror_context();

    // BBS: new layout
    wxCoord    h_pos = (ctrlWidth + get_title_width() - titleWidth + ctrlWidthExtra) * m_em_unit;
    wxCoord    h_pos2 = get_title_width() * m_em_unit;
    wxCoord    v_pos = 0;

    size_t invisible_lines = 0;
    for (CtrlLine& line : ctrl_lines) {
        line.update_visibility(mode);
        if (line.is_visible)
        {
            v_pos += (wxCoord)line.height;
            h_pos = include_multi_variant_width(line, h_pos);
            set_ctrl_widget_tooltip_binding(line);
        }
        else
            invisible_lines++;
    }
    // BBS: multi-line title
    SetFont(Label::Head_16);
    wxSize label_sz = GetTextExtent(GetLabel());
    SetFont(m_font);
    auto lineHeight = label_sz.y;
    while (label_sz.x > h_pos2) {
        label_sz.x -= h_pos2;
        label_sz.y += lineHeight;
    }
    if (v_pos < label_sz.y) v_pos = label_sz.y;

    //设置最小宽度
    int type = dynamic_cast<ConfigOptionsGroup*>(opt_group)->config_type();
    h_pos    = (type == Preset::TYPE_PRINT || type == Preset::TYPE_PLATE || type == Preset::TYPE_MODEL) ? h_pos : std::max(h_pos, FromDIP(700));
    SetMinSize(layout_size(h_pos, v_pos));
    Refresh(false); // Redraw labels/actions after changing per-option visibility.

    return invisible_lines != ctrl_lines.size();
}

void OG_CustomCtrl::update_line_height_for_field(const t_config_option_key& opt_id, bool refresh)
{
    if (!is_active())
        return;

    if (dynamic_cast<MultiVariantField*>(opt_group->get_field(opt_id)) == nullptr)
        return;
    for (CtrlLine& line : ctrl_lines) {
        const std::vector<Option>& options = line.og_line.get_options();
        if (options.size() == 1 && options.front().opt_id == opt_id) {
            line.update_multi_variant_height();
            if (refresh)
                recalculate_and_refresh();
            return;
        }
    }
}

void OG_CustomCtrl::recalculate_and_refresh()
{
    if (!is_active())
        return;

    refresh_nozzle_mirror_context();
    wxCoord height = 0;
    wxCoord width = (ctrlWidth + get_title_width() - titleWidth + ctrlWidthExtra) * m_em_unit;
    const int type = dynamic_cast<ConfigOptionsGroup*>(opt_group)->config_type();
    if (type != Preset::TYPE_PRINT && type != Preset::TYPE_PLATE && type != Preset::TYPE_MODEL)
        width = std::max(width, FromDIP(700));
    for (CtrlLine& line : ctrl_lines) {
        if (!line.is_visible)
            continue;
        line.correct_items_positions();
        height += line.height;
        width = include_multi_variant_width(line, width);
    }

    const wxSize min_size = layout_size(width, height);
    const bool size_changed = GetMinSize() != min_size;
    if (size_changed)
        SetMinSize(min_size);
    Refresh();
    if (size_changed)
        opt_group->on_ctrl_size_changed();
}

// BBS: call by Tab/Page
void OG_CustomCtrl::fixup_items_positions()
{
    ParameterSwitchTrace trace("Ctrl.fixup", this, 5);
    trace_state("Ctrl.fixup.snapshot");
    if (!is_active())
        return;

    if (GetParent() == nullptr || GetPosition().y + GetSize().y < GetParent()->GetSize().y)
        return;
    for (CtrlLine& line : ctrl_lines) {
        line.correct_items_positions();
    }
}

void OG_CustomCtrl::correct_window_position(wxWindow* win, const Line& line, Field* field/* = nullptr*/)
{
    wxPoint pos = get_pos(line, field);
    int line_height = get_height(line);
    if (opt_group->split_multi_line) { // BBS
        if (line.get_options().size() > 1)
            line_height = (line_height - m_v_gap + m_v_gap2) / std::max(size_t(1), line.visible_options_count());
    }
    pos.y += std::max(0, int(0.5 * (line_height - win->GetSize().y)));
    if (win->GetPosition() != pos)
        win->SetPosition(pos);
};

void OG_CustomCtrl::correct_widgets_position(wxSizer* widget, const Line& line, Field* field/* = nullptr*/) {
    auto children = widget->GetChildren();
    wxPoint line_pos = get_pos(line, field);
    int line_height = get_height(line);
    for (auto child : children)
        if (child->IsWindow()) {
            wxPoint pos = line_pos;
            wxSize  sz = child->GetWindow()->GetSize();
            pos.y += std::max(0, int(0.5 * (line_height - sz.y)));
            if (line.extra_widget_sizer && widget == line.extra_widget_sizer)
                pos.x += m_h_gap;
            if (child->GetWindow()->GetPosition() != pos)
                child->GetWindow()->SetPosition(pos);
            line_pos.x += sz.x + m_h_gap;
        } else if (child->IsSpacer()) {
            line_pos.x += child->GetSpacer().x + m_h_gap;
        }
};

void OG_CustomCtrl::init_max_win_width()
{
    if (opt_group->ctrl_horiz_alignment == wxALIGN_RIGHT && m_max_win_width == 0)
        for (CtrlLine& line : ctrl_lines) {
            if (int max_win_width = line.get_max_win_width();
                m_max_win_width < max_win_width)
                m_max_win_width = max_win_width;
        }
}

int OG_CustomCtrl::get_title_width() const
{
    if (!GetLabel().IsEmpty())
        return titleWidth;
    else
        return 2;
}

void OG_CustomCtrl::set_max_win_width(int max_win_width)
{
    if (m_max_win_width == max_win_width)
        return;
    m_max_win_width = max_win_width;
    for (CtrlLine& line : ctrl_lines)
        line.correct_items_positions();

    GetParent()->Layout();
}


void OG_CustomCtrl::msw_rescale()
{
    if (!is_active())
        return;

#ifdef __WXOSX__
    return;
#endif
    // BBS: new font
    m_font = Label::Body_13;
    SetFont(m_font);
    update_layout_metrics();

    //m_bmp_mode_sz = create_scaled_bitmap("mode_simple", this, wxOSX ? 10 : 12).GetSize();
    m_bmp_blinking_sz = create_scaled_bitmap("blank_16", this).GetSize();

    m_max_win_width = 0;

    wxCoord    h_pos  = (ctrlWidth + get_title_width() - titleWidth + ctrlWidthExtra) * m_em_unit;
    wxCoord    h_pos2 = get_title_width() * m_em_unit;
    wxCoord    v_pos = 0;
    for (CtrlLine& line : ctrl_lines) {
        line.msw_rescale();
        if (line.is_visible) {
            v_pos += (wxCoord)line.height;
            h_pos = include_multi_variant_width(line, h_pos);
        }
    }
    // BBS: multi-line title
    SetFont(Label::Head_16);
    wxSize label_sz = GetTextExtent(GetLabel());
    SetFont(m_font);
    auto lineHeight = label_sz.y;
    while (label_sz.x > h_pos2) {
        label_sz.x -= h_pos2;
        label_sz.y += lineHeight;
    }
    if (v_pos < label_sz.y) v_pos = label_sz.y;
    // Keep the same minimum width after DPI changes as after visibility updates.
    const int type = dynamic_cast<ConfigOptionsGroup*>(opt_group)->config_type();
    if (type != Preset::TYPE_PRINT && type != Preset::TYPE_PLATE && type != Preset::TYPE_MODEL)
        h_pos = std::max(h_pos, FromDIP(700));
    SetMinSize(layout_size(h_pos, v_pos));

    GetParent()->Layout();
    if (auto* scroll_window = dynamic_cast<wxScrolledWindow*>(GetParent()))
        scroll_window->FitInside();
}

void OG_CustomCtrl::sys_color_changed()
{
}

OG_CustomCtrl::CtrlLine::CtrlLine(  wxCoord         height,
                                    OG_CustomCtrl*  ctrl,
                                    const Line&     og_line,
                                    bool            draw_just_act_buttons /* = false*/,
                                    bool            draw_mode_bitmap/* = true*/):
    height(height),
    ctrl(ctrl),
    og_line(og_line),
    draw_just_act_buttons(draw_just_act_buttons),
    draw_mode_bitmap(draw_mode_bitmap)
{
    nozzle_mirror_base_height = height;
    for (size_t i = 0; i < og_line.get_options().size(); i++) {
        rects_undo_icon.emplace_back(wxRect());
        rects_undo_to_sys_icon.emplace_back(wxRect());
    }
}

int OG_CustomCtrl::CtrlLine::get_max_win_width()
{
    int max_win_width = 0;
    if (!draw_just_act_buttons) {
        const std::vector<Option>& option_set = og_line.get_options();
        for (const auto& opt : option_set) {
            Field* field = ctrl->opt_group->get_field(opt.opt_id);
            if (field && field->getWindow())
                max_win_width = field->getWindow()->GetSize().GetWidth();
        }
    }

    return max_win_width;
}

void OG_CustomCtrl::CtrlLine::correct_items_positions()
{
    if (draw_just_act_buttons || !is_visible)
        return;

    update_nozzle_mirror_height();
    if (og_line.near_label_widget_win)
        ctrl->correct_window_position(og_line.near_label_widget_win, og_line);
    if (og_line.widget_sizer)
        ctrl->correct_widgets_position(og_line.widget_sizer, og_line);
    if (og_line.extra_widget_sizer)
        ctrl->correct_widgets_position(og_line.extra_widget_sizer, og_line);

    const std::vector<Option>& option_set = og_line.get_options();
    for (const auto& opt : option_set) {
        if (!opt.toggle_visible)
            continue;
        Field* field = ctrl->opt_group->get_field(opt.opt_id);
        if (!field)
            continue;
        // Labeled process editors share the value column. Standalone editors
        // are sized by the section sizer and span the entire panel.
        if (opt.opt.multiline && opt.opt.full_width && field->getWindow() && in_process_parameter_list(ctrl)) {
            wxWindow* editor = field->getWindow();
            const wxSize size(ctrl->FromDIP(settings_process_input_width), editor->GetMinSize().y);
            if (editor->GetSize() != size)
                editor->SetSize(size);
            height = std::max(ctrl->calculate_line_height(og_line), size.y + ctrl->m_v_gap);
        }
        if (field->getSizer())
            ctrl->correct_widgets_position(field->getSizer(), og_line, field);
        else if (field->getWindow())
            ctrl->correct_window_position(field->getWindow(), og_line, field);
    }
}

void OG_CustomCtrl::CtrlLine::msw_rescale()
{
    // if we have a single option with no label, no sidetext
    if (draw_just_act_buttons)
        height = get_bitmap_size(create_scaled_bitmap("empty")).GetHeight();

    if (ctrl->opt_group->label_width != 0 && !og_line.label.IsEmpty()) {
        const std::vector<Option>& options = og_line.get_options();
        if (options.size() == 1 &&
            dynamic_cast<MultiVariantField*>(ctrl->opt_group->get_field(options.front().opt_id)) != nullptr) {
            update_multi_variant_height();
            correct_items_positions();
            return;
        }
        height = ctrl->calculate_line_height(og_line);
    }

    correct_items_positions();
}

void OG_CustomCtrl::CtrlLine::update_visibility(ConfigOptionMode mode)
{
    if (og_line.is_separator())
        return;
    const std::vector<Option>& option_set = og_line.get_options();

    const auto& option = option_set.front();
    is_visible = og_line.toggle_visible && option.opt.mode <= mode && og_line.visible_options_count() != 0;

    // Only type 2 development options require a vendor-specific visibility check.
    auto& app = wxGetApp();
    if (is_visible && !app.isAlpha() && app.getDevelopParamsType(option.opt_id) == "2" &&
        app.app_config->get("is_factory_mode") != "true" && app.preset_bundle->get_current_vendor_type() == VendorType::Creality)
        is_visible = false;

    if (draw_just_act_buttons)
        return;

    if (og_line.near_label_widget_win)
        og_line.near_label_widget_win->Show(is_visible);
    if (og_line.widget_sizer)
        og_line.widget_sizer->ShowItems(is_visible);
    if (og_line.extra_widget_sizer)
        og_line.extra_widget_sizer->ShowItems(is_visible);

    if (ctrl->opt_group->split_multi_line && option_set.size() > 1)
        height = ctrl->calculate_line_height(og_line);

    for (const auto& opt : option_set) {
        Field* field = ctrl->opt_group->get_field(opt.opt_id);
        if (!field)
            continue;
        const bool show = is_visible && opt.toggle_visible && og_line.automatic_value.empty() &&
                          !is_nozzle_type_auto_field(opt.opt_id);

        if (field->getSizer()) {
            auto children = field->getSizer()->GetChildren();
            for (auto child : children)
                if (child->IsWindow())
                    child->GetWindow()->Show(show);
        }
        else if (field->getWindow())
            field->getWindow()->Show(show);
    }

    correct_items_positions();
}

void OG_CustomCtrl::CtrlLine::render_separator(wxDC& dc, wxCoord v_pos)
{
    wxPoint begin(ctrl->m_h_gap, v_pos);
    wxPoint end(ctrl->GetSize().GetWidth() - ctrl->m_h_gap, v_pos);

    wxPen old_pen = dc.GetPen();
    // pen.SetColour(*wxLIGHT_GREY);
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.DrawLine(begin, end);
    dc.SetPen(old_pen);
}

void OG_CustomCtrl::CtrlLine::update_nozzle_mirror_height()
{
    if (!og_line.nozzle_diameter_mirror)
        return;
    nozzle_mirror_base_height = ctrl->calculate_line_height(og_line);
    const auto& options = og_line.get_options();
    if (options.size() == 1) {
        Field* field = ctrl->opt_group->get_field(options.front().opt_id);
        if (field != nullptr && field->getWindow() != nullptr) {
            wxWindow* window = field->getWindow();
            const int field_height = std::max(window->GetSize().y, window->GetBestSize().y);
            nozzle_mirror_base_height = std::max(nozzle_mirror_base_height, field_height +
                ((in_process_parameter_list(ctrl) || dynamic_cast<MultiVariantField*>(field) != nullptr) ? ctrl->m_v_gap : 0));
        }
    }
    if (!ctrl->m_nozzle_mirror_enabled) {
        nozzle_mirror_expanded = false;
        rect_nozzle_mirror = wxRect();
        rects_nozzle_mirror_values.clear();
    }
    height = nozzle_mirror_base_height *
        (ctrl->m_nozzle_mirror_enabled && nozzle_mirror_expanded ? 5 : 1);
}

// Match the native editor's geometry without changing its value or focus during paint.
static bool draw_readonly_input(wxDC& dc, wxWindow& parent, const wxRect& box, wxWindow* input,
                                const wxString& value, const wxString& unit = wxEmptyString)
{
    const wxTextCtrl* editor = nullptr;
    if (auto* text = dynamic_cast<::TextInput*>(input))
        editor = text->GetTextCtrl();
    else if (auto* spin = dynamic_cast<::SpinInput*>(input))
        editor = spin->GetTextCtrl();

    const int inset = parent.FromDIP(6);
    const wxRect edit = editor ? editor->GetRect() : wxRect();
    const bool painted = StaticBox::drawDisabledInputFrame(dc, parent, box, edit);
    const wxFont old_font = dc.GetFont();
    const wxColour old_ink = dc.GetTextForeground();
    dc.SetTextForeground(StaticBox::disabledInputTextColour());
    int right = box.x + box.width - inset;
    if (input && !unit.empty()) {
        dc.SetFont(input->GetFont());
        const wxSize extent = dc.GetTextExtent(unit);
        right -= extent.x;
        dc.DrawText(unit, right, box.y + (box.height - extent.y) / 2);
        right -= parent.FromDIP(2);
    }
    dc.SetFont(editor ? editor->GetFont() : Label::Body_14);
    // Auto has no spin buttons, so leave the same inset on integer and decimal rows.
    const int left = box.x + (unit.empty() || edit.IsEmpty() ? inset : edit.x);
    const wxString label = wxControl::Ellipsize(value, dc, wxELLIPSIZE_END, std::max(0, right - left));
    const int text_height = dc.GetTextExtent(label).y;
    const int top = edit.IsEmpty() ? (box.height - text_height) / 2 : edit.y + (edit.height - text_height) / 2;
    dc.DrawText(label, left, box.y + top);
    dc.SetTextForeground(old_ink);
    dc.SetFont(old_font);
    return painted;
}

void OG_CustomCtrl::CtrlLine::render_nozzle_mirrors(wxDC& dc, wxCoord h_pos, wxCoord v_pos, Field* field)
{
    rects_nozzle_mirror_values.clear();
    rect_nozzle_mirror = wxRect();
    if (!og_line.nozzle_diameter_mirror || !ctrl->m_nozzle_mirror_enabled || field == nullptr)
        return;

    const wxPoint center(h_pos - ctrl->FromDIP(9), v_pos + nozzle_mirror_base_height / 2);
    const int half = ctrl->FromDIP(8);
    rect_nozzle_mirror = wxRect(center.x - half, center.y - half, 2 * half, 2 * half);
    draw_parameter_chevron(dc, *ctrl, center, nozzle_mirror_expanded ? ParameterChevron::Down : ParameterChevron::Right);
    if (!nozzle_mirror_expanded)
        return;

    // Common widths use a one-row MultiVariantField in this UI. Align with its
    // actual child input, not the surrounding panel or its override checkbox.
    Field* value_field = field;
    if (auto* multi = dynamic_cast<MultiVariantField*>(field)) {
        if (multi->controls().size() != 1 || multi->controls().front().field == nullptr)
            return;
        value_field = multi->controls().front().field.get();
    }
    wxWindow* input = value_field->getWindow();
    if (input == nullptr)
        return;
    const auto* group = dynamic_cast<const ConfigOptionsGroup*>(ctrl->opt_group);
    const DynamicPrintConfig* config = group == nullptr ? nullptr : group->config();
    const auto& option = og_line.get_options().front();
    const std::string key = option.opt_id.substr(0, option.opt_id.find('#'));
    const bool is_height = key == "layer_height" || key == "initial_layer_print_height";
    // Inspect text without get_value(): that method can validate/edit a field
    // during paint. An empty field represents disagreeing multi-selection values.
    const auto* text_input = dynamic_cast<const ::TextInput*>(input);
    const wxTextCtrl* text = text_input == nullptr ? dynamic_cast<const wxTextCtrl*>(input) : text_input->GetTextCtrl();
    const bool blank = text != nullptr && text->GetValue().IsEmpty();
    const wxPoint input_pos = ctrl->ScreenToClient(input->ClientToScreen(wxPoint(0, 0)));
    const wxSize box = input->GetSize();
    const wxString unit = _(option.opt.sidetext);
    const wxFont old_font = dc.GetFont();
    const wxColour old_text = dc.GetTextForeground();
    dc.SetTextForeground(StaticBox::disabledInputTextColour());
    static constexpr double diameters[] = {0.2, 0.4, 0.6, 0.8};
    for (size_t row = 0; row < 4; ++row) {
        const double diameter = diameters[row];
        wxString value_text = wxString::FromUTF8("\xE2\x80\x94");
        if (!blank && config != nullptr) {
            try {
                double value;
                if (is_height) {
                    const auto* height_option = config->option<ConfigOptionFloat>(key);
                    if (height_option == nullptr)
                        throw ConfigurationError("Missing effective layer height");
                    double authored = height_option->value;
                    if (key == "initial_layer_print_height" && authored <= 0.) {
                        const auto* normal_height = config->option<ConfigOptionFloat>("layer_height");
                        if (normal_height == nullptr)
                            throw ConfigurationError("Missing inherited first layer height");
                        authored = normal_height->value;
                    }
                    value = authored * diameter / ctrl->m_primary_nozzle_diameter;
                } else {
                    value = Flow::resolve_extrusion_width_for_nozzle(key, *config,
                        ctrl->m_primary_nozzle_diameter, diameter, true);
                }
                if (std::isfinite(value))
                    value_text = double_to_string(value);
            } catch (const std::exception&) {
                // Mixed/temporarily incomplete local values have no single preview.
            }
        }
        const int row_y = v_pos + nozzle_mirror_base_height * int(row + 1);
        const int box_y = row_y + (nozzle_mirror_base_height - box.y) / 2;
        const wxString label = double_to_string(diameter) + "mm " + _L("nozzle");
        dc.SetFont(ctrl->m_font);
        const wxSize label_size = dc.GetTextExtent(label);
        dc.DrawText(label, h_pos + ctrl->FromDIP(14), row_y + (nozzle_mirror_base_height - label_size.y) / 2);
        const wxRect rect(input_pos.x, box_y, box.x, box.y);
        draw_readonly_input(dc, *ctrl, rect, input, value_text, unit);
        rects_nozzle_mirror_values.push_back(rect);
    }
    dc.SetFont(old_font);
    dc.SetTextForeground(old_text);
}

void OG_CustomCtrl::CtrlLine::render(wxDC& dc, wxCoord h_pos, wxCoord v_pos)
{
    ParameterSwitchTrace trace("Line.render", this, 5);
    trace.note("REFERENCES", " ctrl=", ctrl, " line=", &og_line);
    if (is_separator()) {
        render_separator(dc, v_pos);
        return;
    }

    if (!draw_just_act_buttons) {
        rect_label = wxRect();
        rects_option_label.assign(og_line.get_options().size(), wxRect());
    }
    Field* field = ctrl->opt_group->get_field(og_line.get_options().front().opt_id);
    trace.note("FIRST_FIELD", " key=", og_line.get_options().front().opt_id, " field=", field);

    const bool automatic = displays_automatic_value(og_line);
    if (showing_auto && !automatic && field != nullptr) {
        const bool show = is_visible && og_line.get_options().front().toggle_visible;
        if (field->getSizer() != nullptr)
            field->getSizer()->ShowItems(show);
        else if (field->getWindow() != nullptr)
            field->getWindow()->Show(show);
    }
    showing_auto = automatic;
    rect_auto_input = wxRect();
    if (automatic) {
        std::fill(rects_undo_icon.begin(), rects_undo_icon.end(), wxRect());
        std::fill(rects_undo_to_sys_icon.begin(), rects_undo_to_sys_icon.end(), wxRect());
        rects_edit_icon.clear();
        if (field != nullptr) {
            if (field->getSizer() != nullptr)
                field->getSizer()->ShowItems(false);
            else if (field->getWindow() != nullptr)
                field->getWindow()->Show(false);
        }
        const auto layout = ctrl->get_field_layout(og_line);
        draw_text(dc, wxPoint(layout.label_x, v_pos), og_line.label, nullptr, layout.label_width, true);
        // Hidden controls retain their layout. A variant panel can span several inputs.
        wxWindow* input = field ? field->getWindow() : nullptr;
        const int x = input && input->GetParent() == ctrl ? input->GetPosition().x : layout.panel_x;
        if (auto* variants = dynamic_cast<MultiVariantField*>(field)) {
            const auto& rows = variants->controls();
            input = rows.empty() || !rows.front().field ? nullptr : rows.front().field->getWindow();
        }
        wxSize size = input ? input->GetSize() : wxDefaultSize;
        if (size.x <= 0 || size.y <= 0)
            size = ctrl->FromDIP(wxSize(settings_process_input_width, settings_process_input_height));
        const wxRect box(x, v_pos + std::max(0, (control_height() - size.y) / 2), size.x, size.y);
        const wxString value = og_line.automatic_value.empty() ? _L("Auto") : og_line.automatic_value;
        if (draw_readonly_input(dc, *ctrl, box, input, value))
            rect_auto_input = box;
        return;
    }

    render_nozzle_mirrors(dc, h_pos, v_pos, field);
    if (auto* multi_variant = dynamic_cast<MultiVariantField*>(field)) {
        const auto& controls = multi_variant->controls();
        ensure_rects_size(controls.size());
        std::fill(rects_undo_icon.begin(), rects_undo_icon.end(), wxRect());
        std::fill(rects_undo_to_sys_icon.begin(), rects_undo_to_sys_icon.end(), wxRect());
        rects_edit_icon.clear();

        const auto layout = ctrl->get_field_layout(og_line);
        if (layout.label_width > 0) {
            wxColour blink_color = StateColor::darkModeColorFor("#15BF59");
            const wxColour* text_clr = field->blink() ? &blink_color : field->label_color();
            draw_text(dc, wxPoint(layout.label_x, v_pos), og_line.label, text_clr,
                      layout.label_width, true);
        }

        const bool process = in_process_parameter_list(ctrl);
        if (process)
            rects_option_label.assign(controls.size(), wxRect());
        for (size_t variant_idx = 0; variant_idx < controls.size(); ++variant_idx) {
            const MultiVariantField::VariantControl& control = controls[variant_idx];
            Field* variant_field = control.field.get();
            if (!variant_field || !control.row)
                continue;
            const wxPoint row_pos = ctrl->ScreenToClient(control.row->ClientToScreen(wxPoint(0, 0)));
            const int row_height = control.row->GetSize().y;
            if (process && !control.label->GetLabel().empty()) {
                const wxSize size = control.label->GetBestSize();
                const wxRect bounds(layout.buttons_x - ctrl->FromDIP(6) - size.x,
                                    row_pos.y + (row_height - size.y) / 2, size.x, size.y);
                wxDCFontChanger font(dc, control.label->GetFont());
                wxDCTextColourChanger colour(dc, control.label->GetForegroundColour());
                dc.DrawLabel(control.label->GetLabel(), bounds, wxALIGN_RIGHT | wxALIGN_CENTER_VERTICAL);
                rects_option_label[variant_idx] = bounds;
            }
            if (!multi_variant->is_index_available(control.opt_index) ||
                !variant_field->undo_to_sys_bitmap() || !variant_field->undo_bitmap())
                continue;
            const int bitmap_height = get_bitmap_size(variant_field->undo_bitmap()->bmp()).GetHeight();
            const wxPoint button_pos(layout.buttons_x, row_pos.y + std::max(0, (row_height - bitmap_height) / 2));
            if (trace_pa_reset(og_line.get_options().front().opt_id)) {
                ParameterSwitchTrace reset_trace("PAReset.render", variant_field);
                reset_trace.note("DRAW", " key=", og_line.get_options().front().opt_id,
                                 " index=", control.opt_index, " display_row=", variant_idx,
                                 " modified=", variant_field->m_is_modified_value,
                                 " nonsys=", variant_field->m_is_nonsys_value,
                                 " undo_to_sys=", og_line.undo_to_sys,
                                 " undo_icon=", variant_field->undo_bitmap()->name(),
                                 " sys_icon=", variant_field->undo_to_sys_bitmap()->name());
            }
            draw_act_bmps(dc, button_pos, *variant_field, variant_idx, true);
        }
        return;
    }

    if (draw_just_act_buttons) {
        rects_edit_icon.clear();
        if (field && field->undo_bitmap()) {
            if (ctrl->m_header_actions) {
                // Keep the edit target in place when committing the text causes
                // the reset action to appear (including on a focus change).
                const int side = ctrl->FromDIP(24);
                wxRect slot(0, (ctrl->GetClientSize().y - side) / 2, side, side);
                auto draw_action = [&](HeaderAction action, const wxBitmap& bitmap) {
                    if (ctrl->m_header_hover == action && ctrl->IsEnabled() && field->is_enabled()) {
                        if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)}) {
                            gc->SetPen(*wxTRANSPARENT_PEN);
                            gc->SetBrush(wxBrush(toolbar_button_feedback_colour(wxGetApp().dark_mode(), ctrl->m_header_press == action)));
                            gc->DrawRoundedRectangle(slot.x, slot.y, slot.width, slot.height, ctrl->FromDIP(4));
                        }
                    }
                    const wxSize icon = get_bitmap_size(bitmap);
                    dc.DrawBitmap(bitmap, slot.x + (side - icon.x) / 2, slot.y + (side - icon.y) / 2);
                };
                rects_undo_icon.assign(1, wxRect());
                rects_undo_to_sys_icon.assign(1, wxRect());
                if (field->has_edit_ui()) {
                    rects_edit_icon.push_back(slot);
                    draw_action(HeaderAction::Edit, *field->edit_bitmap());
                    slot.x += side;
                }
                if (og_line.undo_to_sys ? field->m_is_nonsys_value : field->m_is_modified_value) {
                    (og_line.undo_to_sys ? rects_undo_to_sys_icon : rects_undo_icon).front() = slot;
                    draw_action(HeaderAction::Reset, (og_line.undo_to_sys ? field->undo_to_sys_bitmap() : field->undo_bitmap())->bmp());
                }
                return;
            }
            const wxPoint pos = draw_act_bmps(dc, wxPoint(h_pos, v_pos), *field);
            if (field->has_edit_ui())
                draw_edit_bmp(dc, pos, *field->edit_bitmap());
        }
        return;
    }

    if (og_line.near_label_widget_win)
        h_pos += og_line.near_label_widget_win->GetSize().x + ctrl->m_h_gap;

    const std::vector<Option>& option_set = og_line.get_options();

    // Clear hit regions before drawing any actions. Leading actions are drawn
    // before the option loop, including fields with an inline unit label.
    ensure_rects_size(option_set.size());
    std::fill(rects_undo_icon.begin(), rects_undo_icon.end(), wxRect());
    std::fill(rects_undo_to_sys_icon.begin(), rects_undo_to_sys_icon.end(), wxRect());

    const bool leading_actions = ctrl->uses_leading_action_layout(og_line);
    const bool stacked_process = option_set.size() > 1 && ctrl->opt_group->split_multi_line &&
                                 ctrl->opt_group->option_label_at_right && in_process_parameter_list(ctrl);
    const auto option_label = [](const ConfigOptionDef& option) {
        return (option.label == L_CONTEXT("Top", "Layers") || option.label == L_CONTEXT("Bottom", "Layers")) ?
            _CTX(option.label, "Layers") : _(option.label);
    };
    int before_input = 0;
    if (stacked_process) {
        // Keep the whole stack's captions on the same side. A narrow sidebar
        // has no space for percentages or bridge labels after the editor.
        const wxFont old_font = dc.GetFont();
        dc.SetFont(Label::Body_14);
        int caption_width = 0;
        int editor_right = 0;
        for (const Option& opt : option_set) {
            if (!opt.toggle_visible)
                continue;
            if (Field* child = ctrl->opt_group->get_field(opt.opt_id); child && child->getWindow())
                editor_right = std::max(editor_right, child->getWindow()->GetRect().GetRight() + 1);
            if (!opt.opt.label.empty())
                caption_width = std::max(caption_width, dc.GetTextExtent(option_label(opt.opt)).x);
        }
        dc.SetFont(old_font);
        if (editor_right + ctrl->m_h_gap + caption_width > ctrl->GetClientSize().x)
            before_input = caption_width + ctrl->FromDIP(6);
    }
    wxString label = og_line.label;
    wxColour blink_color = StateColor::darkModeColorFor("#15BF59");
    if (ctrl->opt_group->label_width != 0 && !label.IsEmpty()) {
        const wxColour* text_clr = field ? field->label_color() : og_line.label_color();
        for (const Option& opt : option_set) {
            Field* field = ctrl->opt_group->get_field(opt.opt_id);
            if (field && field->blink()) {
                text_clr = &blink_color;
                break;
            }
        }

        const int width = leading_actions ? ctrl->get_field_layout(og_line).label_width :
                                           ctrl->label_column_width(og_line);
        before_input = std::min(before_input, width / 2);
        h_pos = draw_text(dc, wxPoint(h_pos, v_pos), label, text_clr, width - before_input, true) + before_input;
    }

    if (leading_actions) {
        const auto layout = ctrl->get_field_layout(og_line);
        if (field->is_enabled() && field->undo_to_sys_bitmap() != nullptr && field->undo_bitmap() != nullptr)
            draw_act_bmps(dc, wxPoint(layout.buttons_x, v_pos), *field);
        h_pos = layout.panel_x;
    }

    // If there's a widget, build it and set result to the correct position.
#ifndef DISABLE_BLINKING
    if (og_line.widget != nullptr) {
        draw_blinking_bmp(dc, wxPoint(h_pos, v_pos), og_line.blink);
        return;
    }
#endif

    // If we're here, we have more than one option or a single option with sidetext
    // so we need a horizontal sizer to arrange these things

    auto add_field_width = [&h_pos, &v_pos, this] (Field* field) {
        if (field) {
            if (field->getSizer())
            {
                auto children = field->getSizer()->GetChildren();
                for (auto child : children)
                    if (child->IsWindow())
                        h_pos += child->GetWindow()->GetSize().x + ctrl->m_h_gap;
            }
            else if (field->getWindow()) {
                h_pos += field->getWindow()->GetSize().x + ctrl->m_h_gap;
            }
        }
    };

    auto draw_buttons = [&h_pos, &dc, &v_pos, this, leading_actions](Field* field, size_t bmp_rect_id = 0) {
        if (leading_actions)
            return;
        if (field && field->is_enabled() && field->undo_to_sys_bitmap()) {
            h_pos = draw_act_bmps(dc, wxPoint(h_pos, v_pos), *field, bmp_rect_id).x;
        }
#ifndef DISABLE_BLINKING
        else if (field && !field->undo_to_sys_bitmap() && field->blink()) 
            draw_blinking_bmp(dc, wxPoint(h_pos, v_pos), field->blink());
#endif
    };

    wxCoord h_pos2 = h_pos;
    const bool resize_full_width = option_set.size() == 1 && option_set.front().opt.full_width &&
        field && field->getWindow() && !in_process_parameter_list(ctrl);
    if (resize_full_width)
    {
        std::string str = field->m_opt.label;
        if (str == "Weight limit speed and acceleration" 
        || str == "Height limit speed and acceleration"
        || str == "Flow Temperature Graph")
        {
            field->getWindow()->SetSize(ctrl->GetSize().x - h_pos2 - ctrl->m_em_unit * 3, -1);
        }
    }
    // If we have a single option with no sidetext just add it directly to the grid sizer
    if (option_set.size() == 1 && option_set.front().opt.sidetext.size() == 0 &&
        option_set.front().side_widget == nullptr && og_line.get_extra_widgets().size() == 0)
    {
        // BBS: new layout
        if (ctrl->opt_group->option_label_at_right)
            draw_buttons(field);
        add_field_width(field);
        wxCoord h_pos3 = h_pos;
        if (!ctrl->opt_group->option_label_at_right)
            draw_buttons(field);
        // update width for full_width fields
        if (resize_full_width) {
            wxWindow* editor = field->getWindow();
            const int width = ctrl->GetSize().x - h_pos2 + h_pos3 - h_pos - ctrl->m_em_unit * 3;
            if (width > 0 && width != editor->GetSize().x)
                editor->SetSize(width, -1);
        }
        return;
    }

    bool is_multioption_line = option_set.size() > 1;
    for (size_t option_idx = 0; option_idx < option_set.size(); ++option_idx) {
        const Option& opt = option_set[option_idx];
        if (!opt.toggle_visible)
            continue;
        field = ctrl->opt_group->get_field(opt.opt_id);
        trace.note("FIELD", " key=", opt.opt_id, " field=", field);
        const ConfigOptionDef& option = opt.opt;
        if (ctrl->opt_group->option_label_at_right)
            draw_buttons(field, option_idx);
        if (ctrl->opt_group->option_label_at_right) // BBS
            add_field_width(field);
        // add label if any
        if (is_multioption_line && !option.label.empty()) {
            label = option_label(option);
            int caption_width = ctrl->opt_group->sublabel_width * ctrl->m_em_unit;
            if (stacked_process && field && field->getWindow()) {
                if (before_input) {
                    // Align each caption's right edge to the reset column, including across stacks.
                    wxCoord text_width;
                    dc.GetTextExtent(label, &text_width, nullptr, nullptr, nullptr, &Label::Body_14);
                    const int gap = ctrl->FromDIP(6);
                    caption_width = std::min(text_width, before_input - gap);
                    h_pos = h_pos2 - gap - caption_width;
                } else {
                    h_pos = field->getWindow()->GetRect().GetRight() + 1 + ctrl->m_h_gap;
                    caption_width = ctrl->GetClientSize().x - h_pos;
                }
            }

            wxColor c = StateColor::darkModeColorFor("#6B6B6B");
            h_pos = draw_text(dc, wxPoint(h_pos, v_pos), label, field ? (field->blink() ? &blink_color : &c) : nullptr,
                              caption_width, false, &rects_option_label[option_idx]);
            h_pos += 8;
        }

        // BBS: new layout
        // add field
        if (option_set.size() == 1 && option_set.front().opt.full_width)
            break;
        if (!ctrl->opt_group->option_label_at_right) // BBS
            add_field_width(field);
        // add sidetext if any
        // BBS: new layout
        wxCoord offset = 0;
        if (!field->combine_side_text() && (!option.sidetext.empty() || ctrl->opt_group->sidetext_width > 0)) {
            wxCoord h_pos2 = h_pos + dc.GetTextExtent(_(option.sidetext)).x;
            h_pos = draw_text(dc, wxPoint(h_pos, v_pos), _(option.sidetext), nullptr, ctrl->opt_group->sidetext_width * ctrl->m_em_unit);
            offset = h_pos - h_pos2;
        }
        // BBS: new layout
        if (!ctrl->opt_group->option_label_at_right) {
            offset -= ctrl->m_h_gap; h_pos -= offset;
            draw_buttons(field, option_idx);
            h_pos += offset;
        }

        if (opt.opt_id != option_set.back().opt_id) //! istead of (opt != option_set.back())
            h_pos += lround(0.6 * ctrl->m_em_unit);

        if (ctrl->opt_group->split_multi_line) { // BBS
            v_pos += (height - ctrl->m_v_gap + ctrl->m_v_gap2) / std::max(size_t(1), og_line.visible_options_count());
            h_pos = h_pos2;
        }
    }
    
}

wxCoord OG_CustomCtrl::CtrlLine::draw_text(wxDC &dc, wxPoint pos, const wxString &text, const wxColour *color, int width, bool is_main/* = false*/, wxRect* text_rect/* = nullptr*/)
{
    const wxCoord height = control_height();
    const wxFont old_font = dc.GetFont();
    dc.SetFont(Label::Body_14);

    wxString multiline_text;
    auto size = Label::split_lines(dc, width, text, multiline_text);

    if (!text.IsEmpty()) {
        const wxString& out_text = multiline_text.IsEmpty() ? text : multiline_text;

        if (ctrl->opt_group->split_multi_line && !is_main) { // BBS
            const std::vector<Option> &option_set = og_line.get_options();
            pos.y = pos.y + lround(((height - ctrl->m_v_gap + ctrl->m_v_gap2) / std::max(size_t(1), og_line.visible_options_count()) - size.y) / 2);
        } else {
            pos.y = pos.y + lround((height - size.y) / 2);
        }
        const wxRect bounds(pos, wxSize(size.x, size.y));
        if (is_main)
            rect_label = bounds;
        if (text_rect != nullptr)
            *text_rect = bounds;

        wxColour old_clr = dc.GetTextForeground();
        dc.SetTextForeground(color ? *color :
#ifdef _WIN32
            wxGetApp().get_label_clr_default());
#else
            wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOWTEXT));
#endif /* _WIN32 */
        dc.DrawText(out_text, pos);
        dc.SetTextForeground(old_clr);

        if (width < 1)
            width = size.x;
    }

    dc.SetFont(old_font);
    return pos.x + width + ctrl->m_h_gap;
}

wxPoint OG_CustomCtrl::CtrlLine::draw_blinking_bmp(wxDC& dc, wxPoint pos, bool is_blinking)
{
    const wxCoord height = control_height();
    wxBitmap bmp_blinking = create_scaled_bitmap(is_blinking ? "blank_16" : "empty", ctrl);
    wxCoord h_pos = pos.x;
    wxCoord v_pos = pos.y + lround((height - get_bitmap_size(bmp_blinking).GetHeight()) / 2);

    dc.DrawBitmap(bmp_blinking, h_pos, v_pos);

    int bmp_dim = get_bitmap_size(bmp_blinking).GetWidth();

    h_pos += bmp_dim + ctrl->m_h_gap;
    return wxPoint(h_pos, v_pos);
}

wxPoint OG_CustomCtrl::CtrlLine::draw_act_bmps(wxDC& dc, wxPoint pos, Field& field, size_t rect_id, bool skip_vertical_adjust)
{
    const wxBitmap& bmp_undo_to_sys = field.undo_to_sys_bitmap()->bmp();
    const wxBitmap& bmp_undo = field.undo_bitmap()->bmp();
    const wxCoord height = control_height();
#ifndef DISABLE_BLINKING
    pos = draw_blinking_bmp(dc, pos, field.blink());
#else
    if (!skip_vertical_adjust) {
        if (ctrl->opt_group->split_multi_line) { // BBS
            const std::vector<Option> &option_set = og_line.get_options();
            if (option_set.size() > 1)
                pos.y += lround(((height - ctrl->m_v_gap + ctrl->m_v_gap2) / std::max(size_t(1), og_line.visible_options_count()) - get_bitmap_size(bmp_undo).GetHeight()) / 2);
            else
                pos.y += lround((height - get_bitmap_size(bmp_undo).GetHeight()) / 2);
        } else {
            pos.y += lround((height - get_bitmap_size(bmp_undo).GetHeight()) / 2);
        }
    }
#endif
    wxCoord h_pos = pos.x;
    wxCoord v_pos = pos.y;

#ifndef DISABLE_UNDO_SYS
    //BBS: GUI refactor
    dc.DrawBitmap(bmp_undo_to_sys, h_pos, v_pos);

    int bmp_dim = get_bitmap_size(bmp_undo_to_sys).GetWidth();
    rects_undo_to_sys_icon[rect_id] = wxRect(h_pos, v_pos, bmp_dim, bmp_dim);

    h_pos += bmp_dim + ctrl->m_h_gap;
#endif
    const int icon_size = get_bitmap_size(bmp_undo).GetWidth();
    wxRect& rect = og_line.undo_to_sys ? rects_undo_to_sys_icon[rect_id] : rects_undo_icon[rect_id];
    rect = wxRect(h_pos, v_pos, icon_size, icon_size);
    if (!og_line.undo_to_sys && field.m_is_modified_value && rect.Contains(ctrl->m_reset_hover_pos) &&
        field.is_enabled() && ctrl->IsEnabled() && in_process_parameter_list(ctrl)) {
        wxRect feedback = rect;
        feedback.Inflate(std::min(ctrl->FromDIP(2), ctrl->m_h_gap));
        if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)}) {
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(wxBrush(toolbar_button_feedback_colour(wxGetApp().dark_mode(), false)));
            gc->DrawRoundedRectangle(feedback.x, feedback.y, feedback.width, feedback.height, ctrl->FromDIP(4));
        }
    }
    dc.DrawBitmap(og_line.undo_to_sys ? bmp_undo_to_sys : bmp_undo, h_pos, v_pos);
    h_pos += icon_size + ctrl->m_h_gap;

    return wxPoint(h_pos, v_pos);
}

void OG_CustomCtrl::CtrlLine::ensure_rects_size(size_t size)
{
    rects_undo_icon.resize(size, wxRect());
    rects_undo_to_sys_icon.resize(size, wxRect());
}

wxCoord OG_CustomCtrl::CtrlLine::draw_edit_bmp(wxDC &dc, wxPoint pos, const wxBitmap& bmp_edit)
{
    const wxCoord h_pos = pos.x + ctrl->m_h_gap;
    const wxCoord v_pos = pos.y;
    const int bmp_w = bmp_edit.GetWidth();
    rects_edit_icon.emplace_back(wxRect(h_pos, v_pos, bmp_w, bmp_w));

    dc.DrawBitmap(bmp_edit, h_pos, v_pos);

    return h_pos + bmp_w + ctrl->m_h_gap;
}

void OG_CustomCtrl::CtrlLine::on_ctrl_widget_enter(wxMouseEvent& event)
{
    ParameterSwitchTrace trace("Line.mouse_enter", this, 5);
    trace.note("REFERENCES", " ctrl=", ctrl, " line=", &og_line);
    if (ctrl != nullptr) ctrl->trace_state("Line.mouse_enter.snapshot");
    if (ctrl == nullptr || !ctrl->is_active())
        return;

    if (this->og_line.get_options().size() > 0)
    {
        wxString tooltip;
        std::string markdowntip;
        wxString	tooltip_title = this->og_line.label;
        markdowntip = this->og_line.label.empty()
            ? this->og_line.get_options().front().opt_id : into_u8(this->og_line.label);
        markdowntip.erase(0, markdowntip.find_last_of('#') + 1);
        if (!markdowntip.empty()) 
        {
            if (!this->og_line.label_hyperlink.empty())
                tooltip = this->og_line.label_hyperlink + "\n\n";
            tooltip += this->og_line.label_tooltip;

            wxPoint pos2 = { this->rect_label.x, this->rect_label.y + 25 };
            pos2 = this->ctrl->get_client_rect_point(pos2);

            int type = dynamic_cast<ConfigOptionsGroup*>(this->ctrl->opt_group)->config_type();
            if(!(type == Preset::TYPE_PRINT || type == Preset::TYPE_PLATE || type == Preset::TYPE_MODEL))
            {
                MarkdownTip::ShowTip(markdowntip, into_u8(tooltip), pos2);
            }
            
        }

        wxString img = this->og_line.label_tooltip_img;
        std::string tooltip_img;
        tooltip_img = "process/";
        tooltip_img += wxGetApp().dark_mode() ? "dark/" : "light/";
        tooltip_img += img.ToStdString();
        tooltip_img += ".svg";

        std::string url = Slic3r::var(tooltip_img);
        fs::path    ph(url);
        if (!fs::exists(ph))
            tooltip_img = "";

        try {
                ParamsPanel* params_panel = dynamic_cast<ParamsPanel*>(this->ctrl->GetGrandParent()->GetParent());
                if (params_panel && params_panel->get_image_tooltip_panel()) {
                wxGetApp().params_panel()->show_image_tooltip(tooltip_title,wxString(tooltip_img));
            }
        } catch (...) {
            BOOST_LOG_TRIVIAL(warning) << "show image tool tip exception";
        }

    }

    // event.Skip();
    // this->ctrl->Refresh();
    // this->ctrl->Update();
    
}

void OG_CustomCtrl::CtrlLine::on_ctrl_widget_leave(wxMouseEvent& event)
{
    ParameterSwitchTrace trace("Line.mouse_leave", this, 5);
    trace.note("REFERENCES", " ctrl=", ctrl, " line=", &og_line);
    if (ctrl == nullptr || !ctrl->is_active())
        return;

    // BBS: markdown tip
    std::cout << "on leave";
    //MarkdownTip::ShowTip("", "", {});

    // event.Skip();
    // this->ctrl->Refresh();
    // this->ctrl->Update();
    
}

void OG_CustomCtrl::CtrlLine::update_multi_variant_height()
{
    const std::vector<Option>& options = og_line.get_options();
    if (options.size() != 1)
        return;
    auto* field = dynamic_cast<MultiVariantField*>(ctrl->opt_group->get_field(options.front().opt_id));
    if (field == nullptr || field->getWindow() == nullptr)
        return;

    const int label_height = ctrl->calculate_line_height(og_line);
    const int field_height = std::max(field->getWindow()->GetSize().y, field->getWindow()->GetBestSize().y);
    height = std::max(label_height, field_height + ctrl->m_v_gap);
    update_nozzle_mirror_height();
}

} // GUI
} // Slic3r
