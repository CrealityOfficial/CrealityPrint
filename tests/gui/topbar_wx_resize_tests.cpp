#include "../../src/slic3r/GUI/TopbarLayout.hpp"
#include <wx/wx.h>
#include <wx/aui/auibar.h>
#include <cstdlib>
#include <iostream>

using namespace Slic3r::GUI;

class ResizeTestApp : public wxApp {
public:
    bool OnInit() override { return true; }
};
wxIMPLEMENT_APP_NO_MAIN(ResizeTestApp);

static void require(bool condition, const char* message, int width)
{
    if (!condition) {
        std::cerr << message << " at width " << width << '\n';
        std::exit(1);
    }
}

// Exercise the real wxAuiToolBar sizer and hit-testing rather than assumed widths.
class ResizeTestBar : public wxAuiToolBar {
public:
    ResizeTestBar(wxWindow* parent, int scale)
        : wxAuiToolBar(parent, wxID_ANY, wxDefaultPosition, wxSize(400, TOPBAR_HEIGHT_DIP * scale),
                      wxAUI_TB_TEXT | wxAUI_TB_HORZ_TEXT | wxAUI_TB_NO_AUTORESIZE),
          m_scale(scale)
    {
        SetToolPacking(0);
        SetMargins(0, TOPBAR_BUTTON_GAP * scale, 0, 0);
        const wxBitmap icon(17 * scale, 17 * scale);
        for (int i = 0; i < 8; ++i) {
            AddTool(100 + i, "", icon);
            AddSpacer(10 * scale);
        }
        AddTool(108, "", icon); // Upload
        AddSpacer(TOPBAR_BUTTON_GAP * scale);
        m_title = AddSpacer(TOPBAR_TITLE_MIN_WIDTH * scale);
        m_leading_spacer = AddStretchSpacer(1);
        // Match the borderless navigation host. A native wxControl frame would
        // subtract its border from the child sizer's available width and height.
        m_tabs = new wxControl(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
        auto* navigation = new wxBoxSizer(wxHORIZONTAL);
        m_tabs->SetSizer(navigation);
        m_pages = navigation->Add(1, 1);
        m_filament = new wxControl(m_tabs, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
        navigation->Add(m_filament, 0, wxALIGN_CENTER_VERTICAL);
        m_tabs_item = AddControl(m_tabs);
        m_spacer = AddStretchSpacer(1);
        AddSpacer(TOPBAR_BUTTON_GAP * scale);
        AddTool(199, "", icon); // Account
        m_feedback_gap = AddSpacer(TOPBAR_BUTTON_GAP * scale);
        m_feedback = AddTool(200, "", icon);
        for (int id = 300; id < 303; ++id)
            AddTool(id, "", icon);

        Apply(TopbarLayout::Normal);
        widths.normal = ContentWidth();
        Apply(TopbarLayout::NoFeedback);
        widths.no_feedback = ContentWidth();
        Apply(TopbarLayout::NoTitle);
        widths.no_title = ContentWidth();
        Apply(TopbarLayout::FilamentMenu);
        widths.filament_menu = ContentWidth();
        Apply(TopbarLayout::Compact);
        widths.compact = ContentWidth();
        Apply(TopbarLayout::Overflow);
        widths.overflow = ContentWidth();
        SetMinSize(wxSize(widths.overflow, TOPBAR_HEIGHT_DIP * scale));
    }

    int ContentWidth() const { return m_sizer->GetMinSize().x; }

    void CheckWidth(int width)
    {
        const auto layout = widths.layout_for(width);
        if (layout != m_current) {
            Apply(layout);
            SetMinSize(wxSize(widths.overflow, TOPBAR_HEIGHT_DIP * m_scale));
        }
        SetSize(width, TOPBAR_HEIGHT_DIP * m_scale);
        require(ContentWidth() <= width, "Toolbar exceeds available width", width);
        require(GetClientSize().y == 38 * m_scale, "Unexpected toolbar height", width);
        const wxRect upload = GetToolRect(108);
        const wxRect title = m_title->GetSizerItem()->GetRect();
        require(title.x - (upload.x + upload.width) == 16 * m_scale, "Filename gap changed", width);
        require(title.width == (width >= widths.no_feedback ? 56 * m_scale : 0),
                "Filename slot was not hidden or restored", width);
        require(title.GetRight() < m_tabs->GetRect().x, "Filename overlaps navigation", width);
        require(m_tabs->GetSize().y == 30 * m_scale && m_tabs->GetRect().y == 4 * m_scale,
                "Navigation must have four DIP above and below", width);
        const wxRect library = m_filament->GetRect();
        const int library_width = width < widths.no_title ? 30 : 100;
        require(library.GetSize() == wxSize(library_width * m_scale, 30 * m_scale),
                "Filament Library label or menu has the wrong size", width);
        require(library.GetRight() + 1 == m_tabs->GetClientSize().x && library.y == 0,
                "Filament Library must stay at the end of navigation", width);

        const wxRect account = GetToolRect(199);
        const wxRect feedback = GetToolRect(200);
        if (width >= widths.normal) {
            require(feedback.x - (account.x + account.width) == 16 * m_scale, "Account icon gap changed", width);
            require(FindToolByPosition(feedback.x + feedback.width / 2, feedback.y + feedback.height / 2) == m_feedback,
                    "Feedback did not regain its click target", width);
        } else {
            require(feedback.width == 0 && GetToolRect(300).x == account.x + account.width,
                    "Hidden feedback must leave no hit target or gap", width);
        }
        for (int id = 300; id < 303; ++id)
            require(GetToolFits(id), "Window control was clipped", width);
        require(m_tabs->GetRect().GetRight() < GetClientSize().x, "Tabs were clipped", width);
        const int leading_width = m_leading_spacer->GetSizerItem()->GetSize().x;
        const int trailing_width = m_spacer->GetSizerItem()->GetSize().x;
        require(std::abs(leading_width - trailing_width) <= 1, "Tabs were not centered", width);
    }

    TopbarWidths widths;

private:
    void Apply(TopbarLayout layout)
    {
        m_current = layout;
        const int height = TOPBAR_NAVIGATION_HEIGHT_DIP * m_scale;
        // Model the preceding tabs and gaps as a block. The final button is
        // a real child control so both its allocated size and position are tested.
        const int pages_width = layout == TopbarLayout::Overflow ? 220 : (layout == TopbarLayout::Compact ? 360 : 650);
        m_pages->SetMinSize(pages_width * m_scale, height);
        const int library_width = topbar_filament_menu(layout) ? TOPBAR_FILAMENT_MENU_SIZE_DIP : 100;
        m_filament->SetMinSize(wxSize(library_width * m_scale, height));
        m_tabs->SetMinSize(m_tabs->GetSizer()->GetMinSize());
        m_tabs_item->SetMinSize(m_tabs->GetMinSize());
        m_title->SetSpacerPixels(topbar_shows_title(layout) ? TOPBAR_TITLE_MIN_WIDTH * m_scale : 0);
        m_feedback_gap->SetSpacerPixels(topbar_shows_feedback(layout) ? TOPBAR_BUTTON_GAP * m_scale : 0);
        m_feedback->SetKind(topbar_shows_feedback(layout) ? wxITEM_NORMAL : m_spacer->GetKind());
        m_feedback->SetSpacerPixels(0);
        Realize();
        m_tabs->Layout();
    }

    int m_scale;
    TopbarLayout m_current{TopbarLayout::Normal};
    wxControl *m_tabs, *m_filament;
    wxSizerItem* m_pages;
    wxAuiToolBarItem *m_tabs_item, *m_leading_spacer, *m_spacer, *m_title, *m_feedback_gap, *m_feedback;
};

int main(int argc, char** argv)
{
    if (!wxEntryStart(argc, argv))
        return 1;
    wxTheApp->CallOnInit();
    for (int scale : {1, 2}) {
        auto* frame = new wxFrame(nullptr, wxID_ANY, "hidden toolbar resize test");
        auto* bar = new ResizeTestBar(frame, scale);
        const int smallest = bar->widths.overflow;
        const int largest = bar->widths.normal + 800 * scale;
        const auto& widths = bar->widths;
        require(smallest < widths.compact && widths.compact < widths.filament_menu &&
                widths.filament_menu < widths.no_title && widths.no_title < widths.no_feedback &&
                widths.no_feedback < widths.normal, "Real toolbar layouts must have distinct content widths", smallest);
        require(widths.no_feedback - widths.no_title == 56 * scale, "Title must release exactly its slot", smallest);
        require(widths.no_title - widths.filament_menu == 70 * scale, "Only the library button should shrink", smallest);
        for (int width = largest; width >= smallest; --width)
            bar->CheckWidth(width);
        for (int width = smallest; width <= largest; ++width)
            bar->CheckWidth(width);
        std::cout << "scale=" << scale << " normal=" << widths.normal
                  << " no_feedback=" << widths.no_feedback << " no_title=" << widths.no_title
                  << " filament_menu=" << widths.filament_menu << " compact=" << widths.compact << " overflow=" << smallest
                  << ": tabs centered and all window buttons fit throughout shrink/grow\n";
        delete frame;
    }
    wxTheApp->OnExit();
    wxEntryCleanup();
}