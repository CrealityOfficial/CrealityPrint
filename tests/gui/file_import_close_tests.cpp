#include "../../src/slic3r/GUI/FileImportSession.hpp"
#include "../../src/slic3r/GUI/Widgets/ModelessDialogs.hpp"

#include <wx/app.h>
#include <wx/frame.h>
#include <cstdlib>
#include <iostream>

class ImportTestApp : public wxApp
{
public:
    bool OnInit() override { return true; }
};
wxIMPLEMENT_APP_NO_MAIN(ImportTestApp);

static void require(bool ok, const char* message)
{
    if (!ok) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

// A file progress window stays open while the modal texture dialog runs.
// Apply creates its own progress window inside that modal loop.
static void check_texture_import_progress()
{
    Slic3r::GUI::ModelessDialogs dialogs;
    const wxPoint offscreen(-32000, -32000);
    wxFrame frame(nullptr, wxID_ANY, "main", offscreen, wxSize(1, 1), wxFRAME_NO_TASKBAR);
    wxDialog loading(&frame, wxID_ANY, "loading", offscreen);
    wxDialog texture(&frame, wxID_ANY, "import model", offscreen);
    frame.ShowWithoutActivating();
    loading.ShowWithoutActivating();
    dialogs.shown(loading);
    require(!frame.IsEnabled(), "file loading did not block the main frame");

    texture.CallAfter([&] {
        require(texture.IsModal() && texture.IsEnabled(), "texture dialog did not start as an active modal");
        require(!loading.IsEnabled(), "file progress remained active behind texture import");
        for (int i = 0; i < 2; ++i) {
            wxDialog progress(&texture, wxID_ANY, "computing colors", offscreen);
            progress.ShowWithoutActivating();
            dialogs.shown(progress);
            require(!texture.IsEnabled(), "texture dialog accepted input during Apply");
            dialogs.hidden(progress);
            progress.Hide();
            require(texture.IsEnabled() && ::IsWindowEnabled(texture.GetHandle()),
                    "texture dialog remained disabled after Apply");
            require(!loading.IsEnabled() && !frame.IsEnabled(), "Apply unlocked an outer window");
        }
        texture.EndModal(wxID_OK);
    });
    require(texture.ShowModal() == wxID_OK, "texture dialog failed to confirm");
    require(loading.IsEnabled() && !frame.IsEnabled(), "texture confirmation broke file progress");
    dialogs.hidden(loading);
    loading.Hide();
    require(frame.IsEnabled(), "main frame remained disabled after file import");
}

static void check_out_of_order_progress_close()
{
    Slic3r::GUI::ModelessDialogs dialogs;
    const wxPoint offscreen(-32000, -32000);
    wxFrame frame(nullptr, wxID_ANY, "main", offscreen, wxSize(1, 1), wxFRAME_NO_TASKBAR);
    wxDialog unavailable(&frame, wxID_ANY, "already disabled", offscreen);
    wxDialog first(&frame, wxID_ANY, "loading", offscreen);
    wxDialog second(&frame, wxID_ANY, "other progress", offscreen);
    frame.ShowWithoutActivating();
    unavailable.Disable();
    unavailable.ShowWithoutActivating();
    first.ShowWithoutActivating();
    dialogs.shown(first);
    second.ShowWithoutActivating();
    dialogs.shown(second);
    require(!first.IsEnabled() && !frame.IsEnabled(), "nested progress did not block its predecessors");

    dialogs.hidden(first);
    first.Hide();
    require(first.IsEnabled() && second.IsEnabled() && !frame.IsEnabled(),
            "closing lower progress lost the remaining window's input state");
    dialogs.hidden(second);
    second.Hide();
    require(frame.IsEnabled() && !unavailable.IsEnabled(), "progress restored the wrong windows");
}

int main(int argc, char** argv)
{
    if (!wxEntryStart(argc, argv))
        return 1;
    wxTheApp->CallOnInit();
    wxTheApp->SetExitOnFrameDelete(false);
    check_texture_import_progress();
    check_out_of_order_progress_close();

    using Slic3r::GUI::FileImportSession;

    auto* frame = new wxFrame(nullptr, wxID_ANY, "Import close regression");
    int close_checks = 0;
    frame->Bind(wxEVT_CLOSE_WINDOW, [&](wxCloseEvent& event) {
        ++close_checks;
        event.Veto(); // A user can decline the regular save/close confirmation.
    });
    FileImportSession session;
    int cancellations = 0;
    {
        FileImportSession::Scope project(session, *frame);
        {
            FileImportSession::Scope files(session, *frame, [&] { ++cancellations; });
            frame->Close();
            frame->Close();
            wxTheApp->ProcessPendingEvents();
            require(cancellations == 1, "repeated close must cancel the active load only once");
            require(close_checks == 0, "close entered the main frame during import");
        }
        wxTheApp->ProcessPendingEvents();
        require(close_checks == 0, "inner loader returned but the project still owns the snapshot");
        frame->Close();
        require(cancellations == 1, "close used an expired progress callback");
    }
    frame->Close();
    require(close_checks == 0, "close must wait for the next event turn");
    wxTheApp->ProcessPendingEvents();
    require(close_checks == 1, "expected one normal close after the outermost import returned");

    {
        FileImportSession::Scope files(session, *frame, [&] { ++cancellations; });
        require(!session.closing(), "vetoed exit leaked into a later load");
    }
    wxTheApp->ProcessPendingEvents();
    require(close_checks == 1 && cancellations == 1, "normal load requested exit");
    frame->Close();
    require(close_checks == 2, "normal close handler remained blocked");

    {
        FileImportSession::Scope files(session, *frame, [&] { ++cancellations; });
        frame->Close(true);
        require(close_checks == 2 && cancellations == 2, "non-vetoable close bypassed import cleanup");
    }
    wxTheApp->ProcessPendingEvents();
    require(close_checks == 3, "deferred forced close did not run normal close checks");

    // Destroying the owner must invalidate its pending event and disconnect it.
    {
        FileImportSession temporary;
        FileImportSession::Scope files(temporary, *frame);
        frame->Close();
    }
    wxTheApp->ProcessPendingEvents();
    require(close_checks == 3, "destroyed owner left a queued close");
    frame->Close();
    require(close_checks == 4, "destroyed owner left a close handler");

    // Even exception cleanup must not close synchronously or target a deleted frame.
    try {
        FileImportSession::Scope files(session, *frame);
        frame->Close();
        throw 1;
    } catch (int) {}
    delete frame;
    wxTheApp->ProcessPendingEvents();
    require(close_checks == 4, "close reached a frame during unwinding");
    wxTheApp->OnExit();
    wxEntryCleanup();
    std::cout << "File import close tests passed\n";
}
