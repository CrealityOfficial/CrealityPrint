#include "AboutDialog.hpp"
#include "I18N.hpp"

#include "libslic3r/Utils.hpp"
#include "libslic3r/Color.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "format.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/Label.hpp"

#include <algorithm>
#include <string>
#include <wx/arrstr.h>
#include <wx/clipbrd.h>
#include <wx/dcclient.h>
#include <wx/gdicmn.h>
#include <wx/string.h>
#include "libslic3r/common_header/common_header.h"
namespace Slic3r {
namespace GUI {

AboutDialogLogo::AboutDialogLogo(wxWindow* parent)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize)
{
    this->SetBackgroundColour(*wxWHITE);
    this->logo = ScalableBitmap(this, Slic3r::var(Slic3r::CxBuildInfo::getIconName() +"_192px.png"), wxBITMAP_TYPE_PNG);
    this->SetMinSize(this->logo.GetBmpSize());

    this->Bind(wxEVT_PAINT, &AboutDialogLogo::onRepaint, this);
}

void AboutDialogLogo::onRepaint(wxEvent &event)
{
    wxPaintDC dc(this);
    dc.SetBackgroundMode(wxTRANSPARENT);

    wxSize size = this->GetSize();
    int logo_w = this->logo.GetBmpWidth();
    int logo_h = this->logo.GetBmpHeight();
    dc.DrawBitmap(this->logo.bmp(), (size.GetWidth() - logo_w)/2, (size.GetHeight() - logo_h)/2, true);

    event.Skip();
}


// -----------------------------------------
// CopyrightsDialog
// -----------------------------------------
CopyrightsDialog::CopyrightsDialog()
    : DPIDialog(static_cast<wxWindow*>(wxGetApp().mainframe), wxID_ANY, from_u8((boost::format("%1% - %2%")
        % (wxGetApp().is_editor() ? SLIC3R_APP_FULL_NAME : GCODEVIEWER_APP_NAME)
        % _utf8(L("Portions copyright"))).str()),
        wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
{
    this->SetFont(wxGetApp().normal_font());
	this->SetBackgroundColour(*wxWHITE);
    // crealiyprint.ico
    std::string icon_path = (boost::format("%1%/images/%2%.ico") % resources_dir() % Slic3r::CxBuildInfo::getIconName()).str();
    SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));

    wxStaticLine *staticline1 = new wxStaticLine( this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxLI_HORIZONTAL );

	auto sizer = new wxBoxSizer(wxVERTICAL);
    //sizer->Add( staticline1, 0, wxEXPAND | wxALL, 5 );

    fill_entries();

    m_html = new wxHtmlWindow(this, wxID_ANY, wxDefaultPosition,
                              wxSize(40 * em_unit(), 20 * em_unit()), wxHW_SCROLLBAR_AUTO);
    m_html->SetMinSize(wxSize(FromDIP(870),FromDIP(520)));
    m_html->SetBackgroundColour(*wxWHITE);
    wxFont font = get_default_font(this);
    const int fs = font.GetPointSize();
    const int fs2 = static_cast<int>(1.2f*fs);
    int size[] = { fs, fs, fs, fs, fs2, fs2, fs2 };

    m_html->SetFonts(font.GetFaceName(), font.GetFaceName(), size);
    m_html->SetBorders(2);
    m_html->SetPage(get_html_text());

    sizer->Add(m_html, 1, wxEXPAND | wxALL, 15);
    m_html->Bind(wxEVT_HTML_LINK_CLICKED, &CopyrightsDialog::onLinkClicked, this);

    SetSizer(sizer);
    sizer->SetSizeHints(this);
    CenterOnParent();
    wxGetApp().UpdateDlgDarkUI(this);
}

void CopyrightsDialog::fill_entries()
{
    m_entries = {
        { "Admesh",                                         "",      "https://admesh.readthedocs.io/" },
        { "Anti-Grain Geometry",                            "",      "http://antigrain.com" },
        { "ArcWelderLib",                                   "",      "https://plugins.octoprint.org/plugins/arc_welder" },
        { "Boost",                                          "",      "http://www.boost.org" },
        { "Cereal",                                         "",      "http://uscilab.github.io/cereal" },
        { "CGAL",                                           "",      "https://www.cgal.org" },
        { "Clipper",                                        "",      "http://www.angusj.co" },
        { "libcurl",                                        "",      "https://curl.se/libcurl" },
        { "Eigen3",                                         "",      "http://eigen.tuxfamily.org" },
        { "Expat",                                          "",      "http://www.libexpat.org" },
        { "fast_float",                                     "",      "https://github.com/fastfloat/fast_float" },
        { "GLAD (OpenGL loader)",                         "",      "https://glad.dav1d.de" },
        { "GLFW",                                           "",      "https://www.glfw.org" },
        { "GNU gettext",                                    "",      "https://www.gnu.org/software/gettext" },
        { "ImGUI",                                          "",      "https://github.com/ocornut/imgui" },
        { "ImGuizmo",                                       "",      "https://github.com/CedricGuillemet/ImGuizmo" },
        { "Libigl",                                         "",      "https://libigl.github.io" },
        { "libnest2d",                                      "",      "https://github.com/tamasmeszaros/libnest2d" },
        { "lib_fts",                                        "",      "https://www.forrestthewoods.com" },
        { "Mesa 3D",                                        "",      "https://mesa3d.org" },
        { "Miniz",                                          "",      "https://github.com/richgel999/miniz" },
        { "Nanosvg",                                        "",      "https://github.com/memononen/nanosvg" },
        { "nlohmann/json",                                  "",      "https://json.nlohmann.me" },
        { "Qhull",                                          "",      "http://qhull.org" },
        { "Open Cascade",                                   "",      "https://www.opencascade.com" },
        { "OpenGL",                                         "",      "https://www.opengl.org" },
        { "PoEdit",                                         "",      "https://poedit.net" },
        { "PrusaSlicer",                                    "",      "https://www.prusa3d.com" },
        { "Real-Time DXT1/DXT5 C compression library",      "",      "https://github.com/Cyan4973/RygsDXTc" },
        { "SemVer",                                         "",      "https://semver.org" },
        { "Shinyprofiler",                                  "",      "https://code.google.com/p/shinyprofiler" },
        { "SuperSlicer",                                    "",      "https://github.com/supermerill/SuperSlicer" },
        { "TBB",                                            "",      "https://www.intel.cn/content/www/cn/zh/developer/tools/oneapi/onetbb.html" },
        { "wxWidgets",                                      "",      "https://www.wxwidgets.org" },
        { "zlib",                                           "",      "http://zlib.net" },

    };
}

wxString CopyrightsDialog::get_html_text()
{
    wxColour bgr_clr = wxGetApp().get_window_default_clr();//wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOW);

    const auto text_clr = wxGetApp().get_label_clr_default();// wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOWTEXT);
    const auto text_clr_str = encode_color(ColorRGB(text_clr.Red(), text_clr.Green(), text_clr.Blue()));
    const auto bgr_clr_str = encode_color(ColorRGB(bgr_clr.Red(), bgr_clr.Green(), bgr_clr.Blue()));

    const wxString copyright_str = _L("Copyright") + "&copy; ";

    wxString text = wxString::Format(
        "<html>"
            "<body bgcolor= %s link= %s>"
            "<font color=%s>"
                "<font size=\"5\">%s</font><br/>"
                "<font size=\"5\">%s</font>"
                "<a href=\"%s\">%s.</a><br/>"
                "<font size=\"5\">%s.</font><br/>"
                "<br /><br />"
                "<font size=\"5\">%s</font><br/>"
                "<font size=\"5\">%s:</font><br/>"
                "<br />"
                "<font size=\"3\">",
         bgr_clr_str, text_clr_str, text_clr_str,
        _L("License"),
        _L("CrealityPrint is licensed under "),
        "https://www.gnu.org/licenses/agpl-3.0.html",_L("GNU Affero General Public License, version 3"),
        _L("CrealityPrint is based on PrusaSlicer and BambuStudio"),
        _L("Libraries"),
        _L("This software uses open source components whose copyright and other proprietary rights belong to their respective owners"));

    for (auto& entry : m_entries) {
        text += format_wxstr(
                    "%s<br/>"
                    , entry.lib_name);

         text += wxString::Format(
                    "<a href=\"%s\">%s</a><br/><br/>"
                    , entry.link, entry.link);
    }

    text += wxString(
                "</font>"
            "</font>"
            "</body>"
        "</html>");

    return text;
}

void CopyrightsDialog::on_dpi_changed(const wxRect &suggested_rect)
{
    const wxFont& font = GetFont();
    const int fs = font.GetPointSize();
    const int fs2 = static_cast<int>(1.2f*fs);
    int font_size[] = { fs, fs, fs, fs, fs2, fs2, fs2 };

    m_html->SetFonts(font.GetFaceName(), font.GetFaceName(), font_size);

    const int& em = em_unit();

    msw_buttons_rescale(this, em, { wxID_CLOSE });

    const wxSize& size = wxSize(40 * em, 20 * em);

    m_html->SetMinSize(size);
    m_html->Refresh();

    SetMinSize(size);
    Fit();

    Refresh();
}

void CopyrightsDialog::onLinkClicked(wxHtmlLinkEvent &event)
{
    wxGetApp().open_browser_with_warning_dialog(event.GetLinkInfo().GetHref());
    event.Skip(false);
}

void CopyrightsDialog::onCloseDialog(wxEvent &)
{
     this->EndModal(wxID_CLOSE);
}

AboutDialog::AboutDialog()
    : StyledDialog(static_cast<wxWindow *>(wxGetApp().mainframe),wxID_ANY,_L("About Us"),wxDefaultPosition,
        wxDefaultSize, /*wxCAPTION*/wxDEFAULT_DIALOG_STYLE)
{
    SetFont(wxGetApp().normal_font());
    const wxColour font_bg = DialogStyle::Surface();
    SetBackgroundColour(font_bg);

    std::string icon_path = (boost::format("%1%/images/%2%.ico") % resources_dir() % Slic3r::CxBuildInfo::getIconName()).str();
    SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));

    // wxPanel *m_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(FromDIP(560), FromDIP(237)), wxTAB_TRAVERSAL);
    wxPanel *m_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
    m_panel->SetBackgroundColour(font_bg);

    wxBoxSizer *panel_versizer = new wxBoxSizer(wxVERTICAL);

    m_panel->SetSizer(panel_versizer);

    wxBoxSizer *ver_sizer = new wxBoxSizer(wxVERTICAL);

	auto main_sizer = new wxBoxSizer(wxVERTICAL);
    main_sizer->Add(m_panel, 0, wxEXPAND | wxALL, 0);
    main_sizer->Add(ver_sizer, 0, wxEXPAND | wxALL, 0);

    //const wxColour font_text_clr = wxGetApp().dark_mode() ?  wxColour("#FFFFFF") : wxColour("#000000");
    bool is_zh = wxGetApp().app_config->get("language") == "zh_CN";

    // logo and creality_name text
    m_logo_bitmap = ScalableBitmap(m_panel, Slic3r::CxBuildInfo::getIconName(), 32);
    m_logo = new wxStaticBitmap(m_panel, wxID_ANY, m_logo_bitmap.bmp(), wxDefaultPosition,wxDefaultSize, 0);
    // m_logo->SetSizer(vesizer);

    // vesizer->Add(0, FromDIP(80), 1, wxEXPAND, FromDIP(5));
    std::string   name_text     = "Creality Print";
    wxStaticText* creality_name = new wxStaticText(m_panel, wxID_ANY, name_text.c_str(), wxDefaultPosition, wxDefaultSize);
    creality_name->SetFont(Label::Body_14);
    creality_name->SetBackgroundColour(font_bg);
    // vesizer->Add(creality_name, 0, wxALL | wxALIGN_CENTER_HORIZONTAL, FromDIP(5));

    wxBoxSizer* top_sizer = new wxBoxSizer(wxHORIZONTAL);
    // Add horizontal spacer to move m_logo to the right
    top_sizer->AddSpacer(FromDIP(30));
    top_sizer->Add(m_logo, 0, wxALL | wxALIGN_LEFT, FromDIP(5));
    top_sizer->Add(creality_name, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(5));

    // Add vertical spacer to move down m_logo a little bit
    panel_versizer->AddSpacer(FromDIP(18));
    panel_versizer->Add(top_sizer, 0, wxALL | wxEXPAND, 0);

    panel_versizer->AddSpacer(FromDIP(14));

    m_official_introduction = new wxStaticText(m_panel, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                               wxDefaultSize, wxST_NO_AUTORESIZE);
    m_official_introduction->SetFont(Label::Body_14);
    m_official_introduction->SetBackgroundColour(font_bg);
    panel_versizer->Add(m_official_introduction, 0, wxEXPAND | wxALL, FromDIP(12));

    panel_versizer->AddStretchSpacer();

    // version
    {
        auto version_string = _L("Creality Print ") + " V" + std::string(CREALITYPRINT_VERSION) + " " + get_vertion_type();
        wxStaticText* version_text = new wxStaticText(m_panel, wxID_ANY, version_string.c_str(), wxDefaultPosition, wxDefaultSize);
        version_text->SetFont(Label::Body_14);
        version_text->SetBackgroundColour(font_bg);
        version_text->SetLabel(version_string);

        panel_versizer->Add(version_text, 0, wxLEFT, FromDIP(10));
    }

    auto* text_sizer = new wxBoxSizer(wxVERTICAL);
    text_sizer->AddSpacer(FromDIP(33));
    const int inset = FromDIP(15);
    const int text_width = FromDIP(760) - 2 * inset;
    const wxString credits[] = {
        _L("Creality Print ") + " V" + std::string(CREALITYPRINT_VERSION) + " " + _L("engine_copyright1"),
        _L("engine_copyright2"), _L("engine_copyright3"), _L("engine_copyright4")
    };
    for (const wxString& credit : credits) {
        auto* text = new wxStaticText(this, wxID_ANY, wxEmptyString);
        text->SetBackgroundColour(font_bg);
        text->SetFont(Label::Body_13);
        wxClientDC dc(text);
        dc.SetFont(text->GetFont());
        wxString wrapped;
        Label::split_lines(dc, text_width, credit, wrapped);
        text->SetLabelText(wrapped);
        text_sizer->Add(text, 0, wxEXPAND | wxTOP | wxBOTTOM, FromDIP(3));
    }
    ver_sizer->Add(text_sizer, 0, wxEXPAND | wxLEFT | wxRIGHT, inset);

    wxBoxSizer *info_sizer  = new wxBoxSizer(wxHORIZONTAL);

    info_sizer->AddSpacer(FromDIP(15));
    wxStaticText *website_text = new wxStaticText(this, wxID_ANY, _L("aboutusdialog_webside") + " ", wxDefaultPosition, wxDefaultSize);
    website_text->SetBackgroundColour(font_bg);
    info_sizer->Add(website_text, 0, wxALL | wxALIGN_LEFT , 0);
    m_website_html = new wxStaticText(this, wxID_ANY, "");
    {
         bool is_dark = Slic3r::GUI::wxGetApp().dark_mode();
         wxColour color = is_dark ? wxColor("#4287FF") : wxColour("#387DFF");
         wxString website_url = _L("offical_webside");

          //m_website_html->SetBackgroundColour(wxColour(1, 200, 200));
          m_website_html->SetForegroundColour(color);
          m_website_html->SetLabel(website_url);
          m_website_html->SetCursor(wxCURSOR_HAND);
          m_website_html->Bind(wxEVT_LEFT_DOWN, [this, website_url](wxMouseEvent&) {
              wxGetApp().open_browser_with_warning_dialog(website_url);
              });
          info_sizer->Add(m_website_html, 1, wxALL | wxALIGN_LEFT, 0);
          m_website_html->Bind(wxEVT_HTML_LINK_CLICKED, &AboutDialog::onLinkClicked, this);
      }

    info_sizer->AddSpacer(FromDIP(5));
    wxStaticText *email_text = new wxStaticText(this, wxID_ANY, _L("aboutusdialog_email") + " ", wxDefaultPosition, wxDefaultSize);
    email_text->SetBackgroundColour(font_bg);
    info_sizer->Add(email_text, 0, wxLEFT | wxALIGN_LEFT , 0);
    info_sizer->AddSpacer(FromDIP(5));
    m_email_html = new wxStaticText(this, wxID_ANY,"");
    {
          wxString email_url = _L("offical_email");
          bool is_dark = Slic3r::GUI::wxGetApp().dark_mode();
          wxColour color = is_dark ? wxColor("#4287FF") : wxColour("#387DFF");
          wxString website_url = _L("offical_webside");

          //m_email_html->SetMinSize(wxSize(FromDIP(-1), FromDIP(16)));
          //m_email_html->SetBackgroundColour(wxColour(122, 122, 122));
          m_email_html->SetForegroundColour(color);
          m_email_html->SetLabel(email_url);
          m_email_html->SetCursor(wxCURSOR_HAND);
          m_email_html->Bind(wxEVT_LEFT_DOWN, [this, website_url](wxMouseEvent&) {
              wxGetApp().open_browser_with_warning_dialog(website_url);
              });
          info_sizer->Add(m_email_html, 1, wxALL | wxALIGN_LEFT, 0);
          m_email_html->Bind(wxEVT_HTML_LINK_CLICKED, &AboutDialog::onLinkClicked, this);
      }

    info_sizer->AddSpacer(FromDIP(5));

    wxStaticText *telephone_text = new wxStaticText(this, wxID_ANY, _L("aboutusdialog_telephone"), wxDefaultPosition, wxDefaultSize);
    telephone_text->SetBackgroundColour(font_bg);
    info_sizer->Add(telephone_text, 0, wxALL | wxALIGN_LEFT , 0);

    info_sizer->AddSpacer(FromDIP(5));

    wxStaticText *telephone_number_text = new wxStaticText(this, wxID_ANY, _L("offical_telephone"), wxDefaultPosition, wxDefaultSize);
    telephone_number_text->SetBackgroundColour(font_bg);
    info_sizer->Add(telephone_number_text, 0, wxALL | wxALIGN_LEFT , 0);

    info_sizer->AddSpacer(is_zh ? FromDIP(200) : FromDIP(130));

    ver_sizer->Add( 0, 0, 0, wxTOP, FromDIP(43));

    ver_sizer->Add(info_sizer, 0, wxALL | wxEXPAND, FromDIP(0));

    wxBoxSizer *copyright_ver_sizer = new wxBoxSizer(wxVERTICAL);
    wxBoxSizer *copyright_hor_sizer = new wxBoxSizer(wxHORIZONTAL);

    copyright_hor_sizer->Add(copyright_ver_sizer, 0, wxLEFT, FromDIP(15));

    wxStaticText *software_copyright_text = new wxStaticText(this, wxID_ANY, _L("sofrware_copyright"), wxDefaultPosition, wxDefaultSize);
    software_copyright_text->SetBackgroundColour(font_bg);

    copyright_ver_sizer->Add(software_copyright_text, 0, wxALL , 0);

    //Add "Portions copyright" button
    Button* button_portions = new Button(this,_L("Portions copyright"));
    DialogStyle::StyleAction(*button_portions);
    button_portions->SetMinSize(wxSize(FromDIP(120), FromDIP(24)));

    wxBoxSizer *copyright_button_ver = new wxBoxSizer(wxVERTICAL);
    copyright_button_ver->Add( 0, 0, 0, wxTOP, FromDIP(10));
    copyright_button_ver->Add(button_portions, 0, wxALL,0);

    copyright_hor_sizer->AddStretchSpacer();
    copyright_hor_sizer->Add(copyright_button_ver, 0, wxRIGHT, FromDIP(20));

    ver_sizer->Add(copyright_hor_sizer, 0, wxEXPAND ,0);
    ver_sizer->Add( 0, 0, 0, wxTOP, FromDIP(30));
    button_portions->Bind(wxEVT_BUTTON, &AboutDialog::onCopyrightBtn, this);

    wxGetApp().UpdateDlgDarkUI(this);
    layout_official_introduction();
    SetDialogContentSizer(main_sizer);
    Layout();
    Fit();
    CenterOnParent();
}

void AboutDialog::layout_official_introduction()
{
    auto* text = m_official_introduction;
    auto* panel = text->GetParent();
    const int margin = FromDIP(12);
    panel->SetMinSize(wxSize(FromDIP(760), -1));
    panel->GetSizer()->GetItem(text)->SetBorder(margin);
    // Let the rest of the dialog determine the width before measuring the paragraph.
    text->SetMinSize(wxSize(0, -1));
    const int text_width = panel->GetContainingSizer()->GetMinSize().x - 2 * margin;

    // The catalog's single line breaks were inserted for the old dialog width.
    const std::string language = wxGetApp().app_config->get("language");
    const bool separate_words = language != "zh_CN" && language != "zh_TW" && language != "ja";
    wxString paragraph;
    for (wxString line : wxSplit(wxControl::GetLabelText(_L("official_introduction")), '\n', '\0')) {
        line.Trim().Trim(false);
        if (line.empty())
            continue;
        if (separate_words && !paragraph.empty())
            paragraph += ' ';
        paragraph += line;
    }

    wxClientDC dc(text);
    dc.SetFont(text->GetFont());
    wxString wrapped;
    const wxSize extent = Label::split_lines(dc, text_width, paragraph, wrapped);
    text->SetLabelText(wrapped);
    text->SetMinSize(wxSize(0, std::max(extent.y, text->GetBestSize().y)));
    panel->InvalidateBestSize();
}

void AboutDialog::on_dpi_changed(const wxRect &suggested_rect)
{
    m_logo_bitmap.msw_rescale();
    m_logo->SetBitmap(m_logo_bitmap.bmp());

    const int em = em_unit();
    msw_buttons_rescale(this, em, { wxID_CLOSE, m_copy_rights_btn_id });
    layout_official_introduction();
    SetMinSize(wxSize(65 * em, 30 * em));
    Fit();
    RefreshDialogChrome();
}

void AboutDialog::onLinkClicked(wxHtmlLinkEvent &event)
{
    wxGetApp().open_browser_with_warning_dialog(event.GetLinkInfo().GetHref());
    event.Skip(false);
}

void AboutDialog::onCloseDialog(wxEvent &)
{
    this->EndModal(wxID_CLOSE);
}

void AboutDialog::onCopyrightBtn(wxEvent &)
{
    CopyrightsDialog dlg;
    dlg.ShowModal();
}

void AboutDialog::onCopyToClipboard(wxEvent&)
{
    wxTheClipboard->Open();
    wxTheClipboard->SetData(new wxTextDataObject(_L("Version") + " " + GUI_App::format_display_version()));
    wxTheClipboard->Close();
}

} // namespace GUI
} // namespace Slic3r
