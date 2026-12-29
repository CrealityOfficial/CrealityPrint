#include "../../src/slic3r/GUI/DeferredWindowDestroy.hpp"
#include <wx/wx.h>
#include "../../src/slic3r/GUI/Widgets/ControlAppearance.hpp"
#include "../../src/slic3r/GUI/Widgets/DialogOwner.hpp"
#include <cstdlib>
#include <iostream>

class LifetimeTestApp : public wxApp {
public:
    bool OnInit() override { return true; }
};
wxIMPLEMENT_APP_NO_MAIN(LifetimeTestApp);

static void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

#ifdef __WXMSW__
static void check_modal_appearance()
{
    using Slic3r::GUI::enabled_for_paint;
    wxFrame frame(nullptr, wxID_ANY, "main");
    wxPanel container(&frame);
    wxButton available(&container, wxID_ANY, "available");
    wxButton unavailable(&container, wxID_ANY, "unavailable");
    unavailable.Disable();
    wxDialog dialog(&frame, wxID_ANY, "settings");
    wxButton action(&dialog, wxID_ANY, "edit");

    frame.Disable();
    require(!available.IsEnabled() && !::IsWindowEnabled(frame.GetHandle()), "owner still accepts input");
    require(enabled_for_paint(available), "available control dimmed by modal owner");
    require(!enabled_for_paint(unavailable), "disabled control brightened by modal owner");
    require(action.IsEnabled() && enabled_for_paint(action), "dialog inherited the owner lock");

    container.Disable();
    require(!enabled_for_paint(available), "container disable ignored during modal lock");
    dialog.Disable();
    require(!action.IsEnabled() && enabled_for_paint(action), "nested dialog dimmed its owner");
    dialog.Enable();
    frame.Enable();
    require(!available.IsEnabled() && !enabled_for_paint(available), "container state lost after close");
    container.Enable();
    require(available.IsEnabled() && enabled_for_paint(available), "available control not restored");
    require(!unavailable.IsEnabled() && !enabled_for_paint(unavailable), "disabled control not preserved");
}

static void check_dialog_ownership()
{
    using Slic3r::GUI::ensure_dialog_owner;
    wxFrame frame(nullptr, wxID_ANY, "owner", wxPoint(-32000, -32000), wxSize(1, 1),
                  wxBORDER_NONE | wxFRAME_NO_TASKBAR | wxFRAME_TOOL_WINDOW);
    wxPanel panel(&frame);
    // The preset comparison is constructed before the main frame is shown.
    wxDialog compare(&panel, wxID_ANY, "compare");
    const HWND hwnd = compare.GetHandle();
    ::SetWindowLongPtr(hwnd, GWLP_HWNDPARENT, 0);
    ::SetWindowLongPtr(hwnd, GWL_EXSTYLE, ::GetWindowLongPtr(hwnd, GWL_EXSTYLE) | WS_EX_APPWINDOW);
    frame.ShowWithoutActivating();
    ensure_dialog_owner(compare);
    require(::GetWindow(hwnd, GW_OWNER) == frame.GetHandle(), "missing owner for pre-created dialog");
    require(!(::GetWindowLongPtr(hwnd, GWL_EXSTYLE) & WS_EX_APPWINDOW), "independent dialog taskbar entry");

    // Existing owners must survive the common show path, including a nested
    // dialog with a different logical parent from its native owner.
    wxDialog details(&frame, wxID_ANY, "details");
    ::SetWindowLongPtr(details.GetHandle(), GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(hwnd));
    ensure_dialog_owner(details);
    require(::GetWindow(details.GetHandle(), GW_OWNER) == hwnd, "nested owner replaced by main frame");

    wxDialog startup(nullptr, wxID_ANY, "startup", wxDefaultPosition, wxDefaultSize, wxDIALOG_NO_PARENT);
    const HWND original = ::GetWindow(startup.GetHandle(), GW_OWNER);
    ensure_dialog_owner(startup);
    require(::GetWindow(startup.GetHandle(), GW_OWNER) == original, "explicitly unowned dialog was adopted");
}
#endif

int main(int argc, char** argv)
{
    if (!wxEntryStart(argc, argv))
        return 1;
    wxTheApp->CallOnInit();
    wxTheApp->SetExitOnFrameDelete(false);
#ifdef __WXMSW__
    check_dialog_ownership();
    check_modal_appearance();
#endif
    using Slic3r::GUI::detach_and_defer_destroy;

    // Match the parameter reset path: clear the old layout from inside its
    // receiver's mouse callback, then let wxWidgets continue event dispatch.
    for (int iteration = 0; iteration < 50; ++iteration) {
        auto* frame = new wxFrame(nullptr, wxID_ANY, "hidden lifetime regression");
        auto* layout = new wxBoxSizer(wxVERTICAL);
        frame->SetSizer(layout);
        auto* panel = new wxPanel(frame);
        layout->Add(panel);
        wxWeakRef<wxWindow> retired(panel);
        bool callback_completed = false;
        panel->Bind(wxEVT_LEFT_DOWN, [&](wxMouseEvent& event) {
            detach_and_defer_destroy(panel);
            layout->Clear(true);
            require(retired.get() != nullptr, "event receiver destroyed inside its callback");
            layout->Add(new wxPanel(frame));
            callback_completed = true;
            event.Skip();
        });
        wxMouseEvent event(wxEVT_LEFT_DOWN);
        event.SetEventObject(panel);
        panel->GetEventHandler()->ProcessEvent(event);
        require(callback_completed && retired.get(), "receiver did not survive mouse dispatch");
        require(panel->GetContainingSizer() == nullptr, "retired panel still owned by old layout");
        wxTheApp->ProcessPendingEvents();
        require(!retired.get(), "retired receiver leaked after deferred destruction");
        delete frame;
    }

    // A page/window can close before the pending cleanup is delivered.
    auto* frame = new wxFrame(nullptr, wxID_ANY, "hidden close regression");
    auto* panel = new wxPanel(frame);
    wxWeakRef<wxWindow> retired(panel);
    detach_and_defer_destroy(panel);
    detach_and_defer_destroy(panel);
    delete frame;
    require(!retired.get(), "parent did not destroy its child");
    wxTheApp->ProcessPendingEvents(); // Must not touch/delete the old address.

    wxTheApp->OnExit();
    wxEntryCleanup();
    std::cout << "parameter window lifetime tests passed\n";
    return 0;
}
