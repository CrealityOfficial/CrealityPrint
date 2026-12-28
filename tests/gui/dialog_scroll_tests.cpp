#include <wx/wx.h>
#include "../../src/slic3r/GUI/Widgets/DialogScroll.hpp"
#include "../../src/slic3r/GUI/Widgets/PopupListStyle.hpp"
#include "../../src/slic3r/GUI/Widgets/ProcessScrollFade.hpp"
#include <cstdlib>
#include <iostream>

using namespace Slic3r::GUI;

// Keep real wx controls and events. The application theme isn't needed here.
void PopupListStyle::PaintThumb(wxDC&, const wxRect&) {}

class DialogScrollApp : public wxApp {
public:
    bool OnInit() override { return true; }
};
wxIMPLEMENT_APP_NO_MAIN(DialogScrollApp);

static void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

static void drag_to_end(wxWindow& track, bool vertical)
{
    const wxSize size = track.GetClientSize();
    auto send = [&](UINT type, int offset) {
        const auto pos = vertical ? MAKELPARAM(size.x / 2, offset) : MAKELPARAM(offset, size.y / 2);
        ::SendMessageW(track.GetHandle(), type, type == WM_LBUTTONUP ? 0 : MK_LBUTTON, pos);
    };
    send(WM_LBUTTONDOWN, 2);
    require(track.HasCapture(), "Thumb didn't capture the pointer");
    send(WM_MOUSEMOVE, vertical ? size.y : size.x);
    send(WM_LBUTTONUP, vertical ? size.y : size.x);
    require(!track.HasCapture(), "Scrollbar held capture on release");
}

static void check_scrollbars()
{
    wxFrame frame(nullptr, wxID_ANY, "scrolling", wxPoint(-32000, -32000), wxSize(380, 290),
                  wxBORDER_NONE | wxFRAME_NO_TASKBAR | wxFRAME_TOOL_WINDOW);
    auto* content = new wxBoxSizer(wxVERTICAL);
    auto* code = DialogStyle::MultilineText(&frame, wxEmptyString);
    auto* view = new DialogStyle::ScrollView(&frame, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
    auto* editor = DialogStyle::ScrollArea(*code);
    auto* list = DialogStyle::ScrollArea(*view, true);
    content->Add(editor, 1, wxEXPAND);
    content->Add(list, 1, wxEXPAND);
    frame.SetSizer(content);
    frame.ShowWithoutActivating();
    frame.Layout();

    const auto style = [](wxWindow& w) { return ::GetWindowLongPtrW(w.GetHandle(), GWL_STYLE); };
    require(!(style(*code) & WS_VSCROLL) && (style(*code) & ES_AUTOVSCROLL), "Native editor scrollbar or no caret scrolling");
    require(!DialogStyle::TextOverflows(*code), "Empty field scrolls");
    wxString text;
    for (int i = 0; i < 100; ++i)
        text += wxString::Format("G1 X%d Y%d\n", i, i);
    code->SetValue(text);
    code->SetInsertionPoint(0);
    require(DialogStyle::TextOverflows(*code), "Long field doesn't scroll");
    auto first = [&] { return ::SendMessageW(code->GetHandle(), EM_GETFIRSTVISIBLELINE, 0, 0); };
    wxMouseEvent wheel(wxEVT_MOUSEWHEEL);
    wheel.SetEventObject(code);
    wheel.m_wheelDelta = 120;
    wheel.m_wheelRotation = -120;
    wheel.m_linesPerAction = 3;
    code->GetEventHandler()->ProcessEvent(wheel);
    require(first() == 3, "Wheel and wrapped lines disagree");
    ::SendMessageW(code->GetHandle(), EM_LINESCROLL, 0, -first());
    drag_to_end(*editor->GetItem(1)->GetWindow(), true);
    RECT rect{};
    ::SendMessageW(code->GetHandle(), EM_GETRECT, 0, reinterpret_cast<LPARAM>(&rect));
    const int visible = int(rect.bottom - rect.top) / code->GetCharHeight();
    require(first() + visible == code->GetNumberOfLines(), "Last line out of reach");
    require(code->GetValue() == text, "Scrolling edited the script");
    code->Clear();
    require(!first() && !DialogStyle::TextOverflows(*code), "Stale scroll range after clear");

    view->SetScrollRate(5, 7);
    view->SetVirtualSize(1050, 1400);
    view->Refresh();
    view->Update();
    wxTheApp->ProcessPendingEvents();
    require(!(style(*view) & (WS_HSCROLL | WS_VSCROLL)), "Duplicate native scrollbar");
    auto* horizontal = list->GetItem(size_t(0))->GetSizer()->GetItem(1)->GetWindow();
    require(horizontal->IsShown(), "Missing horizontal track");
    drag_to_end(*horizontal, false);
    drag_to_end(*list->GetItem(1)->GetWindow(), true);
    const auto end = [&](int dir) { return view->GetScrollLines(dir) - view->GetScrollPageSize(dir); };
    require(view->GetViewStart() == wxPoint(end(wxHORIZONTAL), end(wxVERTICAL)), "Missed viewport end");
    view->Hide();
    require(!horizontal->IsShown() && !list->GetItem(1)->GetWindow()->IsShown(), "Hidden view left tracks behind");
}

// Exercise native child layers, not just the scroll offset. The two edges
// share a stationary parent and must never become targets for mouse events.
static void check_process_fades()
{
    wxFrame frame(nullptr, wxID_ANY, "process", wxPoint(-32000, -32000), wxSize(430, 320),
                  wxBORDER_NONE | wxFRAME_NO_TASKBAR | wxFRAME_TOOL_WINDOW);
    auto* sidebar = new wxPanel(&frame);
    sidebar->SetName("right_settings_panel");
    auto* parent = new wxPanel(sidebar, wxID_ANY, wxPoint(4, 8), wxSize(390, 260));
    auto* view = new wxScrolledWindow(parent, wxID_ANY, wxPoint(8, 12), wxSize(336, 182), wxBORDER_NONE);
    view->SetScrollRate(0, 1);
    view->ShowScrollbars(wxSHOW_SB_NEVER, wxSHOW_SB_NEVER);
    view->SetVirtualSize(336, 900);
    frame.ShowWithoutActivating();
    frame.Layout();
    static int paints = 0;
    const auto paint = [](wxDC& dc, wxWindow&) {
        ++paints;
        dc.SetBackground(*wxWHITE_BRUSH);
        dc.Clear();
        return true;
    };
    const auto edges = [&](bool top, bool bottom) {
        const HWND owner = parent->GetHandle();
        int upper = 0, lower = 0;
        for (HWND child = ::GetWindow(owner, GW_CHILD); child; child = ::GetWindow(child, GW_HWNDNEXT)) {
            const LONG_PTR ex = ::GetWindowLongPtrW(child, GWL_EXSTYLE);
            if (!(ex & WS_EX_LAYERED) || !::IsWindowVisible(child))
                continue;
            require(!::IsWindowEnabled(child) && (ex & WS_EX_TRANSPARENT) && (ex & WS_EX_NOACTIVATE),
                    "Fade can intercept input");
            RECT bounds;
            ::GetWindowRect(child, &bounds);
            const auto origin = view->ClientToScreen(wxPoint());
            const auto size = view->GetClientSize();
            if (bounds.top == origin.y)
                ++upper;
            else if (bounds.bottom == origin.y + size.y)
                ++lower;
            else
                require(false, "Fade moved with scroll content");
            require(bounds.left == origin.x && bounds.right == origin.x + size.x &&
                    bounds.bottom - bounds.top == ProcessScrollFade::height(*view), "Fade bounds");
            const POINT p{origin.x + 10, (bounds.top + bounds.bottom) / 2};
            POINT hit = p;
            ::ScreenToClient(owner, &hit);
            require(::ChildWindowFromPointEx(owner, hit, CWP_SKIPTRANSPARENT | CWP_SKIPDISABLED) == view->GetHandle(),
                    "Fade obscured viewport hit test");
        }
        require(upper == int(top) && lower == int(bottom), "Incorrect fade at scroll boundary");
    };
    {
        ProcessScrollFade fade(paint);
        const auto sync = [&](int y, bool dark = false) {
            view->Scroll(-1, y);
            fade.sync(*view, dark);
        };
        sync(0); edges(false, true);
        sync(1); edges(true, true);
        for (int y = 2; y < 700; y += 7)
            sync(y);
        edges(true, true);
        sync(900); edges(true, false);
        sync(0); edges(false, true);
        require(paints == 2, "Scrolling regenerated an edge bitmap");
        sync(200, true); edges(true, true);
        require(paints == 4, "Theme switch reused the old gradient");
        view->SetSize(260, 132);
        sync(100, true); edges(true, true);

        // One fewer row of filament cards can reveal the last process
        // parameter without another wheel event, and vice versa.
        sync(900 - view->GetClientSize().y - 44, true);
        edges(true, true);
        view->SetSize(340, 200);
        fade.sync(*view, true); edges(true, false);
        view->SetSize(260, 132);
        fade.sync(*view, true); edges(true, true);
        view->SetVirtualSize(view->GetClientSize());
        sync(0, true); edges(false, false);
        view->SetVirtualSize(260, 900);
        sync(40, true); edges(true, true);
        view->Hide();
        fade.sync(*view, true); edges(false, false);
        view->Show();
        sync(40, true); edges(true, true);
    }
    edges(false, false);
}

int main(int argc, char** argv)
{
    if (!wxEntryStart(argc, argv))
        return EXIT_FAILURE;
    wxTheApp->CallOnInit();
    wxTheApp->SetExitOnFrameDelete(false);
    check_scrollbars();
    check_process_fades();
    wxTheApp->OnExit();
    wxEntryCleanup();
    std::cout << "dialog scroll tests passed\n";
    return EXIT_SUCCESS;
}
