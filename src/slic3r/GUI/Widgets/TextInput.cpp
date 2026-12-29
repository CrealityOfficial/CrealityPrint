#include "TextInput.hpp"
#include "ComboBox.hpp"
#include "InputMetrics.hpp"
#include "ControlAppearance.hpp"
#include "DialogWindow.hpp"
#include "../GUI_App.hpp"
#include "../SidebarLayout.hpp"
#include "../OG_CustomCtrl.hpp"
#include "Label.hpp"
#include "TextCtrl.h"
#include "slic3r/GUI/Widgets/Label.hpp"

#include <wx/dcclient.h>
#include <wx/dcgraph.h>
#include <wx/image.h>
#include <wx/region.h>
#include <boost/log/trivial.hpp>

BEGIN_EVENT_TABLE(TextInput, wxPanel)

EVT_PAINT(TextInput::paintEvent)

END_EVENT_TABLE()

namespace {

constexpr int settings_dropdown_arrow_size = 16;

wxRect settings_dropdown_arrow_rect(const ComboBox* combo)
{
    if (!combo || (combo->GetWindowStyle() & CB_NO_DROP_ICON))
        return {};

    bool in_process_section = false;
    const wxWindow* parent = combo->GetParent();
    for (; parent && !parent->IsTopLevel(); parent = parent->GetParent()) {
        const auto& name = parent->GetName();
        in_process_section |= name == "right_settings_process_content" || name == "right_settings_preset_header";
        if (name == "right_settings_panel") {
            if (!in_process_section)
                return {};
            break;
        }
    }
    if (!parent || (parent->IsTopLevel() &&
                    (!Slic3r::GUI::DialogStyle::IsStyled(parent) || !combo->uses_default_drop_icon())))
        return {};

    const wxSize size = combo->GetClientSize();
    const int arrow_size = combo->FromDIP(settings_dropdown_arrow_size);
    return wxRect(size.x - combo->FromDIP(4) - arrow_size, (size.y - arrow_size) / 2, arrow_size, arrow_size);
}

} // namespace

/*
 * Called by the system of by wxWidgets when the panel needs
 * to be redrawn. You can also trigger this call by
 * calling Refresh()/Update().
 */

TextInput::TextInput()
    : label_color(std::make_pair(0x909090, (int) StateColor::Disabled),
                 std::make_pair(0x6B6B6B, (int) StateColor::Normal))
    , text_color(std::make_pair(0x909090, (int) StateColor::Disabled),
                 std::make_pair(0x262E30, (int) StateColor::Normal))
{
    radius = 4;
    border_width = 1;
    border_color = StateColor(std::make_pair(0xDBDBDB, (int) StateColor::Disabled), std::make_pair(0x15BF59, (int) StateColor::Hovered),
                              std::make_pair(0xDBDBDB, (int) StateColor::Normal));
    background_color = StateColor(std::make_pair(0xF0F0F1, (int) StateColor::Disabled), std::make_pair(*wxWHITE, (int) StateColor::Normal));
    SetFont(Label::Body_12);
}

TextInput::TextInput(wxWindow *     parent,
                     wxString       text,
                     wxString       label,
                     wxString       icon,
                     const wxPoint &pos,
                     const wxSize & size,
                     long           style)
    : TextInput()
{
    Create(parent, text, label, icon, pos, size, style);
}

void TextInput::Create(wxWindow *     parent,
                       wxString       text,
                       wxString       label,
                       wxString       icon,
                       const wxPoint &pos,
                       const wxSize & size,
                       long           style)
{
        text_ctrl = nullptr;
    StaticBox::Create(parent, wxID_ANY, pos, size, style);
    wxWindow::SetLabel(label);
    style &= ~wxRIGHT;
    state_handler.attach({&label_color, & text_color});
    state_handler.update_binds();
    text_ctrl = new TextCtrl(this, wxID_ANY, text, {4, 4}, wxDefaultSize, style | wxBORDER_NONE | wxTE_PROCESS_ENTER);
#ifdef __WXMSW__
    // A single-line EDIT paints its own background. Keep its value visible
    // between the owner's WM_ERASEBKGND and the deferred WM_PAINT.
    if (Slic3r::GUI::in_process_parameter_list(this))
        text_ctrl->SetBackgroundStyle(wxBG_STYLE_PAINT);
#endif
    text_ctrl->SetFont(Label::Body_13);
    text_ctrl->SetInitialSize(text_ctrl->GetBestSize());
    text_ctrl->SetBackgroundColour(Slic3r::GUI::settings_panel_background(this, background_color.colorForStates(state_handler.states())));
    text_ctrl->SetForegroundColour(text_color.colorForStates(state_handler.states()));
    state_handler.attach_child(text_ctrl);
    trackInputStates();
    text_ctrl->Bind(wxEVT_KILL_FOCUS, [this](auto &e) {
        // 防护：窗口正在销毁则不再转发事件
        if (this->IsBeingDeleted()) {
            wxString value_del = text_ctrl ? text_ctrl->GetValue() : wxString();
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " TextInput(KILL_FOCUS): window being deleted, skip (id=" << GetId() << ") value='" << value_del.ToStdString() << "'";
            e.Skip();
            return;
        }

        // OnEdit 保护性执行
        try {
            OnEdit();
        } catch (const std::exception &ex) {
            wxString value = text_ctrl ? text_ctrl->GetValue() : wxString();
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " TextInput(KILL_FOCUS): OnEdit threw: " << ex.what() << " value='" << value.ToStdString() << "'";
        } catch (...) {
            wxString value = text_ctrl ? text_ctrl->GetValue() : wxString();
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " TextInput(KILL_FOCUS): OnEdit threw unknown error value='" << value.ToStdString() << "'";
        }

        // 二次防护：若 OnEdit 导致窗口进入销毁，则不再进行本地分发
        if (this->IsBeingDeleted()) {
            wxString value = text_ctrl ? text_ctrl->GetValue() : wxString();
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " TextInput(KILL_FOCUS): window deleted during OnEdit, skip (id=" << GetId() << ") value='" << value.ToStdString() << "'";
            e.Skip();
            return;
        }

        // 同步本地分发，保持原有业务流程
        e.SetId(GetId());
        ProcessEventLocally(e);
        e.Skip();
    });
    text_ctrl->Bind(wxEVT_TEXT_ENTER, [this](auto &e) {
        OnEdit();
        e.SetId(GetId());
        ProcessEventLocally(e);
    });
    text_ctrl->Bind(wxEVT_RIGHT_DOWN, [this](auto &e) {}); // disable context menu
    if (!icon.IsEmpty()) {
        this->icon = ScalableBitmap(this, icon.ToStdString(), 16);
    }
    messureSize();
}

void TextInput::SetCornerRadius(double radius)
{
    this->radius = radius;
    Refresh();
}

void TextInput::SetLabel(const wxString& label)
{
    wxWindow::SetLabel(label);
    messureSize();
    Refresh();
}

void TextInput::SetMaxLength(int maxLength)
{
    text_ctrl->SetMaxLength(maxLength);
}
void TextInput::SetIconBitmapWithoutRescale(const wxBitmap& bitmap)
{
    this->icon = ScalableBitmap();
    this->icon.bmp() = bitmap;
}

void TextInput::SetIcon(const wxBitmap &icon)
{
    SetIconBitmapWithoutRescale(icon);
    Rescale();
}

void TextInput::SetIcon(const wxString &icon)
{
    if (this->icon.name() == icon.ToStdString())
        return;
    this->icon = ScalableBitmap(this, icon.ToStdString(), 16);
    Rescale();
}

void TextInput::SetTrailingIcon(const wxString& icon, int icon_size)
{
    trailing_icon = icon.IsEmpty() ? ScalableBitmap()
                                   : ScalableBitmap(this, icon.ToStdString(), icon_size);
    Rescale();
}

void TextInput::SetLabelColor(StateColor const &color)
{
    label_color = color;
    state_handler.update_binds();
}

void TextInput::SetTextColor(StateColor const& color)
{
    text_color= color;
    state_handler.update_binds();
}

void TextInput::Rescale()
{
    RescaleWithFont(Label::Body_14);
}

void TextInput::RescaleWithFont(const wxFont& editor_font)
{
    if (!this->icon.name().empty()) {
        this->icon.msw_rescale();

#ifdef __WXMSW__
        // A child window may still report the previous monitor DPI while handling
        // the move event. Use the top-level window's destination scale and enforce
        // the icon's physical 16-DIP size so an old 4K arrow cannot remain at 1080p.
        if (wxWindow* top = wxGetTopLevelParent(this)) {
            const int target_height = std::max(1, int(std::lround(this->icon.px_cnt() * top->GetDPIScaleFactor())));
            wxBitmap& bitmap = this->icon.bmp();
            if (bitmap.IsOk() && bitmap.GetHeight() > 0 && bitmap.GetHeight() != target_height) {
                wxImage image = bitmap.ConvertToImage();
                const int target_width = std::max(1, int(std::lround(double(image.GetWidth()) * target_height / image.GetHeight())));
                image.Rescale(target_width, target_height, wxIMAGE_QUALITY_HIGH);
                bitmap = wxBitmap(image);
            }
            // TextInput paints in physical client coordinates; do not let bitmap
            // metadata apply an additional monitor scale during DrawBitmap().
            if (bitmap.IsOk())
                bitmap.SetScaleFactor(1.0);
        }
#endif
    }

    if (trailing_icon.bmp().IsOk())
        trailing_icon.msw_rescale();

    if (text_ctrl) {
        text_ctrl->SetFont(editor_font);
        text_ctrl->InvalidateBestSize();
        wxSize text_size = text_ctrl->GetSize();
        text_size.SetHeight(text_ctrl->GetBestSize().GetHeight());
        text_ctrl->SetSize(text_size);
    }

    messureSize();
    Refresh();
}

bool TextInput::Enable(bool enable)
{
    bool result = text_ctrl->Enable(enable) && wxWindow::Enable(enable);
    if (result) {
        wxCommandEvent e(EVT_ENABLE_CHANGED);
        e.SetEventObject(this);
        GetEventHandler()->ProcessEvent(e);
        text_ctrl->SetBackgroundColour(Slic3r::GUI::settings_panel_background(this, background_color.colorForStates(state_handler.states())));
        text_ctrl->SetForegroundColour(text_color.colorForStates(state_handler.states()));
    }
    return result;
}

void TextInput::SetMinSize(const wxSize& size)
{
    wxSize resolved = size;
    if (resolved.y < 0) {
        // A default height means "fit this single-line control", not "allow
        // the sizer to collapse it". Always derive it from current DPI metrics
        // instead of retaining a physical height from the previous monitor.
        resolved.y = text_ctrl ? Slic3r::GUI::single_line_input_height(*this, text_ctrl->GetBestSize().y)
                               : FromDIP(24);
    }
    wxWindow::SetMinSize(resolved);
}

void TextInput::DoSetSize(int x, int y, int width, int height, int sizeFlags)
{
    const wxRect previous = GetRect();
    wxWindow::DoSetSize(x, y, width, height, sizeFlags);
    const wxRect current = GetRect();
    if (auto* group = dynamic_cast<Slic3r::GUI::OG_CustomCtrl*>(GetParent())) {
        // A reused input can still carry its former parent's native erase color.
        const wxColour background = group->GetBackgroundColour();
        if (GetBackgroundColour() != background)
            SetBackgroundColour(background);
        if (previous != current && IsShown() && !group->IsFrozen()) {
            wxRegion exposed(previous);
            exposed.Subtract(current);
            group->refresh_exposed_field_area(exposed);
        }
    }
    const auto* combo = dynamic_cast<const ComboBox*>(this);
    const wxRect right_arrow = settings_dropdown_arrow_rect(combo);
    if (right_arrow.IsEmpty() && (sizeFlags & wxSIZE_USE_EXISTING) && previous.GetSize() == current.GetSize())
        return;
    const wxSize size = GetClientSize();
    const bool process = Slic3r::GUI::in_process_parameter_list(this);
    wxPoint textPos = {m_LeftMargin, 0};
    if (this->icon.bmp().IsOk() && (right_arrow.IsEmpty() || !combo->uses_default_drop_icon())) {
        wxSize szIcon = this->icon.GetBmpSize();
        textPos.x += szIcon.x;
        if (process && !right_arrow.IsEmpty())
            textPos.x += FromDIP(4);
    }
    bool align_right = GetWindowStyle() & wxRIGHT;
    if (align_right)
        textPos.x += labelSize.x;
    if (text_ctrl) {
        const wxSize trailing_size = trailing_icon.bmp().IsOk()
            ? trailing_icon.GetBmpSize() : wxSize();
        const int trailing_space = trailing_size.x > 0 ? trailing_size.x + FromDIP(10) : 0;
        wxSize textSize = text_ctrl->GetSize();
        const int right_margin = process ?
            FromDIP(Slic3r::GUI::process_input_unit_inset) : m_LeftMargin * 2;
        textSize.x = std::max(0, size.x - textPos.x - labelSize.x - right_margin - right_arrow.width - trailing_space);
        textPos.y = (size.y - textSize.y) / 2;
        const wxRect editor_rect(textPos, textSize);
        if (text_ctrl->GetRect() != editor_rect)
            text_ctrl->SetSize(editor_rect);
    }
}

void TextInput::DoSetToolTipText(wxString const &tip)
{
    wxWindow::DoSetToolTipText(tip);
    text_ctrl->SetToolTip(tip);
}

void TextInput::paintEvent(wxPaintEvent &evt)
{
    wxPaintDC dc(this);
    auto      checkDCstate = [this](const wxDC& dc, const char* caller = nullptr) -> bool {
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

        if (!ok)
            boost::log::core::get()->flush();
        return ok; // 全部流程完成后统一返回状态
    };
    bool res = checkDCstate(dc, __FUNCTION__);
    if (!res) {
        static thread_local std::mt19937_64                    eng{std::random_device{}()};
        static thread_local std::uniform_int_distribution<int> dist(0, 3); // [0,3]
        if (dist(eng) != 0) {
            return;
        }
    }
    Slic3r::GUI::paint_parameter_control(*this, dc, [this](wxDC& target) { render(target); });
}

/*
 * Here we do the actual rendering. I put it in a separate
 * method so that it can work no matter what type of DC
 * (e.g. wxPaintDC or wxClientDC) is used.
 */
void TextInput::render(wxDC& dc)
{
    renderInput(dc, text_ctrl, text_color.colorForStates(state_handler.states()));
    int states = state_handler.states();
    wxSize size = GetSize();
    bool   align_right = GetWindowStyle() & wxRIGHT;
    const auto* combo = dynamic_cast<const ComboBox*>(this);
    const wxRect right_arrow = settings_dropdown_arrow_rect(combo);
    const bool dark = Slic3r::GUI::wxGetApp().dark_mode();
    const bool disabled = combo && !Slic3r::GUI::enabled_for_paint(*this);
    wxPoint pt = {m_LeftMargin, 0};
    if (icon.bmp().IsOk() && (right_arrow.IsEmpty() || !combo->uses_default_drop_icon())) {
        wxSize szIcon = icon.GetBmpSize();
        pt.y = (size.y - szIcon.y) / 2;
        const auto* parent = GetParent();
        const auto* row = parent ? parent->GetParent() : nullptr;
        if (combo && combo->uses_default_drop_icon() && row && row->GetName() == "preset_editor_printer_filters") {
            const char* name = disabled ? "settings_dropdown_arrow_light_disabled" :
                dark ? "preset_filter_arrow_dark" : "settings_dropdown_arrow_light";
            wxBitmap arrow = create_scaled_bitmap(name, this, 14);
            if (arrow.IsOk()) {
#ifdef __WXMSW__
                arrow.SetScaleFactor(1.0);
#endif
                const wxSize arrow_size = arrow.GetLogicalSize();
                dc.DrawBitmap(arrow, pt.x + (szIcon.x - arrow_size.x) / 2, (size.y - arrow_size.y) / 2, true);
            } else {
                dc.DrawBitmap(icon.bmp(), pt);
            }
        } else if (disabled && combo->uses_default_drop_icon() && (dark || is_light_disabled_settings_input())) {
            const wxBitmap arrow = create_scaled_bitmap("drop_down_settings_disabled", this, 16);
            dc.DrawBitmap(arrow.IsOk() ? arrow : icon.bmp(), pt);
        } else {
            dc.DrawBitmap(icon.bmp(), pt);
        }
        pt.x += szIcon.x;
        if (!right_arrow.IsEmpty() && Slic3r::GUI::in_process_parameter_list(this))
            pt.x += FromDIP(4);
    }
    if (!right_arrow.IsEmpty()) {
        const char* arrow_name = disabled ? "settings_dropdown_arrow_light_disabled" :
            dark ? "settings_dropdown_arrow_dark" : "settings_dropdown_arrow_light";
        wxBitmap arrow = create_scaled_bitmap(arrow_name, this, settings_dropdown_arrow_size);
#ifdef __WXMSW__
        arrow.SetScaleFactor(1.0);
#endif
        dc.DrawBitmap(arrow, right_arrow.GetPosition());
    }

    int text_right = right_arrow.IsEmpty() ? size.x : right_arrow.x;
    if (trailing_icon.bmp().IsOk()) {
        const wxSize trailing_size = trailing_icon.GetBmpSize();
        const int right_margin = FromDIP(5);
        const int trailing_x = text_right - right_margin - trailing_size.x;
        dc.DrawBitmap(trailing_icon.bmp(),
                      wxPoint(trailing_x, (size.y - trailing_size.y) / 2), true);
        text_right = trailing_x - FromDIP(5);
    }

    auto text = wxWindow::GetLabel();
    if (!text.IsEmpty()) {
        if (align_right) {
            dc.SetFont(GetFont());
            const int available_width = std::max(0, text_right - pt.x);
            if (labelSize.x > available_width)
                text = wxControl::Ellipsize(text, dc, wxELLIPSIZE_END, available_width);
            pt.y = (size.y - labelSize.y) / 2;
        } else {
            dc.SetFont(Label::Body_12);
            const wxSize textSize = text_ctrl->GetSize();
            pt.x += textSize.x;
            pt.y = Slic3r::GUI::in_process_parameter_list(this) ? (size.y - labelSize.y) / 2 :
                (size.y + textSize.y) / 2 - labelSize.y;
        }
        const int label_right = right_arrow.IsEmpty() ? size.x : right_arrow.x - FromDIP(2);
        if ((align_right || !right_arrow.IsEmpty()) && pt.x + labelSize.x > label_right)
            text = wxControl::Ellipsize(text, dc, wxELLIPSIZE_END, std::max(0, label_right - pt.x));
        dc.SetTextForeground(inputTextColour(label_color.colorForStates(states)));
        dc.DrawText(text, pt);
    }
}

void TextInput::messureSize()
{
    wxSize size = GetSize();
    wxClientDC dc(this);
    bool   align_right = GetWindowStyle() & wxRIGHT;
    if (align_right)
        dc.SetFont(GetFont());
    else
        dc.SetFont(Label::Body_12);
    labelSize = dc.GetTextExtent(wxWindow::GetLabel());

    // Recompute the single-line height from the current monitor's font on every
    // pass. Using the previous physical height as a lower bound makes fields
    // grow irreversibly after repeated mixed-DPI moves.
    const int height = text_ctrl ? Slic3r::GUI::single_line_input_height(*this, text_ctrl->GetBestSize().y) : FromDIP(24);
    size.y = std::max(1, height);

    wxSize minSize(GetMinWidth(), size.y);
    wxWindow::SetMinSize(minSize);
    SetSize(size);
}
