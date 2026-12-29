#include "MarkdownTip.hpp"
#include "ParameterSwitchTrace.hpp"
#include "GUI_App.hpp"
#include "GUI.hpp"
#include "GUI_Utils.hpp"
#include "MainFrame.hpp"
#include "Widgets/WebView.hpp"

#include "libslic3r/Utils.hpp"
#include "I18N.hpp"

#include <wx/dcbuffer.h>
#include <wx/dcmemory.h>
#include <wx/display.h>
#include <wx/graphics.h>
#include <algorithm>
#include <cmath>
#include <vector>
#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#include <windowsx.h>
#endif
#include <wx/string.h>
#include <wx/tokenzr.h>

namespace fs = boost::filesystem;

namespace Slic3r { namespace GUI {

// CMGUO

static std::string url_encode(const std::string& value) {
    std::ostringstream escaped;
    escaped.fill('0');
    escaped << std::hex;
    for (std::string::const_iterator i = value.begin(), n = value.end(); i != n; ++i) {
        std::string::value_type c = (*i);

        // Keep alphanumeric and other accepted characters intact
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            escaped << c;
            continue;
        }

        // Any other characters are percent-encoded
        escaped << std::uppercase;
        escaped << '%' << std::setw(2) << int((unsigned char)c);
        escaped << std::nouppercase;
    }
    return escaped.str();
}
/*
 * Edge browser not support WebViewHandler
 * 
class MyWebViewHandler : public wxWebViewArchiveHandler
{
public:
    MyWebViewHandler() : wxWebViewArchiveHandler("tooltip") {}
    wxFSFile* GetFile(const wxString& uri) override {
        // file:///resources/tooltip/test.md
        wxFSFile* direct = wxWebViewArchiveHandler::GetFile(uri);
        if (direct)
            return direct;
        // file:///data/tooltips.zip;protocol=zip/test.md
        int n = uri.Find("resources/tooltip");
        if (n == wxString::npos)
            return direct;
        set_var_dir(data_dir());
        auto url = var("tooltips.zip");
        std::replace(url.begin(), url.end(), '\\', '/');
        auto uri2 = "file:///" + wxString(url) + ";protocol=zip" + uri.substr(n + 17);
        return wxWebViewArchiveHandler::GetFile(uri2);
    } 
};
*/

/*
TODO:
1. Fix height correctly now h * 1.25 + 50
2. Async RunScript avoid long call stack risc
3. Fetch markdown content in javascript (*)
4. Use scheme handler to support zip archive & make code tidy
*/
static int contentWidth = 300;
constexpr int tip_card_width = 320;
constexpr int tip_card_inset = 13; // 12 DIP padding and a 1 DIP border.
constexpr int tip_card_gap = 8;
constexpr int tip_card_radius = 10;

static wxColour wiki_link_colour(bool hovered, bool pressed)
{
    const wxColour brand("#1FCA63");
    if (!hovered)
        return brand;

    const int overlay = pressed ? 0 : 255;
    const double opacity = pressed ? 0.06 : 0.20;
    const auto composite = [overlay, opacity](int channel) {
        return static_cast<unsigned char>(std::lround(channel + (overlay - channel) * opacity));
    };
    return wxColour(composite(brand.Red()), composite(brand.Green()), composite(brand.Blue()));
}

static double tip_card_scale(const wxWindow& anchor)
{
#ifdef __WXMSW__
    const int dpi = get_dpi_for_window(&anchor);
    if (dpi > 0)
        return double(dpi) / DPI_DEFAULT;
#endif
    return std::max(0.5, anchor.FromDIP(100) / 100.0);
}

static double tip_card_backing_scale([[maybe_unused]] const wxPoint& position)
{
#ifdef __WXOSX__
    const int display = wxDisplay::GetFromPoint(position);
    return std::max(1.0, (display == wxNOT_FOUND ? wxDisplay() : wxDisplay(display)).GetScaleFactor());
#else
    return 1.0;
#endif
}

struct TipCardStyle {
    int border_top[3], border_bottom[3];
    int face_top[3], face_bottom[3];
    double highlight_opacity;
    wxColour title, description, parameter;
    double parameter_opacity;
    wxColour illustration;
    int shadow_rgb[3];
    double shadow_opacity;

    double face_channel(int channel, double fraction) const
    {
        return face_top[channel] + (face_bottom[channel] - face_top[channel]) * fraction;
    }

    wxColour parameter_colour(double fraction) const
    {
        // wxMemoryDC can ignore text alpha. Blend against the card gradient at the parameter row.
        const auto blend = [&](int channel, int foreground) {
            const double background = face_channel(channel, fraction);
            return static_cast<unsigned char>(std::lround(background + (foreground - background) * parameter_opacity));
        };
        return wxColour(blend(0, parameter.Red()), blend(1, parameter.Green()), blend(2, parameter.Blue()));
    }
};

static const TipCardStyle& tip_card_style(bool dark)
{
    static const TipCardStyle light = {
        {0xC5, 0xD1, 0xDC}, {0xE4, 0xEB, 0xF2},
        {0xF7, 0xF7, 0xF7}, {0xEC, 0xEE, 0xF4}, 0.85,
        wxColour("#20232D"), wxColour("#20232D"), wxColour("#686D79"), 1.0, wxColour("#E4E7EB"),
        {0x30, 0x36, 0x4B}, 0.12,
    };
    static const TipCardStyle dark_style = {
        {0x4F, 0x59, 0x66}, {0x34, 0x3D, 0x49},
        {0x2A, 0x30, 0x38}, {0x22, 0x28, 0x30}, 0.04,
        wxColour("#FFFFFF"), wxColour("#DBDBDB"), wxColour("#B2BAC6"), 0.5, wxColour("#182027"),
        {0, 0, 0}, 0.40,
    };
    return dark ? dark_style : light;
}

static double rounded_tip_coverage(double x, double y, double width, double height, double radius)
{
    const double dx = std::abs(x - width * 0.5) - (width * 0.5 - radius);
    const double dy = std::abs(y - height * 0.5) - (height * 0.5 - radius);
    const double distance = dx > 0 && dy > 0 ? std::hypot(dx, dy) : std::max(dx, dy);
    return std::clamp(radius + 0.5 - distance, 0.0, 1.0);
}

static wxBitmap make_tip_card_surface(const wxSize& size, double scale, double backing_scale, const TipCardStyle& style)
{
    const int width = wxRound(size.x * backing_scale);
    const int height = wxRound(size.y * backing_scale);
    wxImage surface(width, height, false);
    if (!surface.IsOk())
        return {};
#ifdef __WXOSX__
    surface.InitAlpha();
    auto* alpha = surface.GetAlpha();
#endif

    scale *= backing_scale;
    const double radius = tip_card_radius * scale;
    const double border = scale;
    const double inner_width = width - 2 * border;
    const double inner_height = height - 2 * border;
    const double inner_radius = radius - border;

    auto* pixel = surface.GetData();
    for (int y = 0; y < height; ++y) {
        const double fraction = (y + 0.5) / height;
        for (int x = 0; x < width; ++x) {
            const double outer = rounded_tip_coverage(x + 0.5, y + 0.5, width, height, radius);
            const double inner_x = x + 0.5 - border;
            const double inner_y = y + 0.5 - border;
            const double inner = rounded_tip_coverage(inner_x, inner_y, inner_width, inner_height, inner_radius);
            // A white inner shadow offset down 1 DIP exposes the top of the inset face.
            const double shifted = rounded_tip_coverage(inner_x, inner_y - scale, inner_width, inner_height, inner_radius);
            // Normalize the colours so the outer coverage is applied only once.
            const double face = outer > 0 ? inner / outer : 0;
            const double highlight = outer > 0 ? style.highlight_opacity * std::max(0.0, inner - shifted) / outer : 0;
            for (int channel = 0; channel < 3; ++channel) {
                const double edge_colour = style.border_top[channel] + (style.border_bottom[channel] - style.border_top[channel]) * fraction;
                const double face_colour = style.face_channel(channel, fraction);
                *pixel++ = static_cast<unsigned char>(std::lround(edge_colour * (1 - face) +
                    face_colour * (face - highlight) + 255 * highlight));
            }
#ifdef __WXOSX__
            *alpha++ = static_cast<unsigned char>(std::lround(255 * outer));
#endif
        }
    }
#ifdef __WXOSX__
    return wxBitmap(surface, 32, backing_scale);
#else
    return wxBitmap(surface, 24);
#endif
}
// 为中文文本手动添加换行符
void SplitAndAddWord(const wxString& word, wxString& result, 
                    int maxWidth, wxDC& dc)
{
    wxString currentSegment;
    
    for (size_t i = 0; i < word.length(); i++) {
        wxChar ch = word[i];
        wxString testSegment = currentSegment + ch;
        
        wxCoord width, height;
        dc.GetTextExtent(testSegment, &width, &height);
        
        if (width > maxWidth) {
            if (!result.IsEmpty()) result += "\n";
            result += currentSegment;
            currentSegment = ch;
        } else {
            currentSegment = testSegment;
        }
    }
    
    if (!currentSegment.IsEmpty()) {
        if (!result.IsEmpty()) result += "\n";
        result += currentSegment;
    }
}
void ProcessWord(const wxString& word, wxString& currentLine, 
                wxString& result, int maxWidth, wxDC& dc)
{
    if (word.IsEmpty()) return;
    
    wxString testLine = currentLine + word;
    wxCoord width, height;
    dc.GetTextExtent(testLine, &width, &height);
    
    if (width <= maxWidth) {
        currentLine = testLine;
    } else {
        if (currentLine.IsEmpty()) {
            // 单词本身太长，需要分割
            SplitAndAddWord(word, result, maxWidth, dc);
        } else {
            // 换行后再放单词
            if (!result.IsEmpty()) result += "\n";
            result += currentLine;
            currentLine = word;
            
            // 检查单词在新行是否仍然太长
            dc.GetTextExtent(currentLine, &width, &height);
            if (width > maxWidth) {
                SplitAndAddWord(word, result, maxWidth, dc);
                currentLine.clear();
            }
        }
    }
}

void AddCharacter(wxChar ch, wxString& currentLine, 
                 wxString& result, int maxWidth, wxDC& dc)
{
    wxString testLine = currentLine + ch;
    wxCoord width, height;
    dc.GetTextExtent(testLine, &width, &height);
    
    if (width <= maxWidth) {
        currentLine = testLine;
    } else {
        if (!result.IsEmpty()) result += "\n";
        if (currentLine.IsEmpty()) {
            result += ch;
        } else {
            result += currentLine;
            currentLine = ch;
        }
    }
}


static wxString wrap_process_tip(const wxString& text, int maxWidth, wxDC& dc)
{
    wxString result;
    wxString currentLine;

    wxString currentWord;
    
    for (size_t i = 0; i < text.length(); i++) {
        wxChar ch = text[i];
        // 统一处理 CRLF：跳过 '\r'
        if (ch == '\r')
            continue;

        // 遇到 '\n' 立即刷出当前行，插入换行，再清空行缓冲
        if (ch == '\n') {
            if (!currentWord.IsEmpty()) {
                ProcessWord(currentWord, currentLine, result, maxWidth, dc);
                currentWord.clear();
            }
            if (!result.IsEmpty())
                result += "\n";
            result += currentLine;
            currentLine.clear();
            continue;
        }

        // 正常字符分类
        bool isChinese = (ch >= 0x4E00 && ch <= 0x9FFF);
        bool isSpace   = (ch == ' ' || ch == '\t'); // 不包含 '\n'

        if (isSpace) {
            // 遇到空格，处理当前单词
            if (!currentWord.IsEmpty()) {
                ProcessWord(currentWord, currentLine, result, maxWidth, dc);
                currentWord.clear();
            }
            // 添加空格到当前行
            AddCharacter(ch, currentLine, result, maxWidth, dc);
        } else if (isChinese) {
            // 中文字符立即处理
            if (!currentWord.IsEmpty()) {
                ProcessWord(currentWord, currentLine, result, maxWidth, dc);
                currentWord.clear();
            }
            AddCharacter(ch, currentLine, result, maxWidth, dc);
        } else {
            // 英文字符添加到当前单词
            currentWord += ch;
        }
    }
    
    // 处理最后一个单词
    if (!currentWord.IsEmpty()) {
        ProcessWord(currentWord, currentLine, result, maxWidth, dc);
    }
    
    // 添加最后一行
    if (!currentLine.IsEmpty()) {
        if (!result.IsEmpty()) result += "\n";
        result += currentLine;
    }
    
    return result;
}
wxString HyperLinkWrap(const wxString& text, int maxWidth, wxWindow* window)
{
    wxString result;
    wxString currentLine;
    
    wxClientDC dc(window);
    dc.SetFont(Label::Body_10);
    for (size_t i = 0; i < text.length(); i++) {
        wxChar ch = text[i];
        result += ch;
        wxCoord width, height;
        dc.GetTextExtent(result, &width, &height);
        if(width > maxWidth) {
            //result.RemoveLast();
            result += "\n";
            maxWidth += maxWidth;
        }
    }        
    return result;
}
bool ProcessTip::ShowTip(wxString const& tip,
                          wxString const& tooltip_title,
                          wxString const& tooltip_content,
                          wxString const& tooltip_key,
                          wxString const& tooltip_img,
                          wxString const& tooltip_url,
                          wxPoint            pos,
                          wxWindow&          anchor)
{
    ParameterSwitchTrace trace("Tip.request", nullptr);
    if (ParameterSwitchTrace::enabled()) trace.note("CONTENT", " key=", into_u8(tooltip_key), " image=", into_u8(tooltip_img));
    auto* popup = processTip();
    const bool use_card = in_process_parameter_list(&anchor);
    const bool dark = wxGetApp().dark_mode();
    const double scale = use_card ? tip_card_scale(anchor) : 1.0;
    const double backing_scale = use_card ? tip_card_backing_scale(pos) : 1.0;
    const bool layout_changed = popup->m_use_card != use_card || popup->m_card_scale != scale ||
        popup->m_card_backing_scale != backing_scale || (use_card && popup->m_card_dark != dark);
    popup->m_card_anchor = use_card ? &anchor : nullptr;
    popup->m_use_card = use_card;
    popup->m_card_dark = dark;
    popup->m_card_scale = scale;
    popup->m_card_backing_scale = backing_scale;
    popup->m_Content = {tooltip_title, tooltip_content, tooltip_key, tooltip_img, tooltip_url, tooltip_url};
    return popup->ShowTip(pos, layout_changed);
}

bool ProcessTip::ShowTip(wxPoint pos, bool layout_changed)
{ 
    if (m_Content.CS_Title.empty()) {
        if (pos.x) {
            m_Hide = true;
            this->Dismiss();
        }
        else if (!m_Hide) {
            m_Hide = true;
            m_Timer->StartOnce(300);
            return true;
        }
    }

    if (m_Content.CS_Title.empty() || m_Content.CS_Content.empty()) {
        m_Hide = true;
        this->Dismiss();
        return false;
    }
    const bool tipChanged = m_LastContent.CS_Title != m_Content.CS_Title ||
        m_LastContent.CS_Key != m_Content.CS_Key ||
        m_LastContent.CS_Content != m_Content.CS_Content ||
        m_LastContent.CS_Image != m_Content.CS_Image ||
        m_LastContent.CS_URL != m_Content.CS_URL ||
        m_LastContent.CS_UrlText != m_Content.CS_UrlText;
    m_LastContent = m_Content;
    m_pos = pos;
    

    if (tipChanged || layout_changed || m_Hide) {
        m_Hide = false;
        this->Dismiss();
        m_Timer->StartOnce(100);
    }

    return true;
}
bool is_point_in_rect(const wxPoint& pt, const wxRect& rect)
{
    return  rect.GetLeft() <= pt.x && pt.x <= rect.GetRight() &&
            rect.GetTop() <= pt.y && pt.y <= rect.GetBottom();
}
void ProcessTip::OnTimer(wxTimerEvent& event)
{
    ParameterSwitchTrace trace("Tip.timer", this, 5);
    trace.note("STATE", " hide=", m_Hide, " timer=", m_Timer);
    if (m_use_card && (!m_card_anchor || tip_card_scale(*m_card_anchor) != m_card_scale ||
                      tip_card_backing_scale(m_pos) != m_card_backing_scale)) {
        // The hovered row is laid out again at the new DPI. Let the next hover supply its new screen position.
        m_Hide = true;
        Dismiss();
        return;
    }
    wxPoint pos = ScreenToClient(wxGetMousePosition());
    if (m_Hide) 
    {
        const wxRect hover_area = m_card_bitmap.IsOk() ? m_card_rect : GetClientRect();
        if (hover_area.Contains(pos))
        {
            m_Timer->StartOnce();
            return;
        }
        this->Dismiss();
    } 
    else 
    {
        wxPoint pos1 = wxGetMousePosition();

        if(is_point_in_rect(pos1,m_lineRect) && this->IsShown())
        {
            m_Timer->StartOnce();
            return;
        }else{
            if(!this->IsShown())
            {
                updateUI();
                m_Hide = false;     
                this->Popup();
#ifdef __WXMSW__
                if (m_layered && !present_card()) {
                    set_layered(false);
                    if (!m_wiki_link.IsEmpty())
                        m_wiki_link.Offset(-m_card_rect.x, -m_card_rect.y);
                    const wxSize size = m_card_rect.GetSize();
                    m_card_rect = wxRect(wxPoint(), size);
                    position_tip(size, m_card_rect);
                    const int diameter = int(std::lround(2 * tip_card_radius * m_card_scale));
                    if (HRGN region = ::CreateRoundRectRgn(0, 0, size.x + 1, size.y + 1, diameter, diameter)) {
                        if (!::SetWindowRgn(reinterpret_cast<HWND>(GetHandle()), region, TRUE))
                            ::DeleteObject(region);
                    }
                    Refresh(false);
                }
#endif
                m_Timer->StartOnce();
            }else{
                m_Hide = true;
                m_Timer->StartOnce();
            }
            
        }
    }
}
static ProcessTip* s_processTip = nullptr;
ProcessTip* ProcessTip::processTip(bool create) 
{
    if (s_processTip == nullptr && create)
        s_processTip = new ProcessTip;

    //processTip->SetSize(242, -1);
    return s_processTip;
}
void    ProcessTip::closeTip()
{
    m_Hide = true;
    m_Timer->StartOnce(300);
}
 void ProcessTip::Recreate(wxWindow *parent)
{
     if (s_processTip != nullptr) {
         delete s_processTip;
         s_processTip = nullptr;
     }
     processTip(false);
}

 // 重写鼠标事件处理
void ProcessTip::OnMouseEvent(wxMouseEvent& event)
    {
        // 如果需要，可以将事件传递给父窗口
        wxWindow* parent = GetParent();
        if (parent)
        {
            wxMouseEvent newEvent(event);
            newEvent.SetEventObject(parent);
            parent->ProcessWindowEvent(newEvent);
        }
        event.Skip();
    }

ProcessTip::ProcessTip()
#ifndef __WXOSX__
: wxPopupTransientWindow(wxGetApp().mainframe, wxBORDER_NONE)
#endif
{
    ParameterSwitchTrace trace("Tip.construct", this);
    m_bitmap_cache = new Slic3r::GUI::BitmapCache;
#ifdef __WXOSX__
    SetBackgroundStyle(wxBG_STYLE_TRANSPARENT);
    Create(wxGetApp().mainframe, wxBORDER_NONE);
#else
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetDoubleBuffered(true);
#endif
    m_Timer = new wxTimer;
    m_Timer->Bind(wxEVT_TIMER, &ProcessTip::OnTimer, this);
    Bind(wxEVT_PAINT, &ProcessTip::OnPaint, this);
    const auto hover_wiki = [this](wxMouseEvent& event) {
        set_wiki_link_state(m_wiki_link.Contains(event.GetPosition()), m_wiki_pressed);
        event.Skip();
    };
    Bind(wxEVT_ENTER_WINDOW, hover_wiki);
    Bind(wxEVT_MOTION, hover_wiki);
    Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& event) {
        set_wiki_link_state(false, m_wiki_pressed);
        event.Skip();
    });
    Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) {
        if (!m_wiki_link.Contains(event.GetPosition())) {
            event.Skip();
            return;
        }
        if (!HasCapture()) {
            CaptureMouse();
            m_wiki_capture = true;
        }
        set_wiki_link_state(true, true);
    });
    Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& event) {
        if (!m_wiki_pressed) {
            event.Skip();
            return;
        }
        if (!m_wiki_link.Contains(event.GetPosition())) {
            release_wiki_capture();
            set_wiki_link_state(false, false);
            return;
        }
        m_Hide = true;
        m_Timer->Stop();
        Dismiss();
        wxLaunchDefaultBrowser(m_Content.CS_UrlText);
    });
    Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent& event) {
        m_wiki_capture = false;
        set_wiki_link_state(false, false);
        event.Skip();
    });

    wxSizer * mainSizer = new wxBoxSizer(wxVERTICAL);
    wxBoxSizer* frameSizer = new wxBoxSizer(wxVERTICAL);
    frameSizer->Add(mainSizer, 1, wxALL | wxEXPAND, FromDIP(1));
    SetSizerAndFit(frameSizer);

    m_Title_text = new wxStaticText(this, wxID_ANY, m_Content.CS_Title, wxDefaultPosition, wxDefaultSize);
    m_Title_text->SetFont(Label::Head_14);
    m_Title_text->SetMinSize({ FromDIP(contentWidth), -1 });
    m_Title_text->SetMaxSize({ FromDIP(contentWidth), -1 });
    m_Title_text->Wrap(FromDIP(contentWidth));
    mainSizer->AddSpacer(FromDIP(8));
    mainSizer->Add(m_Title_text, 0, wxLEFT | wxRIGHT | wxEXPAND, FromDIP(8));
    mainSizer->AddSpacer(FromDIP(8));

    m_Content_text = new wxStaticText(this, wxID_ANY, "", wxDefaultPosition, wxDefaultSize);
    //m_Content_text->SetSize({226, -1});
    //m_Content_text->SetMinSize({226, -1});
    //m_Content_text->SetMaxSize({226, -1});
    //m_Content_text->Wrap(FromDIP(226));
    m_Content_text->SetFont(Label::Body_13);

    int hg = m_Content_text->GetBestHeight(226);
    mainSizer->Add(m_Content_text, 1, wxLEFT | wxRIGHT | wxEXPAND, FromDIP(8));
    mainSizer->AddSpacer(FromDIP(8));

    m_KeyText = new wxStaticText(this, wxID_ANY, m_Content.CS_Key, wxDefaultPosition, wxDefaultSize);
    m_KeyText->SetFont(Label::Body_12);
    m_KeyText->SetSize({FromDIP(275), -1});
    m_KeyText->SetMinSize({FromDIP(275), -1});
    m_KeyText->SetMaxSize({FromDIP(275), -1});
    mainSizer->Add(m_KeyText, 0, wxLEFT | wxRIGHT, FromDIP(8));
    mainSizer->AddSpacer(FromDIP(4));

    m_ImgBox = new StaticBox(this, wxID_ANY, wxDefaultPosition);
    m_ImgBox->SetSize(FromDIP(contentWidth), FromDIP(contentWidth * 0.6));
    m_ImgBox->SetMaxSize(wxSize(FromDIP(contentWidth), FromDIP(contentWidth * 0.6)));
    m_ImgBox->SetMinSize(wxSize(FromDIP(contentWidth), FromDIP(contentWidth * 0.6)));
    m_ImgBox->SetBorderWidth(0);
    m_ImgBox->SetBorderColor(0x7A7A7F);
    m_ImgBox->SetCornerFlags(0xF);
    //m_ImgBox->SetSize(wxSize(226, 227));
    //m_ImgBox->SetMaxSize(wxSize(226, 227));
    //m_ImgBox->SetMinSize(wxSize(226, 227));
    mainSizer->Add(m_ImgBox, 0, wxLEFT | wxRIGHT, FromDIP(8));
    mainSizer->AddSpacer(FromDIP(8));

    wxSizer * boxSizer = new wxBoxSizer(wxVERTICAL);
    m_ImgBox->SetSizer(boxSizer);

    ScalableBitmap sImg;
    if(!m_Content.CS_Image.empty())
        sImg = ScalableBitmap(m_ImgBox, m_Content.CS_Image.ToStdString(), 32);
    m_ProcessImg = new wxStaticBitmap(m_ImgBox, wxID_ANY, sImg.bmp(), wxDefaultPosition,wxSize(FromDIP(300), FromDIP(147)), 0);
    boxSizer->AddStretchSpacer();
    boxSizer->Add(m_ProcessImg, 0, wxALIGN_CENTER_VERTICAL);
    boxSizer->AddStretchSpacer();
    //m_ProcessImg->SetBackgroundColour(wxColour(255, 0, 0));

    m_Url_text = new wxStaticText(this, wxID_ANY, m_Content.CS_URL, wxDefaultPosition, wxDefaultSize);
    m_Url_text->SetSize({226, -1});
    m_Url_text->SetMinSize({226, -1});
    m_Url_text->SetMaxSize({226, -1});
    m_Url_text->SetFont(Label::Body_10.Underlined());
    m_Url_text->SetCursor(wxCursor(wxCURSOR_HAND));
    m_Url_text->Wrap(FromDIP(226));
    m_Url_text->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) {
        wxLaunchDefaultBrowser(m_Content.CS_UrlText);
        // 立即关闭弹窗，避免在 UOS 上跨窗口保留显示
        this->Dismiss();
        event.Skip(false);
    });


    mainSizer->Add(m_Url_text, 0, wxLEFT | wxRIGHT | wxEXPAND, FromDIP(8));
    mainSizer->AddSpacer(FromDIP(8));
    SetSize(FromDIP(legacy_width_dip), FromDIP(334));
    themeChanged();
}

ProcessTip::~ProcessTip()
{
    ParameterSwitchTrace trace("Tip.destruct", this);
    release_wiki_capture();
    delete m_bitmap_cache;
}

void ProcessTip::release_wiki_capture()
{
    if (!m_wiki_capture)
        return;
    m_wiki_capture = false;
    if (HasCapture())
        ReleaseMouse();
}

void ProcessTip::Dismiss()
{
    m_wiki_hovered = false;
    m_wiki_pressed = false;
    release_wiki_capture();
    wxPopupTransientWindow::Dismiss();
}

void ProcessTip::paint_wiki_link()
{
    if (!m_wiki_background.IsOk())
        return;
    const wxPoint pos = m_wiki_link.GetPosition() - m_card_rect.GetPosition();
    wxMemoryDC dc(m_card_bitmap);
    dc.DrawBitmap(m_wiki_background, pos);
    dc.SetFont(m_wiki_font);
    dc.SetBackgroundMode(wxBRUSHSTYLE_TRANSPARENT);
    dc.SetTextForeground(wiki_link_colour(m_wiki_hovered, m_wiki_pressed));
    dc.SetClippingRegion(wxRect(pos, m_wiki_link.GetSize()));
    dc.DrawText(m_wiki_label, pos.x, pos.y + (m_wiki_link.height - dc.GetTextExtent(m_wiki_label).y) / 2);
}

void ProcessTip::set_wiki_link_state(bool hovered, bool pressed)
{
    if (m_wiki_link.IsEmpty() || (hovered == m_wiki_hovered && pressed == m_wiki_pressed))
        return;
    m_wiki_hovered = hovered;
    m_wiki_pressed = pressed;
    SetCursor(wxCursor(hovered ? wxCURSOR_HAND : wxCURSOR_ARROW));
    if (!IsShown())
        return;
    paint_wiki_link();
#ifdef __WXMSW__
    if (m_layered) {
        present_card();
        return;
    }
#endif
    RefreshRect(m_wiki_link, false);
}

void ProcessTip::updateUI()
{
    ParameterSwitchTrace trace("Tip.updateUI", this);
    if (ParameterSwitchTrace::enabled()) trace.note("CONTENT", " key=", into_u8(m_Content.CS_Key), " image=", into_u8(m_Content.CS_Image));
    if (m_use_card && update_card_ui())
        return;
#ifdef __WXMSW__
    set_layered(false);
#endif
    m_card_bitmap = wxNullBitmap;
    m_wiki_background = wxNullBitmap;
    m_wiki_link = wxRect();
    SetCursor(wxNullCursor);
    m_Title_text->Show();
    m_Content_text->Show();
    m_Url_text->Show();
    m_Title_text->SetLabelText(m_Content.CS_Title);
    m_Title_text->Wrap(FromDIP(contentWidth));
    wxClientDC text_dc(this);
    text_dc.SetFont(Label::Body_13);
    m_Content_text->SetLabelText(wrap_process_tip(m_Content.CS_Content, FromDIP(298), text_dc));
    m_Url_text->SetLabelText(HyperLinkWrap(m_Content.CS_URL, FromDIP(298), this));
    wxString keyTest = m_Content.CS_Key.empty() ? wxString() :
        wxString::Format(_L("Parameter name: %s"), m_Content.CS_Key+"\n");
    //m_KeyText->SetLabelText(HyperLinkWrap(keyTest,FromDIP(275),this));
    m_KeyText->SetLabelText(keyTest);
    m_KeyText->Show(!m_Content.CS_Key.empty());
    //m_Url_text->SetURL(m_Content.CS_URL);

    if(m_Content.CS_Image.empty())
    {
        m_ImgBox->SetSize(0, 0);
        m_ImgBox->SetMaxSize(wxSize(0, 0));
        m_ImgBox->SetMinSize(wxSize(0, 0));
    }else
    {
        m_ImgBox->SetSize(FromDIP(contentWidth), FromDIP(contentWidth*0.6));
        m_ImgBox->SetMaxSize(wxSize(FromDIP(contentWidth), FromDIP(contentWidth * 0.6)));
        m_ImgBox->SetMinSize(wxSize(FromDIP(contentWidth), FromDIP(contentWidth * 0.6)));
    }
    m_ImgBox->Layout();
    m_ImgBox->Refresh();
    m_ImgBox->Update();

    int textWidth, textHeight;
    std::function calcLineCount = [this](int wrapWidth, wxControl* control)
    {
            int textWidth, textHeight;
            wxClientDC dc(control);
            dc.SetFont(control->GetFont());
            wxString text = control->GetLabel();
            if(text=="")
            {
                return 0;
            }
            dc.GetTextExtent(text.SubString(0,1), &textWidth, &textHeight);
            int nCount = text.Freq('\n');
            int lineCount =  1 + nCount;
            return lineCount*textHeight;

    };
    textHeight = calcLineCount(FromDIP(contentWidth), m_Content_text);
    //m_Content_text->Wrap(FromDIP(contentWidth));
    std::cout<<textHeight<<std::endl;
    //m_Content_text->SetSize(FromDIP(contentWidth), textHeight);
    //m_Content_text->SetMinSize({FromDIP(contentWidth), textHeight});
    //m_Content_text->SetMaxSize({FromDIP(contentWidth), textHeight});

    textHeight = calcLineCount(FromDIP(contentWidth), m_Url_text);

    
    m_Url_text->SetSize(FromDIP(contentWidth), textHeight);
    m_Url_text->SetMinSize({ FromDIP(contentWidth), textHeight });
    m_Url_text->SetMaxSize({ FromDIP(contentWidth), textHeight });

    std::function createBitMap = [](const wxString& bmp_name_in, wxWindow* win, const int px_cnt, const wxSize imgSize)
    {
        bool        is_dark = Slic3r::GUI::wxGetApp().dark_mode();
        wxString    imgPath = bmp_name_in;
        return create_scaled_bitmap3(imgPath.ToStdString(), win, px_cnt, imgSize);
    };

    if(!m_Content.CS_Image.empty())
    {
        wxSize imgSize(FromDIP(300), FromDIP(147));
        wxBitmap* bmp = m_bitmap_cache->find(m_Content.CS_Image.ToStdString());
        if(bmp == nullptr)
        {
            trace.note("IMAGE_LOAD_BEGIN");
            wxBitmap bitMap = createBitMap(m_Content.CS_Image, this, 1, imgSize);
            trace.note("IMAGE_LOAD_END", " ok=", bitMap.IsOk());
            bmp = m_bitmap_cache->insert(m_Content.CS_Image.ToStdString(),bitMap);
        }
        

        m_ProcessImg->SetBitmap(*bmp);
        m_ProcessImg->Refresh();
        m_ProcessImg->Update();
        //m_ProcessImg->SetSize(FromDIP(242), FromDIP(334));
        m_ImgBox->Show();
        
    }else{
        m_ImgBox->Hide();
        //m_ProcessImg->SetSize(FromDIP(242), FromDIP(0));
    }
    m_ProcessImg->Layout();
    GetSizer()->Fit(this);
    wxSize size = GetBestSize();
    
    SetSize(wxSize(FromDIP(legacy_width_dip), size.GetHeight()));

    themeChanged();
    Layout();
    Update();
    Refresh();
    position_tip(GetSize(), GetClientRect());

}

bool ProcessTip::update_card_ui()
{
    const auto dip = [this](double value) { return int(std::lround(value * m_card_scale)); };
    const int width = dip(tip_card_width);
    const int inset = dip(tip_card_inset);
    const int gap = dip(tip_card_gap);
    const int content_width = width - 2 * inset;
    const TipCardStyle& style = tip_card_style(m_card_dark);

    wxBitmap metrics;
    if (!metrics.CreateWithDIPSize(wxSize(1, 1), m_card_backing_scale, 24))
        return false;
    wxMemoryDC text_dc(metrics);
#ifdef __WXMSW__
    // wxMemoryDC selects fonts at its logical PPI, which can differ from the HDC's device DPI.
    const int memory_dpi = text_dc.GetPPI().y;
    const double font_scale = DPI_DEFAULT * m_card_scale / (memory_dpi > 0 ? memory_dpi : DPI_DEFAULT);
    // At 96 DPI these presets are 12 pt and 9 pt (16 px and 12 px).
    const wxFont title_font = Label::Head_16.Scaled(font_scale);
    const wxFont body = Label::Body_12.Scaled(font_scale);
    const wxFont& metadata_font = body;
#else
    const wxFont& title_font = Label::Head_16;
    const wxFont& body = Label::Body_14;
    const wxFont& metadata_font = Label::Body_13;
#endif
    const wxFont link_font = metadata_font.Underlined();
    text_dc.SetFont(title_font);
    const auto title = wxSplit(wrap_process_tip(m_Content.CS_Title, content_width, text_dc), '\n');
    text_dc.SetFont(body);
    const auto description = wxSplit(wrap_process_tip(m_Content.CS_Content, content_width, text_dc), '\n');
    text_dc.SetFont(metadata_font);
    const wxString key_label = wxControl::Ellipsize(_L("parameter name"), text_dc, wxELLIPSIZE_END, content_width / 2);
    const int key_x = inset + text_dc.GetTextExtent(key_label).x + dip(16);
    const int image_height = int(std::lround(content_width * 0.6));
    wxBitmap image;
    if (!m_Content.CS_Image.empty()) {
        try {
            const wxSize image_pixels(wxRound(content_width * m_card_backing_scale), wxRound(image_height * m_card_backing_scale));
            image = create_scaled_bitmap3(into_u8(m_Content.CS_Image), this, 1, image_pixels);
        } catch (const Slic3r::RuntimeError& error) {
            BOOST_LOG_TRIVIAL(warning) << "Process tooltip illustration: " << error.what();
        }
    }
    const bool has_image = image.IsOk();
#ifdef __WXMSW__
    if (has_image)
        image.SetScaleFactor(1.0); // Load and draw the illustration in the card's physical pixels.
#endif
    const bool has_key = !m_Content.CS_Key.empty();
    const auto key = wxSplit(wrap_process_tip(m_Content.CS_Key, width - inset - key_x, text_dc), '\n');
    text_dc.SetFont(link_font);
    const wxString link = m_Content.CS_UrlText.empty() ? wxString() :
        wxControl::Ellipsize(_L("Go to Wiki"), text_dc, wxELLIPSIZE_END, content_width);
    const wxSize link_size = text_dc.GetTextExtent(link);
    const int key_height = has_key ? gap + dip(20) * int(key.GetCount()) : 0;
    const int link_height = link.empty() ? 0 : std::max(dip(16), link_size.y);
    const int image_y = inset + dip(24) * int(title.GetCount()) + gap + dip(22) * int(description.GetCount()) + key_height + gap;
    const int height = image_y - gap + inset + (has_image ? gap + image_height : 0)
        + (link_height > 0 ? gap + link_height : 0);
    const wxSize card_size(width, height);
    wxBitmap card = make_tip_card_surface(card_size, m_card_scale, m_card_backing_scale, style);
    if (!card.IsOk())
        return false;

    wxRect wiki_link;
    if (has_image) {
        wxMemoryDC dc(card);
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (!gc)
            return false;
        gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(wxBrush(style.illustration));
        gc->DrawRoundedRectangle(inset, image_y, content_width, image_height, dip(6));
        const wxSize size = image.GetSize();
        const double ratio = std::min(double(content_width - 2 * gap) / size.x, double(image_height - 2 * gap) / size.y);
        const double w = size.x * ratio, h = size.y * ratio;
        gc->DrawBitmap(image, inset + (content_width - w) * 0.5, image_y + (image_height - h) * 0.5, w, h);
    }
    {
        wxMemoryDC dc(card);
        dc.SetBackgroundMode(wxBRUSHSTYLE_TRANSPARENT);
        const auto draw_text = [&](const wxString& text, int x, int y, int line_height) {
            dc.DrawText(text, x, y + (line_height - dc.GetTextExtent(text).y) / 2);
        };
        const auto draw_lines = [&](const wxArrayString& rows, int x, int& y, int line_height) {
            for (const auto& row : rows) {
                if (!row.empty())
                    draw_text(row, x, y, line_height);
                y += line_height;
            }
        };
        int y = inset;
        dc.SetFont(title_font);
        dc.SetTextForeground(style.title);
        draw_lines(title, inset, y, dip(24));
        y += gap;
        dc.SetFont(body);
        dc.SetTextForeground(style.description);
        draw_lines(description, inset, y, dip(22));
        if (has_key) {
            y += gap;
            dc.SetFont(metadata_font);
            dc.SetTextForeground(style.parameter_colour((y + 0.5 * (key_height - gap)) / height));
            draw_text(key_label, inset, y, dip(20));
            draw_lines(key, key_x, y, dip(20));
        }
    }
    if (link_height > 0)
        wiki_link = wxRect(inset, height - inset - link_height, link_size.x, link_height);

    for (auto* child : {static_cast<wxWindow*>(m_Title_text), static_cast<wxWindow*>(m_Content_text),
                        static_cast<wxWindow*>(m_KeyText), static_cast<wxWindow*>(m_Url_text),
                        static_cast<wxWindow*>(m_ImgBox)})
        child->Hide();
    m_card_bitmap = card;
    m_wiki_link = wiki_link;
    m_wiki_font = link_font;
    m_wiki_label = link;
    m_wiki_background = wiki_link.IsEmpty() ? wxNullBitmap : card.GetSubBitmap(wiki_link);
    SetCursor(wxNullCursor);
#ifdef __WXMSW__
    set_layered(true);
    const int padding = dip(60);
    const int bottom_padding = padding + dip(16);
    m_card_rect = wxRect(padding, padding, width, height);
    if (!m_wiki_link.IsEmpty())
        m_wiki_link.Offset(padding, padding);
    position_tip(wxSize(width + 2 * padding, height + padding + bottom_padding), m_card_rect);
#else
    m_card_rect = wxRect(wxPoint(), card_size);
    position_tip(card_size, m_card_rect);
#ifndef __WXOSX__
    if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::Create()}) {
        wxGraphicsPath shape = gc->CreatePath();
        shape.AddRoundedRectangle(0, 0, width, height, tip_card_radius * m_card_scale);
        SetShape(shape);
    }
#endif
#endif
    paint_wiki_link();
    Refresh(false);
    return true;
}

void ProcessTip::position_tip(const wxSize& size, const wxRect& card)
{
    const int display = wxDisplay::GetFromPoint(m_pos);
    const wxRect work_area = display == wxNOT_FOUND ? wxDisplay().GetClientArea() : wxDisplay(display).GetClientArea();
    int x = m_pos.x - card.width;
    if (x < work_area.x && m_lineRect.GetRight() + 1 + card.width <= work_area.GetRight() + 1)
        x = m_lineRect.GetRight() + 1;
    x = std::clamp(x, work_area.x, std::max(work_area.x, work_area.GetRight() + 1 - card.width));
    const int y = std::clamp(m_pos.y, work_area.y, std::max(work_area.y, work_area.GetBottom() + 1 - card.height));
    SetSize(x - card.x, y - card.y, size.x, size.y);
}

#ifdef __WXMSW__
void ProcessTip::set_layered(bool layered)
{
    if (m_layered == layered)
        return;
    // wxMSW double buffering sets WS_EX_COMPOSITED, which prevents UpdateLayeredWindow.
    if (layered)
        SetDoubleBuffered(false);
    const auto window = reinterpret_cast<HWND>(GetHandle());
    const auto style = ::GetWindowLongPtr(window, GWL_EXSTYLE);
    ::SetWindowLongPtr(window, GWL_EXSTYLE, layered ? style | WS_EX_LAYERED : style & ~WS_EX_LAYERED);
    if (layered)
        ::SetWindowRgn(window, nullptr, FALSE);
    else
        SetDoubleBuffered(true);
    m_layered = layered;
}

bool ProcessTip::present_card()
{
    const wxImage image = m_card_bitmap.ConvertToImage();
    if (!image.IsOk())
        return false;
    const TipCardStyle& style = tip_card_style(m_card_dark);
    const double radius = tip_card_radius * m_card_scale;
    const double shadow_offset = 16 * m_card_scale;
    const wxSize bounds(image.GetWidth() + 2 * m_card_rect.x,
                        image.GetHeight() + 2 * m_card_rect.y + int(std::lround(shadow_offset)));
    position_tip(bounds, m_card_rect);
    // A 40 DIP blur corresponds to a Gaussian with a 20 DIP standard deviation.
    const double kernel = 20 * m_card_scale * std::sqrt(2.0);
    const auto gaussian_interval = [kernel](double coordinate, double first, double last) {
        return (std::erf((coordinate - first) / kernel) - std::erf((coordinate - last) / kernel)) * 0.5;
    };
    std::vector<double> shadow_columns(bounds.x);
    for (int x = 0; x < bounds.x; ++x)
        shadow_columns[x] = gaussian_interval(x + 0.5, m_card_rect.x, m_card_rect.x + image.GetWidth());

    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = bounds.x;
    info.bmiHeader.biHeight = -bounds.y;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    HDC dc = ::CreateCompatibleDC(nullptr);
    if (!dc)
        return false;
    void* pixels = nullptr;
    HBITMAP dib = ::CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!dib) {
        ::DeleteDC(dc);
        return false;
    }

    auto* dst = static_cast<unsigned char*>(pixels);
    const auto* face = image.GetData();
    for (int y = 0; y < bounds.y; ++y) {
        const double row = gaussian_interval(y + 0.5 - shadow_offset, m_card_rect.y, m_card_rect.y + image.GetHeight());
        for (int x = 0; x < bounds.x; ++x, dst += 4) {
            double coverage = 0.0;
            const unsigned char* pixel = nullptr;
            if (m_card_rect.Contains(x, y)) {
                const int face_x = x - m_card_rect.x, face_y = y - m_card_rect.y;
                coverage = rounded_tip_coverage(face_x + 0.5, face_y + 0.5, image.GetWidth(), image.GetHeight(), radius);
                pixel = face + 3 * (face_y * image.GetWidth() + face_x);
            }
            const double shadow = style.shadow_opacity * shadow_columns[x] * row * (1.0 - coverage);
            for (int channel = 0; channel < 3; ++channel) {
                const int rgb = 2 - channel; // The DIB stores colour channels in BGR order.
                dst[channel] = static_cast<unsigned char>(std::lround(style.shadow_rgb[rgb] * shadow +
                    (pixel ? pixel[rgb] * coverage : 0)));
            }
            dst[3] = static_cast<unsigned char>(std::lround(255 * (coverage + shadow)));
        }
    }

    const HGDIOBJ previous = ::SelectObject(dc, dib);
    const wxPoint position = GetScreenPosition();
    POINT destination = {position.x, position.y}, source = {0, 0};
    SIZE size = {bounds.x, bounds.y};
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    const bool presented = ::UpdateLayeredWindow(reinterpret_cast<HWND>(GetHandle()), nullptr, &destination, &size,
                                                 dc, &source, 0, &blend, ULW_ALPHA) != 0;
    ::SelectObject(dc, previous);
    ::DeleteObject(dib);
    ::DeleteDC(dc);
    return presented;
}

WXLRESULT ProcessTip::MSWWindowProc(WXUINT message, WXWPARAM wparam, WXLPARAM lparam)
{
    if (message == WM_NCHITTEST && m_layered &&
        !m_card_rect.Contains(ScreenToClient(wxPoint(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)))))
        return HTTRANSPARENT;
    return wxPopupTransientWindow::MSWWindowProc(message, wparam, lparam);
}
#endif

void ProcessTip::themeChanged()
{
    bool is_dark = wxGetApp().dark_mode();
    SetBackgroundColour(is_dark ? wxColor("#222222") : wxColor("#F7F8FA"));

    const wxColour fontColor = is_dark ? wxColour("#DBDBDB") : wxColour("#222222");
    m_Title_text->SetForegroundColour(fontColor);
    m_Content_text->SetForegroundColour(fontColor);
    m_Url_text->SetForegroundColour(is_dark ? wxColour("#77DDA1") : wxColour("#087A43"));
    m_KeyText->SetForegroundColour(fontColor);
    m_ImgBox->SetBackgroundColour(is_dark ? wxColour("#414143"):wxColour("#e1e4e9"));
    m_Url_text->Refresh(); 
}

MarkdownTip::MarkdownTip()
    : wxPopupTransientWindow(wxGetApp().mainframe, wxBORDER_NONE)
{
    wxBoxSizer* topsizer = new wxBoxSizer(wxVERTICAL);

    _tipView = CreateTipView(this);
    topsizer->Add(_tipView, wxSizerFlags().Expand().Proportion(1));

    SetSizer(topsizer);
    SetSize({400, 300});

    LoadStyle();

    _timer = new wxTimer;
    _timer->Bind(wxEVT_TIMER, &MarkdownTip::OnTimer, this);
}

MarkdownTip::~MarkdownTip() { delete _timer; }

void MarkdownTip::LoadStyle()
{
    _language = GUI::into_u8(GUI::wxGetApp().current_language_code());
    fs::path ph(data_dir());
    ph /= "resources/tooltip/common/styled.html";
    _data_dir = true;
    if (!fs::exists(ph)) {
        ph = resources_dir();
        ph /= "tooltip/styled.html";
        _data_dir = false;
    }
    auto url = ph.string();
    std::replace(url.begin(), url.end(), '\\', '/');
    url = "file:///" + url;
    _tipView->LoadURL(from_u8(url));
    _lastTip.clear();
}

bool MarkdownTip::ShowTip(wxPoint pos, std::string const& tip, std::string const& tooltip, std::string img)
{
    auto size = this->GetSize();
    if (tip.empty()) {
        if (_tipView->GetParent() != this)
            return false;
        if (pos.x) {
            _hide = true;
            BOOST_LOG_TRIVIAL(info) << "MarkdownTip::ShowTip: hide soon on empty tip.";
            this->Hide();
        }
        else if (!_hide) {
            _hide = true;
            BOOST_LOG_TRIVIAL(info) << "MarkdownTip::ShowTip: start hide timer (300)...";
            _timer->StartOnce(300);
        }
        return false;
    }
    bool tipChanged = _lastTip != tip;
    if (tipChanged) {
        auto content = LoadTip(tip, tooltip);
        content += "\n";
           
        if (!img.empty())
        {
            std::string url = Slic3r::var(img);
            content += std::string("<img style=\"padding-top:10px\" src=\"file:///") + url + "#pic_center" + std::string("\" width =\"150\" height=\"120\" />");
        }

        if (content.empty()) {
            _hide = true;
            this->Hide();
            BOOST_LOG_TRIVIAL(info) << "MarkdownTip::ShowTip: hide soon on empty content.";
            return false;
        }
        auto script = "window.showMarkdown('" + url_encode(content) + "', true);";
        if (!_pendingScript.empty()) {
            _pendingScript = script;
        }
        else {
            RunScript(script);
        }
        _lastTip = tip;
        if (_tipView->GetParent() == this)
            this->Hide();
    }
    if (_tipView->GetParent() == this) {
        wxSize size = wxDisplay(this).GetClientArea().GetSize();
        _requestPos = pos;
        if (pos.y + this->GetSize().y > size.y)
            pos.y = size.y - this->GetSize().y;
        this->SetPosition(pos);
        if (tipChanged || _hide) {
            _hide = false;
            BOOST_LOG_TRIVIAL(info) << "MarkdownTip::ShowTip: start show timer (500)...";
            _timer->StartOnce(500);
        }
    }
    return true;
}

bool MarkdownTip::ShowTip(wxPoint pos, std::string const& tip) 
{
    auto size = this->GetSize();
    if (tip.empty()) {
        if (_tipView->GetParent() != this)
            return false;
        if (pos.x) {
            _hide = true;
            BOOST_LOG_TRIVIAL(info) << "MarkdownTip::ShowTip: hide soon on empty tip.";
            this->Hide();
        } else if (!_hide) {
            _hide = true;
            BOOST_LOG_TRIVIAL(info) << "MarkdownTip::ShowTip: start hide timer (300)...";
            _timer->StartOnce(300);
        }
        return false;
    }
    bool tipChanged = _lastTip != tip;
    if (tipChanged) {
        auto content = LoadTip(tip, m_Content.CS_Title + m_Content.CS_Content);
        content += "\n";

        if (!m_Content.CS_Image.empty()) {
            std::string url = Slic3r::var(m_Content.CS_Image);
            content += std::string("<div style=\"background-color:#313131; border-radius:0px; padding:0px; display:flex; justify-content:center; align-items:center; width:226px; height:227px;\">") +
                       std::string("<img style=\"margin:0 auto; display:block;\" src=\"file:///") + url +
                       std::string("\" width=\"150\" height=\"120\" /></div>");
        }
        content += "\n\n";
        content += m_Content.CS_URL;

        if (content.empty()) {
            _hide = true;
            this->Hide();
            BOOST_LOG_TRIVIAL(info) << "MarkdownTip::ShowTip: hide soon on empty content.";
            return false;
        }
        auto script = "window.showMarkdown('" + url_encode(content) + "', true);";
        if (!_pendingScript.empty()) {
            _pendingScript = script;
        } else {
            RunScript(script);
        }
        _lastTip = tip;
        if (_tipView->GetParent() == this)
            this->Hide();
    }
    if (_tipView->GetParent() == this) {
        wxSize size = wxDisplay(this).GetClientArea().GetSize();
        _requestPos = pos;
        if (pos.y + this->GetSize().y > size.y)
            pos.y = size.y - this->GetSize().y;
        this->SetPosition(pos);
        if (tipChanged || _hide) {
            _hide = false;
            BOOST_LOG_TRIVIAL(info) << "MarkdownTip::ShowTip: start show timer (500)...";
            _timer->StartOnce(500);
        }
    }
    return true;
}

std::string MarkdownTip::LoadTip(std::string const &tip, std::string const &tooltip)
{
    fs::path ph;
    wxString file;
    wxFile   f;
    if (_data_dir) {
        if (!_language.empty()) {
            ph = data_dir();
            ph /= "resources/tooltip/" + _language +  "/" + tip + ".md";
            file = from_u8(ph.string());
            if (wxFile::Exists(file) && f.Open(file)) {
                std::string content(f.Length(), 0);
                f.Read(&content[0], content.size());
                return content;
            }
        }
        ph = data_dir();
        ph /= "resources/tooltip/common/" + tip + ".md";
        file = from_u8(ph.string());
        if (wxFile::Exists(file) && f.Open(file)) {
            std::string content(f.Length(), 0);
            f.Read(&content[0], content.size());
            return content;
        }
    }
    /*
    file = var("tooltips.zip");
    if (wxFile::Exists(file) && f.Open(file)) {
        wxFileInputStream fs(f);
        wxZipInputStream zip(fs);
        file = tip + ".md";
        while (auto e = zip.GetNextEntry()) {
            if (e->GetName() == file) {
                if (zip.OpenEntry(*e)) {
                    std::string content(f.Length(), 0);
                    zip.Read(&content[0], content.size());
                    return content;
                }
                break;
            }
        }
    }
    */
    ph = resources_dir();
    ph /= "tooltip/" + _language + "/" + tip + ".md";
    file = from_u8(ph.string());
    if (wxFile::Exists(file) && f.Open(file)) {
        std::string content(f.Length(), 0);
        f.Read(&content[0], content.size());
        return content;
    }
    ph = resources_dir();
    ph /= "tooltip/" + tip + ".md";
    file = from_u8(ph.string());
    if (wxFile::Exists(file) && f.Open(file)) {
        std::string content(f.Length(), 0);
        f.Read(&content[0], content.size());
        return content;
    }
    if (!tooltip.empty()) return "#### " + _utf8(tip) + "\n" + tooltip;
    return (_tipView->GetParent() == this && tip.empty()) ? "" : LoadTip("", "");
}

void MarkdownTip::RunScript(std::string const& script)
{
    WebView::RunScript(_tipView, script);
}

wxWebView* MarkdownTip::CreateTipView(wxWindow* parent)
{
    wxWebView *tipView = WebView::CreateWebView(parent, "");
    Bind(wxEVT_WEBVIEW_LOADED, &MarkdownTip::OnLoaded, this);
    Bind(wxEVT_WEBVIEW_TITLE_CHANGED, &MarkdownTip::OnTitleChanged, this);
    Bind(wxEVT_WEBVIEW_ERROR, &MarkdownTip::OnError, this);
    return tipView;
}

void MarkdownTip::OnLoaded(wxWebViewEvent& event)
{
}

void MarkdownTip::OnTitleChanged(wxWebViewEvent& event)
{
    if (!_pendingScript.empty()) {
        RunScript(_pendingScript);
        _pendingScript.clear();
        return;
    }
#ifdef __linux__
    wxString str = "0";
#else
    wxString str = event.GetString();
#endif
    double height = 0;
    if (str.ToDouble(&height)) {
        if (height > _lastHeight - 10 && height < _lastHeight + 10)
            return;
        _lastHeight = height;
        height *= 1.25; height += 50;
        wxSize size = wxDisplay(this).GetClientArea().GetSize();
        if (height > size.y)
            height = size.y;
        wxPoint pos = _requestPos;
        if (pos.y + height > size.y)
            pos.y = size.y - height;
        this->SetSize({242, (int)height });
        this->SetPosition(pos);
    }
}
void MarkdownTip::OnError(wxWebViewEvent& event)
{
}

void MarkdownTip::OnTimer(wxTimerEvent& event)
{
    if (_hide) {
        wxPoint pos = ScreenToClient(wxGetMousePosition());
        if (GetClientRect().Contains(pos)) {
            BOOST_LOG_TRIVIAL(info) << "MarkdownTip::OnTimer: restart hide timer...";
            _timer->StartOnce();
            return;
        }
        BOOST_LOG_TRIVIAL(info) << "MarkdownTip::OnTimer: hide.";
        this->Hide();
    } else {
        BOOST_LOG_TRIVIAL(info) << "MarkdownTip::OnTimer: show.";
        this->Show();
    }
}

MarkdownTip* MarkdownTip::markdownTip(bool create)
{
    static MarkdownTip * markdownTip = nullptr;
    if (markdownTip == nullptr && create)
        markdownTip = new MarkdownTip;
    return markdownTip;
}

bool MarkdownTip::ShowTip(std::string const& tip, std::string const& tooltip, wxPoint pos, std::string img /*= ""*/)
{
#ifdef NDEBUG
    return false;
#endif
    return markdownTip()->ShowTip(pos, tip, tooltip, img);
}

bool MarkdownTip::ShowTip(std::string const& tip,
             std::string const& tooltip_title,
             std::string const& tooltip_content,
             std::string const& tooltip_img,
             std::string const& tooltip_url,
             wxPoint            pos)
{
    markdownTip()->m_Content.CS_Title = tooltip_title;
    markdownTip()->m_Content.CS_Content = tooltip_content;
    markdownTip()->m_Content.CS_URL   = tooltip_url;
    markdownTip()->m_Content.CS_Image = tooltip_img;

#ifdef NDEBUG
    return false;
#endif
    return markdownTip()->ShowTip(pos, tip);
}

void MarkdownTip::ExitTip()
{
    //if (auto tip = markdownTip(false))
    //    tip->Destroy();
}

void MarkdownTip::Reload()
{
    if (auto tip = markdownTip(false)) 
        tip->LoadStyle();
}

void MarkdownTip::Recreate(wxWindow *parent)
{
    if (auto tip = markdownTip(false)) {
        tip->Reparent(parent);
        tip->LoadStyle(); // switch language
    }
}

wxWindow* MarkdownTip::AttachTo(wxWindow* parent)
{
    MarkdownTip& tip = *markdownTip();
    tip._tipView = tip.CreateTipView(parent);
    tip._pendingScript = " ";
    return tip._tipView;
}

wxWindow* MarkdownTip::DetachFrom(wxWindow* parent)
{
    MarkdownTip& tip = *markdownTip();
    if (tip._tipView->GetParent() == parent) {
        tip.Destroy();
    }
    return NULL;
}

MarkdownTip* MarkdownTip::instance() 
{ return markdownTip(); }
}
}

void ProcessTip::OnPaint(wxPaintEvent& event)
{
    ParameterSwitchTrace trace("Tip.paint", this, 5);
#ifdef __WXMSW__
    if (m_layered) {
        wxPaintDC dc(this);
        return;
    }
#endif
#ifdef __WXOSX__
    wxPaintDC dc(this);
#else
    wxAutoBufferedPaintDC dc(this);
#endif
    if (m_card_bitmap.IsOk()) {
#ifdef __WXOSX__
        if (auto* gc = dc.GetGraphicsContext()) {
            // Replace the alpha on each repaint, including partially covered edges.
            const auto previous = gc->GetCompositionMode();
            gc->SetCompositionMode(wxCOMPOSITION_SOURCE);
            dc.DrawBitmap(m_card_bitmap, 0, 0);
            gc->SetCompositionMode(previous);
            return;
        }
#endif
        dc.DrawBitmap(m_card_bitmap, 0, 0);
        return;
    }

    const bool     is_dark = wxGetApp().dark_mode();
    const wxColour bg      = is_dark ? wxColour("#222222") : wxColour("#F7F8FA");

    dc.SetBackground(wxBrush(bg));
    dc.Clear();

    wxRect    rect      = GetClientRect();
    const int shadow_px = FromDIP(2);
    wxRect    card      = rect.Deflate(shadow_px);

    if (wxGraphicsContext* gc = wxGraphicsContext::Create(dc)) {
        gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
        gc->SetPen(*wxTRANSPARENT_PEN);

        const int max_alpha = is_dark ? 45 : 30;
        for (int i = 1; i <= shadow_px; ++i) {
            const double        t = 1.0 - double(i - 1) / double(shadow_px);
            const unsigned char a = (unsigned char) (max_alpha * t);
            const wxColour      c(34, 34, 34, a);
            wxGraphicsPath      path = gc->CreatePath();
            path.AddRoundedRectangle(card.x - i, card.y - i, card.width + 2 * i, card.height + 2 * i, 0);
            gc->SetBrush(wxBrush(c));
            gc->FillPath(path);
        }

        wxRect inner = card.Deflate(FromDIP(1));
        if (inner.width > 0 && inner.height > 0) {
            wxGraphicsPath bg_path = gc->CreatePath();
            bg_path.AddRoundedRectangle(inner.x, inner.y, inner.width, inner.height, 0);
            gc->SetBrush(wxBrush(bg));
            gc->FillPath(bg_path);;
        }

        delete gc;
    }

#ifndef __WXOSX__
    wxRect    shape_rect   = card.Inflate(shadow_px);
    SetShape(shape_rect);
#endif
}
